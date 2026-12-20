#include "core/callgraph_layout.hpp"
#include "core/disassembler.hpp"
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "platform/linux/procfs.hpp"
#include "platform/sampler_backend.hpp"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <linux/perf_event.h>
#include <string>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// ctest reads this exit code as "skipped" (SKIP_RETURN_CODE in CMakeLists.txt).
static constexpr int kSkipped = 77;

// Whether this system lets the test sample at all: perf_event_paranoid and
// Yama's ptrace_scope can forbid it, as in a clean chroot or a container.
static const char* sampling_forbidden() {
    perf_event_attr attr{};
    attr.size = sizeof(attr);
    attr.type = PERF_TYPE_SOFTWARE;
    attr.config = PERF_COUNT_SW_CPU_CLOCK;
    attr.exclude_kernel = 1;
    const long fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
    if (fd < 0 && (errno == EACCES || errno == EPERM)) return "perf_event_open is not allowed (perf_event_paranoid)";
    if (fd >= 0) close(static_cast<int>(fd));
    std::ifstream scope("/proc/sys/kernel/yama/ptrace_scope");
    int level = 0;
    if (scope >> level && level >= 3) return "ptrace is disabled (yama/ptrace_scope 3)";
    return nullptr;
}

static int checks = 0, failures = 0;
#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg)); } } while (0)

// What a suite samples: the multi-threaded 64-bit target, or the i386 one.
struct Target {
    const char* executable;
    const char* alpha;  // burns the CPU
    const char* beta;   // calls alpha
    const char* source; // of alpha
    bool is_32;
    size_t threads;     // that burn
};
static const Target kTarget64{ TEST_TARGET_BIN, "burn_alpha", "burn_beta", "test_sampler_target.cpp", false, 2 };
static const Target kTarget32{ TEST_TARGET32_BIN, "burn32_alpha", "burn32_beta", "test_sampler_target32.c", true, 1 };

static void run_backend_suite(lukesw::SamplingBackend kind, const char* tag, int freq_hz, uint64_t min_samples,
                              int stack_bytes = 0, const Target& target = kTarget64) {
    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = target.executable;
    ps.sampling_start_delay = 0;
    ps.sampling_time = 1;
    ps.sample_freq_hz = freq_hz;
    ps.sample_depth = 0;
    ps.use_debuginfod = false; // local target already has -g DWARF; keep test fast & offline
    ps.backend = kind;
    ps.stack_copy_bytes = stack_bytes;

    auto backend = lukesw::create_sampler_backend(kind);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    auto log_cb = [tag](bool err, const std::string& msg) {
        std::fprintf(err ? stderr : stdout, "[%s] %s\n", tag, msg.c_str());
    };

    bool ok = backend->run(ps, 0, prog, profile, log_cb);
    CHECK(ok, (std::string(tag) + ": run succeeds on multi-threaded target without root").c_str());
    CHECK(prog.samples_taken.load() >= min_samples, (std::string(tag) + ": collected expected minimum samples").c_str());
    // A full ring drops samples silently from the profile; the kernel only reports how many.
    const uint64_t taken = prog.samples_taken.load();
    const uint64_t lost = prog.lost_samples.load();
    CHECK(lost * 100 <= (taken + lost) * 2, (std::string(tag) + ": lost at most 2% of samples (" +
                                             std::to_string(lost) + " of " + std::to_string(taken + lost) + ")").c_str());
    CHECK(profile.thread_samples.size() >= target.threads, (std::string(tag) + ": captured samples across the threads that burn").c_str());
    CHECK(profile.samples_are_from_x86 == target.is_32, (std::string(tag) + ": knows the word size of the target").c_str());

    // Select all threads for unified inspection
    for (auto& [tid, _] : profile.thread_samples) profile.select_thread(tid, true);
    profile.produce_display_data();
    CHECK(profile.displayed != nullptr, (std::string(tag) + ": displayed sample info populated").c_str());

    lukesw::FunctionSample* alpha_fs = nullptr;
    if (profile.displayed) {
        for (auto* fs : profile.displayed->sorted_function_samples) {
            if (fs->function_name.find(target.alpha) != std::string::npos) {
                alpha_fs = fs;
                break;
            }
        }
    }
    CHECK(alpha_fs != nullptr, (std::string(tag) + ": burn_alpha resolved via libdwfl + __cxa_demangle").c_str());
    if (alpha_fs) {
        CHECK(alpha_fs->file_name.find(target.source) != std::string::npos,
              (std::string(tag) + ": burn_alpha DWARF source filename resolved").c_str());
        CHECK(alpha_fs->min_line > 0 && alpha_fs->max_line >= alpha_fs->min_line,
              (std::string(tag) + ": burn_alpha DWARF line numbers resolved").c_str());

        bool saw_beta_caller = false;
        for (const auto& c : alpha_fs->callgraph) {
            if (c.function_sample && c.function_sample->function_name.find(target.beta) != std::string::npos) {
                saw_beta_caller = true;
            }
        }
        CHECK(saw_beta_caller, (std::string(tag) + ": DWARF CFI unwind found burn_beta calling burn_alpha").c_str());

        lukesw::DisasmResult dis;
        CHECK(lukesw::disassemble_function(profile, alpha_fs->function_name, alpha_fs->module_name, dis),
              (std::string(tag) + ": Zydis disassembled burn_alpha from ELF bytes").c_str());
        CHECK(!dis.lines.empty() && dis.max_samples > 0, (std::string(tag) + ": disassembly has IP hits").c_str());

        lukesw::CallGraphLayout gl;
        CHECK(lukesw::build_callgraph_layout(alpha_fs, profile.displayed, ps, false, gl),
              (std::string(tag) + ": Graphviz built call graph for burn_alpha").c_str());
        CHECK(gl.nodes.size() >= 2 && gl.edges.size() >= 1, (std::string(tag) + ": call graph has >= 2 nodes and >= 1 edge").c_str());
        bool nodes_ok = true;
        for (const auto& nd : gl.nodes) {
            if (nd.w < 20.0f || nd.h < 10.0f) nodes_ok = false;
        }
        CHECK(nodes_ok, (std::string(tag) + ": Graphviz nodes have valid width/height").c_str());
    }
}

// Threads of 15 ms, one after another: ptrace traces each as it is created
// (PTRACE_O_TRACECLONE), where finding them in /proc every 100 ms would see
// one in seven at most.
static void run_short_threads(lukesw::SamplingBackend kind, const char* tag) {
    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = TEST_TARGET_BIN;
    ps.command_line_args = "short";
    ps.sampling_start_delay = 0;
    ps.sampling_time = 1;
    ps.sample_freq_hz = 250;
    ps.sample_depth = 0;
    ps.use_debuginfod = false;
    ps.backend = kind;

    auto backend = lukesw::create_sampler_backend(kind);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    auto log_cb = [tag](bool err, const std::string& msg) {
        std::fprintf(err ? stderr : stdout, "[%s] %s\n", tag, msg.c_str());
    };
    const bool ok = backend->run(ps, 0, prog, profile, log_cb);
    CHECK(ok, (std::string(tag) + ": run succeeds on a target of short threads").c_str());
    // Over a second about 60 threads live; the main one is sampled too.
    const size_t threads = profile.thread_samples.size();
    CHECK(threads >= 25, (std::string(tag) + ": sampled most short threads (" + std::to_string(threads) + ")").c_str());
}

// Settings to launch the test target with args, sampling for a second.
static lukesw::ProfilerSettings target_settings(lukesw::SamplingBackend kind, const char* args, int freq_hz) {
    lukesw::ProfilerSettings ps;
    ps.attach_to_process = false;
    ps.executable = TEST_TARGET_BIN;
    ps.command_line_args = args;
    ps.sampling_start_delay = 0;
    ps.sampling_time = 1;
    ps.sample_freq_hz = freq_hz;
    ps.sample_depth = 0;
    ps.use_debuginfod = false;
    ps.backend = kind;
    return ps;
}

static void quiet(bool, const std::string&) {}

// The main thread ends first and the leader stays a zombie: ptrace neither
// waits on it every sweep (which held the rate to ~66 Hz) nor at the end
// (which hung "Stop").
static void run_leader_exit() {
    auto ps = target_settings(lukesw::SamplingBackend::Ptrace, "leader-exit", 250);
    auto backend = lukesw::create_sampler_backend(ps.backend);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    const auto begin = std::chrono::steady_clock::now();
    const bool ok = backend->run(ps, 0, prog, profile, quiet);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    CHECK(ok && seconds < 3.5, ("ptrace with a zombie leader: the run ends (" + std::to_string(seconds) + " s)").c_str());
    CHECK(prog.samples_taken.load() >= 150, ("ptrace with a zombie leader: samples at the rate asked (" +
                                             std::to_string(prog.samples_taken.load()) + " at 250 Hz)").c_str());
}

// A program stopped by job control while sampled stays stopped (PTRACE_LISTEN,
// not PTRACE_CONT), runs again on SIGCONT, and keeps running once detached.
static void run_job_control() {
    const pid_t pid = fork();
    if (pid == 0) {
        execl(TEST_TARGET_BIN, TEST_TARGET_BIN, static_cast<char*>(nullptr));
        _exit(127);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto ps = target_settings(lukesw::SamplingBackend::Ptrace, "", 250);
    ps.attach_to_process = true;
    auto backend = lukesw::create_sampler_backend(ps.backend);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    char stopped = 0, woken = 0;
    std::thread signals([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        kill(pid, SIGSTOP);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stopped = lukesw::thread_state(pid, pid);
        kill(pid, SIGCONT);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        woken = lukesw::thread_state(pid, pid);
    });
    const bool ok = backend->run(ps, static_cast<uint32_t>(pid), prog, profile, quiet);
    signals.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const char after = lukesw::thread_state(pid, pid);
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    CHECK(ok, "ptrace attached to a program stopped and woken while sampled");
    CHECK(stopped == 'T' || stopped == 't', (std::string("SIGSTOP stops it while sampled (state ") + (stopped ? stopped : '?') + ")").c_str());
    CHECK(woken == 'R' || woken == 'S', (std::string("SIGCONT runs it again (state ") + (woken ? woken : '?') + ")").c_str());
    CHECK(after == 'R' || after == 'S', (std::string("detached, it runs on (state ") + (after ? after : '?') + ")").c_str());
}

// Threads that end while sampling is paused: perf gets no PERF_RECORD_EXIT for
// them, and their hung-up fds must not make the loop spin.
static void run_paused_short_threads() {
    auto ps = target_settings(lukesw::SamplingBackend::PerfEvent, "short", 999);
    auto backend = lukesw::create_sampler_backend(ps.backend);
    lukesw::SamplingProgress prog;
    lukesw::ProfileData profile;
    std::thread pause([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        prog.sampling_paused = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        prog.sampling_paused = false;
    });
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    const auto begin = std::chrono::steady_clock::now();
    const bool ok = backend->run(ps, 0, prog, profile, quiet);
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    pause.join();
    getrusage(RUSAGE_SELF, &after);
    auto seconds = [](const timeval& t) { return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6; };
    const double cpu = seconds(after.ru_utime) - seconds(before.ru_utime) + seconds(after.ru_stime) - seconds(before.ru_stime);
    CHECK(ok, "perf with threads ending while paused");
    CHECK(cpu < wall * 0.6, ("perf with threads ending while paused: no spin (" + std::to_string(cpu) + " s of CPU in " +
                             std::to_string(wall) + " s)").c_str());
}

int main() {
    if (const char* why = sampling_forbidden()) {
        std::printf("skipped: %s\n", why);
        return kSkipped;
    }
    auto procs = lukesw::enumerate_processes();
    CHECK(!procs.empty(), "enumerate_processes returns running processes");

    {
        lukesw::SamplingProgress none, some;
        some.samples_taken = 970;
        some.lost_samples = 30;
        CHECK(lukesw::lost_samples_text(none).empty() && lukesw::lost_samples_pct(none) == 0.0, "no loss, no text");
        CHECK(lukesw::lost_samples_text(some) == "30 lost (3.0% of all)" && lukesw::lost_samples_pct(some) > lukesw::kLostSamplesWarnPct,
              "30 of 1000 lost is 3% and warns");
    }
    run_backend_suite(lukesw::SamplingBackend::PerfEvent, "perf_event_open", 999, 50);
    // High rate: each sample carries an 8 KiB stack copy, so this is what fills the ring.
    run_backend_suite(lukesw::SamplingBackend::PerfEvent, "perf_event_open@4kHz", 4000, 200);
    // The largest copy perf takes: the ring grows with it and still keeps every sample.
    run_backend_suite(lukesw::SamplingBackend::PerfEvent, "perf_event_open@64KiB", 999, 50, lukesw::ProfilerSettings::STACK_COPY_MAX);
    run_backend_suite(lukesw::SamplingBackend::Ptrace, "ptrace+libdwfl", 250, 30);
    if (*TEST_TARGET32_BIN) {
        run_backend_suite(lukesw::SamplingBackend::PerfEvent, "perf_event_open i386", 999, 50, 0, kTarget32);
        run_backend_suite(lukesw::SamplingBackend::Ptrace, "ptrace+libdwfl i386", 250, 30, 0, kTarget32);
    } else {
        std::printf("i386 target not built (no -m32 in the C compiler): its suites are skipped\n");
    }
    run_short_threads(lukesw::SamplingBackend::PerfEvent, "perf_event_open short threads");
    run_short_threads(lukesw::SamplingBackend::Ptrace, "ptrace short threads");
    run_leader_exit();
    run_job_control();
    run_paused_short_threads();

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
