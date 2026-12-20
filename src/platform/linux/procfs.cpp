#include "platform/linux/procfs.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace lukesw {

namespace {
bool is_digits(const char* s) {
    if (!s || !*s) return false;
    for (; *s; ++s) if (!std::isdigit(static_cast<unsigned char>(*s))) return false;
    return true;
}

std::vector<std::string> split_cmdline_args(const std::string& args) {
    std::vector<std::string> out;
    std::string cur;
    bool in_single = false, in_double = false;
    for (size_t i = 0; i < args.size(); ++i) {
        char c = args[i];
        if (c == '\\' && !in_single && i + 1 < args.size()) {
            cur.push_back(args[++i]);
        } else if (c == '\'' && !in_double) {
            in_single = !in_single;
        } else if (c == '"' && !in_single) {
            in_double = !in_double;
        } else if (std::isspace(static_cast<unsigned char>(c)) && !in_single && !in_double) {
            if (!cur.empty()) {
                out.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}
} // namespace

std::vector<ProcessEntry> enumerate_processes() {
    std::vector<ProcessEntry> out;
    const uid_t my_uid = getuid();
    DIR* d = opendir("/proc");
    if (!d) return out;

    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (!is_digits(ent->d_name)) continue;
        ProcessEntry pe;
        pe.pid = static_cast<uint32_t>(std::strtoul(ent->d_name, nullptr, 10));

        std::string base = std::string("/proc/") + ent->d_name;
        {
            std::ifstream comm(base + "/comm");
            if (!std::getline(comm, pe.name)) continue;
            while (!pe.name.empty() && (pe.name.back() == '\n' || pe.name.back() == '\r')) pe.name.pop_back();
        }
        {
            std::ifstream cmd(base + "/cmdline", std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(cmd)), std::istreambuf_iterator<char>());
            for (char& ch : raw) if (ch == '\0') ch = ' ';
            while (!raw.empty() && raw.back() == ' ') raw.pop_back();
            pe.cmdline = std::move(raw);
        }
        {
            std::ifstream st(base + "/status");
            std::string line;
            while (std::getline(st, line)) {
                if (line.rfind("Uid:", 0) == 0) {
                    unsigned uid = 0;
                    if (std::sscanf(line.c_str() + 4, "%u", &uid) == 1) {
                        pe.uid = uid;
                        pe.owned_by_current_user = (uid == my_uid);
                    }
                    break;
                }
            }
        }
        out.push_back(std::move(pe));
    }
    closedir(d);
    return out;
}

std::vector<pid_t> list_process_threads(pid_t pid) {
    std::vector<pid_t> tids;
    std::string path = "/proc/" + std::to_string(pid) + "/task";
    DIR* d = opendir(path.c_str());
    if (!d) return tids;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (!is_digits(ent->d_name)) continue;
        tids.push_back(static_cast<pid_t>(std::strtol(ent->d_name, nullptr, 10)));
    }
    closedir(d);
    return tids;
}

bool read_thread_times(pid_t pid, pid_t tid, ThreadTimes& out) {
    std::string path = "/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/stat";
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    if (!std::getline(f, line)) return false;

    // Skip comm field inside parentheses (may contain spaces or parentheses)
    auto rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) return false;

    std::istringstream iss(line.substr(rparen + 2));
    // Field 3 is state; utime is field 14 (index 11 after state), stime is field 15 (index 12)
    std::string tok;
    unsigned long long utime = 0, stime = 0;
    for (int field = 3; field <= 15; ++field) {
        if (!(iss >> tok)) return false;
        if (field == 14) utime = std::strtoull(tok.c_str(), nullptr, 10);
        if (field == 15) stime = std::strtoull(tok.c_str(), nullptr, 10);
    }
    long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0) ticks = 100;
    out.user_ms = static_cast<int64_t>((utime * 1000ULL) / static_cast<unsigned long long>(ticks));
    out.kernel_ms = static_cast<int64_t>((stime * 1000ULL) / static_cast<unsigned long long>(ticks));
    return true;
}

bool is_process_alive(pid_t pid) {
    if (pid <= 0) return false;
    std::string path = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    if (!std::getline(f, line)) return false;
    auto rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) return false;
    char state = line[rparen + 2];
    if (state != 'Z' && state != 'X') return true;
    // A zombie leader whose other threads run on (pthread_exit of main): alive.
    return live_thread(pid) != 0;
}

std::vector<MemoryMapEntry> read_process_maps(pid_t pid) {
    std::vector<MemoryMapEntry> out;
    std::ifstream f("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    while (std::getline(f, line)) {
        unsigned long long s = 0, e = 0, off = 0, inode = 0;
        char perms[8] = {};
        char dev[16] = {};
        int consumed = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %7s %llx %15s %llu%n",
                        &s, &e, perms, &off, dev, &inode, &consumed) < 6) {
            continue;
        }
        MemoryMapEntry m;
        m.start = s;
        m.end = e;
        m.offset = off;
        m.executable = (std::strchr(perms, 'x') != nullptr);
        const char* p = line.c_str() + consumed;
        while (*p == ' ' || *p == '\t') ++p;
        m.path = p;
        out.push_back(std::move(m));
    }
    return out;
}

int process_elf_class(pid_t pid) {
    std::ifstream exe("/proc/" + std::to_string(pid) + "/exe", std::ios::binary);
    unsigned char header[20]{};
    if (!exe.read(reinterpret_cast<char*>(header), sizeof(header))) return 0;
    if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' || header[3] != 'F') return 0;
    // The registers say it, not EI_CLASS alone: an x32 program is ELFCLASS32
    // but runs on the registers of x86-64 (EM_X86_64), as perf reports it.
    const int machine = header[18] | header[19] << 8; // e_machine, little-endian
    if (machine == 3) return 32;  // EM_386
    if (machine == 62) return 64; // EM_X86_64, x32 included
    return 0;
}

pid_t live_thread(pid_t pid) {
    const char leader = thread_state(pid, pid);
    if (leader != 0 && leader != 'Z' && leader != 'X') return pid;
    for (pid_t tid : list_process_threads(pid)) {
        const char state = thread_state(pid, tid);
        if (state != 0 && state != 'Z' && state != 'X') return tid;
    }
    return 0;
}

char thread_state(pid_t pid, pid_t tid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/stat");
    std::string line;
    if (!std::getline(in, line)) return 0;
    const size_t close = line.rfind(')'); // the name may hold spaces and parentheses
    if (close == std::string::npos || close + 2 >= line.size()) return 0;
    return line[close + 2];
}

pid_t thread_tracer(pid_t tid) {
    std::ifstream in("/proc/" + std::to_string(tid) + "/status");
    if (!in) return -1;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("TracerPid:", 0) == 0) return static_cast<pid_t>(std::atoi(line.c_str() + 10));
    }
    return -1;
}

bool wait_for_exec(pid_t pid, int timeout_ms) {
    std::error_code error;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", error);
    const auto path = "/proc/" + std::to_string(pid) + "/exe";
    for (int waited = 0; waited <= timeout_ms; waited += 5) {
        const auto exe = std::filesystem::read_symlink(path, error);
        if (error) return false;
        if (exe != self) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool read_remote_memory(pid_t pid, uint64_t addr, void* buf, size_t len, size_t* bytes_read) {
    if (bytes_read) *bytes_read = 0;
    if (len == 0) return true;
    // process_vm_readv never splits an iovec: one remote iovec that crosses into an
    // unmapped page reads nothing. Splitting the remote range at page boundaries
    // makes it return everything readable up to the first page that is not.
    constexpr size_t kMaxRemoteIov = 64;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    struct iovec local{ buf, len };
    struct iovec remote[kMaxRemoteIov];
    size_t count = 0;
    uint64_t at = addr;
    size_t left = len;
    while (left > 0 && count < kMaxRemoteIov) {
        size_t chunk = std::min(left, page - static_cast<size_t>(at % page));
        if (count == kMaxRemoteIov - 1) chunk = left; // the rest in the last one
        remote[count++] = iovec{ reinterpret_cast<void*>(static_cast<uintptr_t>(at)), chunk };
        at += chunk;
        left -= chunk;
    }
    ssize_t n = process_vm_readv(pid, &local, 1, remote, count, 0);
    if (n > 0) {
        if (bytes_read) *bytes_read = static_cast<size_t>(n);
        return true;
    }
    // Fallback to /proc/<pid>/mem
    std::string mem_path = "/proc/" + std::to_string(pid) + "/mem";
    int fd = open(mem_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    ssize_t r = pread(fd, buf, len, static_cast<off_t>(addr));
    close(fd);
    if (r > 0) {
        if (bytes_read) *bytes_read = static_cast<size_t>(r);
        return true;
    }
    return false;
}

int64_t monotonic_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

bool launch_target_process(const ProfilerSettings& settings,
                           bool wait_for_parent_go,
                           bool ptrace_traceme,
                           LaunchedChild& out,
                           std::string& err) {
    out = LaunchedChild{};
    if (settings.executable.empty()) {
        err = "No executable configured.";
        return false;
    }

    int go_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    if (wait_for_parent_go && pipe(go_pipe) != 0) {
        err = std::string("pipe() failed: ") + std::strerror(errno);
        return false;
    }
    if (pipe2(err_pipe, O_CLOEXEC) != 0) {
        if (wait_for_parent_go) { close(go_pipe[0]); close(go_pipe[1]); }
        err = std::string("pipe2() failed: ") + std::strerror(errno);
        return false;
    }

    // Build argv and merged envp before fork() to keep child async-signal-safe.
    std::vector<std::string> arg_storage;
    arg_storage.push_back(settings.executable);
    for (auto& a : split_cmdline_args(settings.command_line_args)) {
        arg_storage.push_back(std::move(a));
    }
    std::vector<char*> argv;
    for (auto& s : arg_storage) argv.push_back(s.data());
    argv.push_back(nullptr);

    std::map<std::string, std::string> merged_env;
    if (environ) {
        for (char** ep = environ; *ep; ++ep) {
            std::string entry(*ep);
            auto eq = entry.find('=');
            if (eq != std::string::npos) {
                merged_env[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
        }
    }
    for (const auto& [k, v] : settings.environment_variables) {
        merged_env[k] = v;
    }
    std::vector<std::string> env_storage;
    env_storage.reserve(merged_env.size());
    for (const auto& [k, v] : merged_env) env_storage.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& s : env_storage) envp.push_back(s.data());
    envp.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        err = std::string("fork() failed: ") + std::strerror(errno);
        if (wait_for_parent_go) { close(go_pipe[0]); close(go_pipe[1]); }
        close(err_pipe[0]); close(err_pipe[1]);
        return false;
    }

    if (pid == 0) {
        close(err_pipe[0]);
        if (wait_for_parent_go) {
            close(go_pipe[1]);
            char b = 0;
            while (read(go_pipe[0], &b, 1) > 0) {}
            close(go_pipe[0]);
        }
        if (!settings.current_directory.empty()) {
            if (chdir(settings.current_directory.c_str()) != 0) {
                int e = errno;
                (void)write(err_pipe[1], &e, sizeof(e));
                _exit(126);
            }
        }
        if (ptrace_traceme) {
            ptrace(PTRACE_TRACEME, 0, nullptr, nullptr);
            raise(SIGSTOP);
        }
        execve(settings.executable.c_str(), argv.data(), envp.data());
        int e = errno;
        (void)write(err_pipe[1], &e, sizeof(e));
        _exit(127);
    }

    close(err_pipe[1]);
    if (wait_for_parent_go) {
        close(go_pipe[0]);
        out.go_pipe_write = go_pipe[1];
    } else if (!ptrace_traceme) {
        int child_errno = 0;
        if (read(err_pipe[0], &child_errno, sizeof(child_errno)) == sizeof(child_errno)) {
            int st = 0;
            waitpid(pid, &st, 0);
            close(err_pipe[0]);
            err = "execve(" + settings.executable + ") failed: " + std::strerror(child_errno);
            return false;
        }
    }
    close(err_pipe[0]);
    out.pid = pid;
    return true;
}

} // namespace lukesw
