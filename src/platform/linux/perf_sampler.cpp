#include "platform/linux/perf_sampler.hpp"
#include "platform/linux/procfs.hpp"
#include "platform/linux/symbol_resolver.hpp"
#include <algorithm>
#include <asm/perf_regs.h>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <linux/perf_event.h>
#include <map>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace lukesw {

namespace {

int sys_perf_event_open(perf_event_attr* attr, pid_t pid, int cpu, int group_fd, unsigned long flags) {
    return static_cast<int>(syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags));
}

// The registers the unwinder starts from. A 32-bit kernel has no r8-r15 and
// refuses the mask that asks for them; a 64-bit one gives them as 0 for an i386
// thread, whose sample says so in its ABI.
constexpr uint64_t kRegsMask =
    (1ULL << PERF_REG_X86_AX)  | (1ULL << PERF_REG_X86_BX)  | (1ULL << PERF_REG_X86_CX)  |
    (1ULL << PERF_REG_X86_DX)  | (1ULL << PERF_REG_X86_SI)  | (1ULL << PERF_REG_X86_DI)  |
    (1ULL << PERF_REG_X86_BP)  | (1ULL << PERF_REG_X86_SP)  | (1ULL << PERF_REG_X86_IP)
#if defined(__x86_64__)
    | (1ULL << PERF_REG_X86_R8)  | (1ULL << PERF_REG_X86_R9)  | (1ULL << PERF_REG_X86_R10) |
    (1ULL << PERF_REG_X86_R11) | (1ULL << PERF_REG_X86_R12) | (1ULL << PERF_REG_X86_R13) |
    (1ULL << PERF_REG_X86_R14) | (1ULL << PERF_REG_X86_R15)
#endif
    ;

constexpr int kNumMaskRegs = std::popcount(kRegsMask);
constexpr int kStackSampleBytes = 8192; // when the settings leave it to the backend
// A ring holds kRingSamples samples per thread, enough for one 25 ms poll interval at up
// to ~2.4 kHz: 128 pages (512 KiB with 4 KiB pages) for samples of ~8.3 KiB (stack copy +
// registers + header), more for larger copies. RingBuf::init steps down when
// perf_event_mlock_kb / RLIMIT_MEMLOCK refuse it.
constexpr size_t kRingSamples = 60;
constexpr size_t kRingDataPagesMin = 128;
constexpr size_t kRingDataPagesMax = 2048;

size_t ring_data_pages(size_t stack_bytes) {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t wanted = (kRingSamples * (stack_bytes + 512) + page - 1) / page;
    size_t pages = kRingDataPagesMin;
    while (pages < wanted && pages < kRingDataPagesMax) pages *= 2;
    return pages;
}

struct RingBuf {
    pid_t tid = 0;
    int fd = -1;
    void* base = MAP_FAILED;
    size_t mmap_len = 0;
    size_t data_size = 0; // power of 2
    size_t page_size = 4096;

    // Takes event_fd, closed with the ring even when init fails. min_data_pages:
    // the smallest ring worth having, one that holds a sample or two.
    bool init(int event_fd, size_t max_data_pages, size_t min_data_pages) {
        fd = event_fd;
        page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        // Step down power-of-two ring size to stay within /proc/sys/kernel/perf_event_mlock_kb
        for (size_t pages = max_data_pages; pages >= std::max<size_t>(min_data_pages, 2); pages /= 2) {
            data_size = pages * page_size;
            mmap_len = page_size + data_size;
            base = mmap(nullptr, mmap_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (base != MAP_FAILED) return true;
        }
        return false;
    }

    ~RingBuf() {
        if (base != MAP_FAILED) munmap(base, mmap_len);
        if (fd >= 0) close(fd);
    }

    RingBuf() = default;
    RingBuf(const RingBuf&) = delete;
    RingBuf& operator=(const RingBuf&) = delete;
};

void read_ring_bytes(const uint8_t* data, size_t mask, uint64_t tail, void* dst, size_t len) {
    size_t pos = static_cast<size_t>(tail) & mask;
    size_t first = std::min(len, mask + 1 - pos);
    std::memcpy(dst, data + pos, first);
    if (first < len) {
        std::memcpy(static_cast<uint8_t*>(dst) + first, data, len - first);
    }
}

struct ThreadTimeTrack {
    ThreadTimes start{};
    ThreadTimes end{};
    int64_t first_ms = 0;
    int64_t last_ms = 0;
    bool initialized = false;
};

void snapshot_thread_times(pid_t pid, std::map<pid_t, ThreadTimeTrack>& tracks) {
    int64_t now = monotonic_ms();
    for (pid_t tid : list_process_threads(pid)) {
        ThreadTimes tt{};
        if (!read_thread_times(pid, tid, tt)) continue;
        auto& tr = tracks[tid];
        if (!tr.initialized) {
            tr.start = tt;
            tr.first_ms = now;
            tr.initialized = true;
        }
        tr.end = tt;
        tr.last_ms = now;
    }
}

} // namespace

bool PerfEventSampler::run(const ProfilerSettings& settings,
                           uint32_t attach_pid,
                           SamplingProgress& progress,
                           ProfileData& out_profile,
                           const LogCallback& log) {
    out_profile.clear();
    out_profile.samples_are_from_x86 = false;
    progress.reset();

    auto emit = [&](bool err, const std::string& msg) {
        if (log) log(err, msg);
    };

    LaunchedChild child{};
    pid_t target_pid = static_cast<pid_t>(attach_pid);
    bool we_launched = !settings.attach_to_process;

    if (we_launched) {
        emit(false, "Launching target: " + settings.executable);
        std::string launch_err;
        if (!launch_target_process(settings, /*wait_for_parent_go=*/true, /*ptrace_traceme=*/false, child, launch_err)) {
            emit(true, launch_err);
            progress.finished_sampling = true;
            return false;
        }
        target_pid = child.pid;
    } else {
        if (target_pid <= 0 || !is_process_alive(target_pid)) {
            emit(true, "Target PID " + std::to_string(target_pid) + " is not running.");
            progress.finished_sampling = true;
            return false;
        }
        emit(false, "Attaching via perf_event_open to PID " + std::to_string(target_pid));
    }

    auto cleanup_child = [&]() {
        if (child.go_pipe_write >= 0) {
            close(child.go_pipe_write);
            child.go_pipe_write = -1;
        }
        if (we_launched && target_pid > 0) {
            kill(target_pid, SIGTERM);
            for (int i = 0; i < 10; ++i) {
                int st = 0;
                if (waitpid(target_pid, &st, WNOHANG) == target_pid) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            kill(target_pid, SIGKILL);
            int st = 0;
            waitpid(target_pid, &st, 0);
        }
    };

    // Configure perf_event_attr for user-space CPU sampling + DWARF stack capture
    perf_event_attr attr{};
    attr.size = sizeof(attr);
    attr.type = PERF_TYPE_SOFTWARE;
    attr.config = PERF_COUNT_SW_CPU_CLOCK;
    attr.freq = 1;
    attr.sample_freq = static_cast<uint64_t>(std::clamp(settings.sample_freq_hz, 50, 10000));
    attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_TIME |
                       PERF_SAMPLE_REGS_USER | PERF_SAMPLE_STACK_USER;
    attr.sample_regs_user = kRegsMask;
    const int stack_bytes = settings.stack_copy_or(kStackSampleBytes);
    const size_t ring_pages = ring_data_pages(static_cast<size_t>(stack_bytes));
    // Two samples at least: a smaller ring loses every sample of its thread.
    size_t ring_pages_min = 2;
    {
        const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        while (ring_pages_min * page < 2 * (static_cast<size_t>(stack_bytes) + 512) && ring_pages_min < ring_pages) ring_pages_min *= 2;
    }
    attr.sample_stack_user = static_cast<uint32_t>(stack_bytes);
    attr.exclude_kernel = settings.include_kernel ? 0 : 1;
    attr.exclude_hv = 1;
    attr.disabled = 1;
    attr.inherit = 0; // Required by Linux perf_mmap when cpu == -1; new threads attached dynamically
    attr.mmap = 1;
    attr.mmap2 = 1;
    attr.comm = 1;
    attr.task = 1;

    std::vector<pid_t> init_tids;
    if (we_launched) {
        init_tids.push_back(target_pid);
    } else {
        init_tids = list_process_threads(target_pid);
        if (init_tids.empty()) init_tids.push_back(target_pid);
    }

    std::vector<std::unique_ptr<RingBuf>> rings;
    std::set<pid_t> attached_tids;

    auto attach_tid = [&](pid_t tid, bool enable_now) -> bool {
        if (attached_tids.count(tid)) return true;
        // Still a thread of the target: a tid read from a fork record or /proc
        // may have ended and been given to another process since.
        if (tid != target_pid && access(("/proc/" + std::to_string(target_pid) + "/task/" + std::to_string(tid)).c_str(), F_OK) != 0) return false;
        perf_event_attr tattr = attr;
        tattr.disabled = enable_now ? 0 : 1;
        int fd = sys_perf_event_open(&tattr, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
        if (fd < 0) return false;
        auto rb = std::make_unique<RingBuf>();
        rb->tid = tid;
        if (!rb->init(fd, ring_pages, ring_pages_min)) return false; // rb closes fd
        rings.push_back(std::move(rb));
        attached_tids.insert(tid);
        return true;
    };

    for (size_t i = 0; i < init_tids.size(); ++i) {
        if (!attach_tid(init_tids[i], false) && i == 0) {
            emit(true, std::string("perf_event_open/mmap failed: ") + std::strerror(errno) +
                           " (check /proc/sys/kernel/perf_event_paranoid or try ptrace backend)");
            cleanup_child();
            progress.finished_sampling = true;
            return false;
        }
    }

    auto set_events_enabled = [&](bool enable) {
        unsigned long req = enable ? PERF_EVENT_IOC_ENABLE : PERF_EVENT_IOC_DISABLE;
        for (auto& rb : rings) ioctl(rb->fd, req, 0);
    };

    // Release launched child so it executes and maps its shared libraries
    if (we_launched && child.go_pipe_write >= 0) {
        close(child.go_pipe_write);
        child.go_pipe_write = -1;
        // Until it has run execve: its word size and modules are read next.
        wait_for_exec(target_pid, 2000);
        // Brief grace period for execve + dynamic linker to map libraries
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        int st = 0;
        if (waitpid(target_pid, &st, WNOHANG) == target_pid) {
            emit(true, "Target executable exited immediately (check binary path/libraries).");
            progress.finished_sampling = true;
            return false;
        }
    }

    // Start delay / manual start control
    const int start_delay = settings.sampling_start_delay;
    if (start_delay == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL) {
        progress.seconds_left_to_start = start_delay;
        while (!progress.started_sampling.load() && !progress.finished_sampling.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (!is_process_alive(target_pid)) {
                emit(true, "Target exited before sampling started.");
                progress.finished_sampling = true;
                break;
            }
        }
    } else if (start_delay > 0) {
        int64_t end_wait = monotonic_ms() + static_cast<int64_t>(start_delay) * 1000LL;
        while (monotonic_ms() < end_wait && !progress.started_sampling.load() && !progress.finished_sampling.load()) {
            progress.seconds_left_to_start = static_cast<int>((end_wait - monotonic_ms() + 999) / 1000);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    progress.seconds_left_to_start = 0;
    progress.started_sampling = true;

    if (progress.finished_sampling.load()) {
        cleanup_child();
        return false;
    }

    // Load initial modules & debug info via libdwfl + libdebuginfod
    SymbolResolver resolver;
    // Through a thread still running: a zombie leader has no maps to read.
    if (!resolver.init_for_process(live_thread(target_pid) ? live_thread(target_pid) : target_pid, settings, progress, log)) {
        cleanup_child();
        progress.finished_sampling = true;
        return false;
    }
    // The code views decode the instructions of an i386 target as 32-bit code.
    out_profile.samples_are_from_x86 = resolver.target_is_32();
#if defined(__i386__)
    // A 32-bit profiler sees a 64-bit program through 32 bits: its registers
    // and its addresses would be cut. It says so instead of sampling garbage.
    if (!resolver.target_is_32()) {
        emit(true, "This build of the profiler is 32-bit: it profiles 32-bit programs only.");
        cleanup_child();
        progress.finished_sampling = true;
        return false;
    }
#endif
    if (progress.finished_sampling.load()) {
        cleanup_child();
        return false;
    }

    std::map<pid_t, ThreadTimeTrack> time_tracks;
    snapshot_thread_times(target_pid, time_tracks);

    // Begin sampling! Attach any threads spawned during startup delay first.
    for (pid_t tid : list_process_threads(target_pid)) attach_tid(tid, false);
    set_events_enabled(true);
    bool currently_paused = false;

    const bool manual_duration = (settings.sampling_time == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL);
    int64_t sample_start_ms = monotonic_ms();
    int64_t end_ms = manual_duration ? 0 : (sample_start_ms + static_cast<int64_t>(settings.sampling_time) * 1000LL);
    progress.seconds_left_to_profile = settings.sampling_time;

    std::vector<uint8_t> rec_buf(65536);

    int64_t last_stat_poll = sample_start_ms;
    bool target_exited = false;
    // Threads a sampled thread created (PERF_RECORD_FORK, attr.task): attached
    // after the drain, which walks the rings, instead of at the next scan of
    // /proc, so a thread that lives a few ms is sampled too.
    std::vector<pid_t> forked_tids;
    // Threads that ended (PERF_RECORD_EXIT): their rings go once drained, so
    // short-lived threads do not keep fds and locked memory to the end.
    std::vector<pid_t> exited_tids;

    auto drain_one = [&](RingBuf& rb) {
        auto* meta = static_cast<perf_event_mmap_page*>(rb.base);
        const auto* data = static_cast<const uint8_t*>(rb.base) + rb.page_size;
        const size_t mask = rb.data_size - 1;
        uint64_t head = meta->data_head;
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t tail = meta->data_tail;

        while (tail < head) {
            perf_event_header hdr{};
            read_ring_bytes(data, mask, tail, &hdr, sizeof(hdr));
            if (hdr.size < sizeof(hdr) || tail + hdr.size > head) break;
            if (rec_buf.size() < hdr.size) rec_buf.resize(hdr.size);
            read_ring_bytes(data, mask, tail, rec_buf.data(), hdr.size);
            tail += hdr.size;

            const uint8_t* p = rec_buf.data() + sizeof(hdr);
            const uint8_t* end = rec_buf.data() + hdr.size;

            if (hdr.type == PERF_RECORD_FORK) {
                // pid, ppid, tid, ptid: a new thread of the target, or a child process
                if (p + 16 <= end) {
                    uint32_t fpid = 0, ftid = 0;
                    std::memcpy(&fpid, p, 4);
                    std::memcpy(&ftid, p + 8, 4);
                    if (static_cast<pid_t>(fpid) == target_pid) forked_tids.push_back(static_cast<pid_t>(ftid));
                }
            } else if (hdr.type == PERF_RECORD_EXIT) {
                if (p + 16 <= end) {
                    uint32_t epid = 0, etid = 0;
                    std::memcpy(&epid, p, 4);
                    std::memcpy(&etid, p + 8, 4);
                    if (static_cast<pid_t>(epid) == target_pid && static_cast<pid_t>(etid) != target_pid)
                        exited_tids.push_back(static_cast<pid_t>(etid));
                }
            } else if (hdr.type == PERF_RECORD_LOST) {
                if (p + 16 <= end) {
                    uint64_t lost = 0;
                    std::memcpy(&lost, p + 8, 8);
                    progress.lost_samples += lost;
                }
            } else if (hdr.type == PERF_RECORD_MMAP2) {
                if (p + 64 < end) {
                    uint64_t addr = 0, len = 0, pgoff = 0;
                    uint32_t prot = 0;
                    std::memcpy(&addr, p + 8, 8);
                    std::memcpy(&len, p + 16, 8);
                    std::memcpy(&pgoff, p + 24, 8);
                    std::memcpy(&prot, p + 56, 4);
                    const char* fname = reinterpret_cast<const char*>(p + 64);
                    size_t max_fn = static_cast<size_t>(end - (p + 64));
                    std::string path(fname, strnlen(fname, max_fn));
                    if ((prot & PROT_EXEC) && !path.empty() && path[0] == '/') {
                        resolver.report_mmap(path, addr, len, pgoff);
                    }
                }
            } else if (hdr.type == PERF_RECORD_SAMPLE) {
                if (p + 24 > end) continue;
                uint64_t ip = 0;
                uint32_t spid = 0, stid = 0;
                std::memcpy(&ip, p, 8); p += 8;
                std::memcpy(&spid, p, 4);
                std::memcpy(&stid, p + 4, 4); p += 8;
                p += 8; // time

                if (p + 8 > end) continue;
                uint64_t regs_abi = 0;
                std::memcpy(&regs_abi, p, 8); p += 8;

                const uint64_t* regs_ptr = nullptr;
                if (regs_abi != PERF_SAMPLE_REGS_ABI_NONE) {
                    if (p + kNumMaskRegs * 8 > end) continue;
                    regs_ptr = reinterpret_cast<const uint64_t*>(p);
                    p += kNumMaskRegs * 8;
                }

                const uint8_t* stack_ptr = nullptr;
                size_t stack_dyn_size = 0;
                if (p + 8 <= end) {
                    uint64_t stack_size = 0;
                    std::memcpy(&stack_size, p, 8); p += 8;
                    if (stack_size > 0 && p + stack_size + 8 <= end) {
                        stack_ptr = p;
                        p += stack_size;
                        uint64_t dyn = 0;
                        std::memcpy(&dyn, p, 8);
                        stack_dyn_size = static_cast<size_t>(std::min(dyn, stack_size));
                    }
                }

                std::vector<uint64_t> pcs;
                if (regs_ptr && stack_ptr && stack_dyn_size > 0) {
                    pcs = resolver.unwind(
                        target_pid, static_cast<pid_t>(stid),
                        unwind_regs_from_perf(regs_ptr, kRegsMask, regs_abi), stack_ptr, stack_dyn_size,
                        settings.sample_depth);
                } else if (ip != 0) {
                    pcs.push_back(ip);
                }

                if (pcs.empty()) continue;

                std::vector<StackFrame> frames;
                frames.reserve(pcs.size());
                for (size_t fi = 0; fi < pcs.size(); ++fi) {
                    StackFrame fr = resolver.resolve_address(pcs[fi]);
                    if (settings.stop_at_pc_outside_modules && fr.module_name.empty()) {
                        if (fi == 0) frames.push_back(std::move(fr));
                        break;
                    }
                    frames.push_back(std::move(fr));
                }

                if (!frames.empty()) {
                    const StackFrame& top = frames[0];
                    if (top.sym_start != 0 && !out_profile.has_memory_block(top.sym_start)) {
                        std::vector<uint8_t> code_bytes;
                        resolver.read_function_bytes(static_cast<pid_t>(stid), top.sym_start, top.sym_size, code_bytes);
                        out_profile.add_memory_block(top.sym_start, top.function_name, top.module_name, std::move(code_bytes));
                    }
                    out_profile.record_callstack(stid, frames);
                    progress.samples_taken++;
                }
            }
        }

        std::atomic_thread_fence(std::memory_order_release);
        meta->data_tail = tail;
    };

    auto drain_all = [&]() {
        for (size_t i = 0; i < rings.size(); ++i) drain_one(*rings[i]);
        for (pid_t tid : exited_tids) {
            for (size_t i = 0; i < rings.size(); ++i) {
                if (rings[i]->tid != tid) continue;
                rings.erase(rings.begin() + static_cast<std::ptrdiff_t>(i));
                attached_tids.erase(tid);
                break;
            }
        }
        exited_tids.clear();
        for (pid_t tid : forked_tids) attach_tid(tid, !currently_paused);
        forked_tids.clear();
    };

    while (!progress.finished_sampling.load()) {
        bool want_pause = progress.sampling_paused.load();
        if (want_pause != currently_paused) {
            set_events_enabled(!want_pause);
            currently_paused = want_pause;
            if (!want_pause && !manual_duration) {
                end_ms = monotonic_ms() + static_cast<int64_t>(progress.seconds_left_to_profile.load()) * 1000LL;
            }
        }

        std::vector<pollfd> pfds;
        pfds.reserve(rings.size());
        for (auto& rb : rings) pfds.push_back(pollfd{ rb->fd, POLLIN, 0 });
        poll(pfds.data(), pfds.size(), 25);
        // A thread whose event ended (it exited while sampling was paused, or
        // its PERF_RECORD_EXIT was lost) hangs up its fd: drained and released
        // like an exited one, or poll would return at once and spin.
        for (size_t i = 0; i < pfds.size() && i < rings.size(); ++i) {
            if (pfds[i].revents & (POLLHUP | POLLERR)) exited_tids.push_back(rings[i]->tid);
        }
        drain_all();

        int64_t now = monotonic_ms();
        if (now - last_stat_poll >= 100) {
            const std::vector<pid_t> live = list_process_threads(target_pid);
            for (pid_t tid : live) {
                attach_tid(tid, !currently_paused);
            }
            // And a thread gone from /proc whose ring is still here, for the same reasons.
            bool gone = false;
            for (auto& rb : rings) {
                if (std::find(live.begin(), live.end(), rb->tid) == live.end()) {
                    exited_tids.push_back(rb->tid);
                    gone = true;
                }
            }
            if (gone) drain_all();
            snapshot_thread_times(target_pid, time_tracks);
            last_stat_poll = now;
        }

        if (!currently_paused && !manual_duration) {
            int left = static_cast<int>((end_ms - now + 999) / 1000);
            progress.seconds_left_to_profile = std::max(0, left);
            if (now >= end_ms) break;
        }

        if (we_launched) {
            int st = 0;
            if (waitpid(target_pid, &st, WNOHANG) == target_pid) {
                drain_all();
                emit(false, "Target process exited.");
                target_exited = true;
                target_pid = -1;
                break;
            }
        } else if (!is_process_alive(target_pid)) {
            drain_all();
            emit(false, "Target process exited.");
            target_exited = true;
            break;
        }
    }

    set_events_enabled(false);
    currently_paused = true; // a thread forked at the end is attached disabled
    drain_all();
    if (!target_exited && target_pid > 0) snapshot_thread_times(target_pid, time_tracks);

    rings.clear();
    cleanup_child();

    // Populate per-thread CPU and running times
    for (auto& [tid, tsi] : out_profile.thread_samples) {
        auto it = time_tracks.find(static_cast<pid_t>(tid));
        if (it != time_tracks.end() && it->second.initialized) {
            tsi.user_time_ms = std::max<int64_t>(0, it->second.end.user_ms - it->second.start.user_ms);
            tsi.kernel_time_ms = std::max<int64_t>(0, it->second.end.kernel_ms - it->second.start.kernel_ms);
            tsi.running_time_ms = std::max<int64_t>(0, it->second.last_ms - it->second.first_ms);
        }
    }

    out_profile.sort_all_threads();
    if (!out_profile.thread_samples.empty()) {
        // Select thread with most CPU time / samples by default
        auto best = out_profile.thread_samples.begin();
        for (auto it = out_profile.thread_samples.begin(); it != out_profile.thread_samples.end(); ++it) {
            if (it->second.total_samples > best->second.total_samples) best = it;
        }
        best->second.selected_for_display = true;
    }
    out_profile.produce_display_data();

    double elapsed_s = std::max(0.001, static_cast<double>(monotonic_ms() - sample_start_ms) / 1000.0);
    char summary[256];
    std::snprintf(summary, sizeof(summary),
                  "Done (perf_event_open): %d samples collected in %.2fs (%.1f samples/s, %llu lost, %.1f%%).",
                  progress.samples_taken.load(), elapsed_s,
                  static_cast<double>(progress.samples_taken.load()) / elapsed_s,
                  static_cast<unsigned long long>(progress.lost_samples.load()), lost_samples_pct(progress));
    emit(false, summary);
    if (lost_samples_pct(progress) > kLostSamplesWarnPct) {
        emit(true, "The kernel dropped " + lost_samples_text(progress) +
                       ": lower the frequency or --stack-bytes, or raise perf_event_mlock_kb.");
    }
    progress.finished_sampling = true;
    out_profile.dirty_unsaved = true;
    return progress.samples_taken.load() > 0;
}

double lost_samples_pct(const SamplingProgress& progress) {
    const double lost = static_cast<double>(progress.lost_samples.load());
    const double all = lost + static_cast<double>(progress.samples_taken.load());
    return all > 0 ? 100.0 * lost / all : 0.0;
}

std::string lost_samples_text(const SamplingProgress& progress) {
    const uint64_t lost = progress.lost_samples.load();
    if (lost == 0) return "";
    char text[64];
    std::snprintf(text, sizeof(text), "%llu lost (%.1f%% of all)", static_cast<unsigned long long>(lost), lost_samples_pct(progress));
    return text;
}

} // namespace lukesw
