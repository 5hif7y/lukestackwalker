#include "platform/linux/ptrace_sampler.hpp"
#include "platform/linux/perf_sampler.hpp"
#include "platform/linux/procfs.hpp"
#include "platform/linux/symbol_resolver.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace lukesw {

namespace {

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
        ThreadTimes t{};
        if (!read_thread_times(pid, tid, t)) continue;
        auto& tr = tracks[tid];
        if (!tr.initialized) {
            tr.start = t;
            tr.first_ms = now;
            tr.initialized = true;
        }
        tr.end = t;
        tr.last_ms = now;
    }
}

// Bytes of stack copied from RSP up for each sample. Unlike perf, which caps the
// copy at 8 KiB in the kernel, the copy costs only process_vm_readv while the
// thread is stopped, so deeper engine stacks still unwind to their roots.
constexpr int kStackCopyBytes = 32 * 1024; // when the settings leave it to the backend

// The registers PTRACE_GETREGS gave, in the DWARF numbering of the target's ABI.
// A 64-bit kernel gives the 64-bit layout for an i386 thread too, its registers
// in the low halves.
UnwindRegs unwind_regs_from_ptrace(const user_regs_struct& r, bool target_is_32) {
    UnwindRegs out;
#if defined(__x86_64__)
    if (target_is_32) {
        const uint64_t regs[9] = { r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.rip };
        for (int i = 0; i < 9; ++i) out.dwarf[i] = regs[i] & 0xffffffffu;
        out.count = 9;
        out.pc = r.rip & 0xffffffffu;
        out.sp = r.rsp & 0xffffffffu;
        return out;
    }
    const uint64_t regs[17] = {
        r.rax, r.rdx, r.rcx, r.rbx, r.rsi, r.rdi, r.rbp, r.rsp,
        r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15, r.rip,
    };
    std::memcpy(out.dwarf, regs, sizeof(regs));
    out.count = 17;
    out.pc = r.rip;
    out.sp = r.rsp;
#elif defined(__i386__)
    (void)target_is_32; // every program of a 32-bit system is
    const uint32_t regs[9] = {
        static_cast<uint32_t>(r.eax), static_cast<uint32_t>(r.ecx), static_cast<uint32_t>(r.edx),
        static_cast<uint32_t>(r.ebx), static_cast<uint32_t>(r.esp), static_cast<uint32_t>(r.ebp),
        static_cast<uint32_t>(r.esi), static_cast<uint32_t>(r.edi), static_cast<uint32_t>(r.eip),
    };
    for (int i = 0; i < 9; ++i) out.dwarf[i] = regs[i];
    out.count = 9;
    out.pc = regs[8];
    out.sp = regs[4];
#else
#error "the ptrace backend reads x86 registers"
#endif
    return out;
}

// Wait with a short bounded spin/sleep for a ptrace-stopped TID to report status.
// Returns:  1 = stopped (out_status valid), 0 = timed out, -1 = exited/gone.
int wait_tid_stopped(pid_t tid, int& out_status, int max_wait_us) {
    int waited = 0;
    while (waited <= max_wait_us) {
        int st = 0;
        pid_t r = waitpid(tid, &st, __WALL | WNOHANG);
        if (r == tid) {
            out_status = st;
            if (WIFEXITED(st) || WIFSIGNALED(st)) return -1;
            if (WIFSTOPPED(st)) return 1;
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1; // ECHILD
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        waited += 100;
    }
    return 0;
}

// Blocks until a thread that PTRACE_INTERRUPT was sent to reports. The interrupt
// always ends in a stop, or in the exit of a thread that was dying, so this cannot
// wait forever. Returns: 1 = stopped (out_status valid), -1 = exited/gone.
int wait_tid_interrupted(pid_t tid, int& out_status) {
    for (;;) {
        int st = 0;
        pid_t r = waitpid(tid, &st, __WALL);
        if (r == tid) {
            out_status = st;
            return WIFSTOPPED(st) ? 1 : -1;
        }
        if (r < 0 && errno == EINTR) continue;
        return -1;
    }
}

// The signal of a signal-delivery stop, which the resume delivers. With
// PTRACE_SEIZE and no exec or syscall tracing, a SIGTRAP there is the
// program's own, delivered too; event stops (STOP, CLONE...) carry none.
int signal_to_forward_on_resume(int wait_status) {
    if (!WIFSTOPPED(wait_status)) return 0;
    const int event = (wait_status >> 16) & 0xFFFF;
    if (event != 0) return 0; // PTRACE_EVENT_STOP / CLONE / EXIT / etc.
    return WSTOPSIG(wait_status);
}

// A group-stop: job control stopped the program (SIGSTOP, SIGTSTP, SIGTTIN,
// SIGTTOU), which a seized thread reports as PTRACE_EVENT_STOP with that signal.
bool group_stop(int wait_status) {
    if (!WIFSTOPPED(wait_status) || (wait_status >> 16) != PTRACE_EVENT_STOP) return false;
    const int sig = WSTOPSIG(wait_status);
    return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

enum class Resumed { Running, Listening, Gone };

// Resumes tid from the stop in wait_status: a group-stop with PTRACE_LISTEN,
// so the program stays stopped as it was asked to be (Ctrl+Z, kill -STOP) and
// reports again when SIGCONT wakes it; any other stop with PTRACE_CONT,
// delivering the signal it was stopped to receive.
Resumed resume_thread(pid_t tid, int wait_status) {
    if (group_stop(wait_status)) {
        if (ptrace(PTRACE_LISTEN, tid, 0, 0) == 0) return Resumed::Listening;
        return errno == ESRCH ? Resumed::Gone : Resumed::Running;
    }
    const long forward = signal_to_forward_on_resume(wait_status);
    if (ptrace(PTRACE_CONT, tid, 0, reinterpret_cast<void*>(forward)) == 0) return Resumed::Running;
    return errno == ESRCH ? Resumed::Gone : Resumed::Running;
}

// Lets go of a process a traced thread created with clone() without
// CLONE_THREAD: traced from its first stop, as TRACECLONE does, but not a
// thread of the target. Its first stop always comes.
void let_go(pid_t pid) {
    int st = 0;
    while (waitpid(pid, &st, __WALL) < 0 && errno == EINTR) {}
    if (WIFSTOPPED(st)) ptrace(PTRACE_DETACH, pid, 0, 0);
}

// The thread a traced thread just created, when the stop in wait_status is the
// PTRACE_EVENT_CLONE of PTRACE_O_TRACECLONE: the kernel traces it already, and it
// starts in a stop of its own that someone has to resume. 0 for any other stop.
pid_t cloned_thread(pid_t tid, int wait_status) {
    if (!WIFSTOPPED(wait_status) || (wait_status >> 16) != PTRACE_EVENT_CLONE) return 0;
    unsigned long born = 0;
    if (ptrace(PTRACE_GETEVENTMSG, tid, 0, &born) != 0) return 0;
    return static_cast<pid_t>(born);
}

} // namespace

bool PtraceSampler::run(const ProfilerSettings& settings,
                        uint32_t attach_pid,
                        SamplingProgress& progress,
                        ProfileData& out_profile,
                        const LogCallback& log) {
    progress.reset();
    out_profile.clear();

    auto emit = [&](bool err, const std::string& msg) {
        if (log) log(err, msg);
    };

    pid_t target_pid = -1;
    LaunchedChild child{};
    bool we_launched = false;

    if (settings.attach_to_process) {
        if (attach_pid == 0) {
            emit(true, "Attach mode selected but no target PID was specified.");
            progress.finished_sampling = true;
            return false;
        }
        target_pid = static_cast<pid_t>(attach_pid);
        if (!is_process_alive(target_pid)) {
            emit(true, "Target PID " + std::to_string(target_pid) + " is not running.");
            progress.finished_sampling = true;
            return false;
        }
        emit(false, "Attaching (ptrace + libdwfl) to PID " + std::to_string(target_pid) + "...");
    } else {
        std::string err;
        if (!launch_target_process(settings, /*wait_for_parent_go=*/true, /*ptrace_traceme=*/false, child, err)) {
            emit(true, "Failed to launch target: " + err);
            progress.finished_sampling = true;
            return false;
        }
        target_pid = child.pid;
        we_launched = true;
        emit(false, "Launching target (ptrace + libdwfl): " + settings.executable);
    }

    std::set<pid_t> seized_tids;
    // Threads in a group-stop, resumed with PTRACE_LISTEN: not sampled until
    // SIGCONT wakes them and they report again.
    std::set<pid_t> listening;
    // What clone() created: a thread of the target, or a process of its own.
    auto is_thread = [&](pid_t born) {
        return thread_state(target_pid, born) != 0;
    };
    // Whether tid is the group leader, gone zombie while other threads run on
    // (pthread_exit of main): it reports no stop until every thread ends.
    auto zombie_leader = [&](pid_t tid) {
        return tid == target_pid && thread_state(target_pid, tid) == 'Z';
    };
    // Threads PTRACE_DETACH refused: they stay traced by us, so when they die only
    // our waitpid(__WALL) reaps them, and until then their group leader cannot be.
    std::vector<pid_t> undetached_tids;

    auto detach_all = [&]() {
        // A stop collected here can be the clone of a thread we have not seen
        // yet, traced already: it goes to the list too, or it would stay stopped.
        std::vector<pid_t> pending(seized_tids.begin(), seized_tids.end());
        std::set<pid_t> done;
        while (!pending.empty()) {
            const pid_t tid = pending.back();
            pending.pop_back();
            if (!done.insert(tid).second) continue;
            int st = 0;
            pid_t r = waitpid(tid, &st, __WALL | WNOHANG);
            if (r == 0 && zombie_leader(tid)) continue; // no stop would come: waiting hung "Stop"
            if (r == 0) {
                // PTRACE_DETACH needs the thread stopped. A bounded wait here gave up
                // before the scheduler ran the thread (stops took up to ~75 ms under
                // load), and the detach then failed.
                if (ptrace(PTRACE_INTERRUPT, tid, 0, 0) == 0 && wait_tid_interrupted(tid, st) < 0) {
                    continue; // exited and reaped
                }
            } else if (r == tid && !WIFSTOPPED(st)) {
                continue; // exited and reaped
            }
            if (const pid_t born = cloned_thread(tid, st)) {
                if (is_thread(born)) pending.push_back(born);
                else let_go(born);
            }
            // The stop collected may be a signal on its way to the thread rather
            // than our interrupt: the detach delivers it, or it would be lost.
            const long forward = signal_to_forward_on_resume(st);
            if (ptrace(PTRACE_DETACH, tid, 0, reinterpret_cast<void*>(forward)) != 0 && errno != ESRCH) {
                undetached_tids.push_back(tid);
            }
        }
        seized_tids.clear();
    };

    // Reaps what we still trace, then the leader; __WALL also waits for non-leader threads.
    auto reap_target = [&]() {
        int st = 0;
        for (pid_t tid : undetached_tids) {
            if (tid != target_pid) waitpid(tid, &st, __WALL);
        }
        undetached_tids.clear();
        waitpid(target_pid, &st, __WALL);
    };

    auto cleanup_all = [&]() {
        if (child.go_pipe_write >= 0) {
            close(child.go_pipe_write);
            child.go_pipe_write = -1;
        }
        if (we_launched && target_pid > 0) {
            detach_all();
            kill(target_pid, SIGTERM);
            for (int i = 0; i < 10; ++i) {
                int st = 0;
                if (waitpid(target_pid, &st, WNOHANG) == target_pid) {
                    target_pid = -1;
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            kill(target_pid, SIGKILL);
            reap_target();
            target_pid = -1;
        } else {
            detach_all();
        }
    };

    // Release launched child so execve and dynamic linker run cleanly
    if (we_launched && child.go_pipe_write >= 0) {
        close(child.go_pipe_write);
        child.go_pipe_write = -1;
        // Until it has run execve: what is read of it next (its word size, its
        // modules) is of the program, not of this process forked.
        wait_for_exec(target_pid, 2000);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        int st = 0;
        if (waitpid(target_pid, &st, WNOHANG) == target_pid) {
            emit(true, "Target executable exited immediately (check binary path/libraries).");
            target_pid = -1;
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
        cleanup_all();
        return false;
    }

    // Initialize libdwfl + libdebuginfod for the target process
    SymbolResolver resolver;
    // Through a thread still running: a zombie leader has no maps to read.
    if (!resolver.init_for_process(live_thread(target_pid) ? live_thread(target_pid) : target_pid, settings, progress, log)) {
        cleanup_all();
        progress.finished_sampling = true;
        return false;
    }
    if (progress.finished_sampling.load()) {
        cleanup_all();
        return false;
    }
    // The code views decode the instructions of an i386 target as 32-bit code.
    out_profile.samples_are_from_x86 = resolver.target_is_32();
#if defined(__i386__)
    // A 32-bit profiler sees a 64-bit program through 32 bits: its registers
    // and its addresses would be cut. It says so instead of sampling garbage.
    if (!resolver.target_is_32()) {
        emit(true, "This build of the profiler is 32-bit: it profiles 32-bit programs only.");
        cleanup_all();
        progress.finished_sampling = true;
        return false;
    }
#endif

    auto seize_tid = [&](pid_t tid) -> bool {
        if (seized_tids.count(tid)) return true;
        // TRACECLONE: the threads it creates are traced from their first
        // instruction, so a short one is sampled too, which the refresh of the
        // list every 100 ms would miss.
        if (ptrace(PTRACE_SEIZE, tid, 0, reinterpret_cast<void*>(static_cast<uintptr_t>(PTRACE_O_TRACECLONE))) != 0) {
            // Traced already, by us: a clone whose new thread we could not
            // learn of (PTRACE_GETEVENTMSG failed). It is ours to sample.
            const int why = errno;
            if (why != EPERM || thread_tracer(tid) != getpid()) {
                errno = why; // what the caller reports
                return false;
            }
        }
        seized_tids.insert(tid);
        return true;
    };

    // Seize all currently running threads of the target process
    bool any_seized = false;
    int last_errno = 0;
    for (pid_t tid : list_process_threads(target_pid)) {
        if (seize_tid(tid)) {
            any_seized = true;
        } else {
            last_errno = errno;
        }
    }
    if (!any_seized) {
        emit(true, std::string("ptrace(PTRACE_SEIZE) failed: ") + std::strerror(last_errno) +
                       " (check /proc/sys/kernel/yama/ptrace_scope or grant CAP_SYS_PTRACE)");
        cleanup_all();
        progress.finished_sampling = true;
        return false;
    }

    std::map<pid_t, ThreadTimeTrack> time_tracks;
    snapshot_thread_times(target_pid, time_tracks);

    const bool manual_duration = (settings.sampling_time == ProfilerSettings::SAMPLINGTIME_MANUALCONTROL);
    const int period_us = std::clamp(1000000 / std::max(1, settings.sample_freq_hz), 1000, 100000);
    int64_t sample_start_ms = monotonic_ms();
    int64_t end_ms = manual_duration ? 0 : (sample_start_ms + static_cast<int64_t>(settings.sampling_time) * 1000LL);
    progress.seconds_left_to_profile = settings.sampling_time;

    int64_t last_refresh_ms = sample_start_ms;
    // How long each sampled thread stays stopped: from the interrupt to PTRACE_CONT.
    uint64_t stops = 0;
    double stopped_us_total = 0.0;
    double stopped_us_max = 0.0;
    int64_t last_maps_ms = sample_start_ms;
    bool currently_paused = false;
    bool target_exited = false;
    std::vector<uint8_t> stack_copy(static_cast<size_t>(settings.stack_copy_or(kStackCopyBytes)));

    // Resumes the threads stopped without our interrupt: a thread that created
    // another waits at its PTRACE_EVENT_CLONE until we collect it, the new one
    // at its first stop. Between sweeps, so neither waits for the next one.
    auto serve_stops = [&]() {
        std::vector<pid_t> tids(seized_tids.begin(), seized_tids.end());
        for (pid_t tid : tids) {
            int st = 0;
            const pid_t r = waitpid(tid, &st, __WALL | WNOHANG);
            if (r == 0) continue;
            if (r < 0 || WIFEXITED(st) || WIFSIGNALED(st)) {
                if (r == tid || errno == ECHILD) seized_tids.erase(tid);
                continue;
            }
            if (!WIFSTOPPED(st)) continue;
            if (const pid_t born = cloned_thread(tid, st)) {
                if (is_thread(born)) seized_tids.insert(born);
                else let_go(born);
            }
            switch (resume_thread(tid, st)) {
            case Resumed::Listening: listening.insert(tid); break;
            case Resumed::Gone: seized_tids.erase(tid); listening.erase(tid); break;
            case Resumed::Running: listening.erase(tid); break;
            }
        }
    };

    while (!progress.finished_sampling.load()) {
        bool want_pause = progress.sampling_paused.load();
        if (want_pause != currently_paused) {
            currently_paused = want_pause;
            if (!want_pause && !manual_duration) {
                end_ms = monotonic_ms() + static_cast<int64_t>(progress.seconds_left_to_profile.load()) * 1000LL;
            }
        }

        if (currently_paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            continue;
        }

        const auto sweep_begin = std::chrono::steady_clock::now();

        // Sample every seized TID: PTRACE_INTERRUPT -> copy registers and stack -> PTRACE_CONT,
        // then unwind the copy offline while the thread runs.
        std::vector<pid_t> current_tids(seized_tids.begin(), seized_tids.end());
        for (pid_t tid : current_tids) {
            if (progress.finished_sampling.load()) break;

            int st = 0;
            bool already_stopped = false;
            pid_t wr = waitpid(tid, &st, __WALL | WNOHANG);
            if (wr == tid) {
                if (WIFEXITED(st) || WIFSIGNALED(st)) {
                    seized_tids.erase(tid);
                    continue;
                }
                if (WIFSTOPPED(st)) {
                    already_stopped = true;
                }
            } else if (wr < 0 && errno == ECHILD) {
                seized_tids.erase(tid);
                continue;
            }
            // Stopped by job control: not sampled, nor woken, until SIGCONT.
            if (listening.count(tid)) {
                if (already_stopped) {
                    switch (resume_thread(tid, st)) {
                    case Resumed::Listening: break;
                    case Resumed::Gone: seized_tids.erase(tid); listening.erase(tid); break;
                    case Resumed::Running: listening.erase(tid); break;
                    }
                }
                continue;
            }
            if (!already_stopped && zombie_leader(tid)) continue;

            const auto stop_begin = std::chrono::steady_clock::now();
            if (!already_stopped) {
                if (ptrace(PTRACE_INTERRUPT, tid, 0, 0) != 0) {
                    if (errno == ESRCH) seized_tids.erase(tid);
                    continue;
                }
                int res = wait_tid_stopped(tid, st, 15000);
                if (res < 0) {
                    seized_tids.erase(tid);
                    continue;
                }
                if (res == 0) {
                    continue; // timed out waiting for interrupt
                }
            }

            if (const pid_t born = cloned_thread(tid, st)) {
                if (is_thread(born)) seized_tids.insert(born);
                else let_go(born);
            }

            // Copy only what the unwinder reads, then resume the thread at once.
            user_regs_struct raw_regs{};
            const bool have_regs = ptrace(PTRACE_GETREGS, tid, 0, &raw_regs) == 0;
            UnwindRegs regs;
            size_t stack_bytes = 0;
            if (have_regs) {
                regs = unwind_regs_from_ptrace(raw_regs, resolver.target_is_32());
                // Through the thread itself: it shares the memory of the process, which a zombie leader no longer shows.
                read_remote_memory(tid, regs.sp, stack_copy.data(), stack_copy.size(), &stack_bytes);
            }

            switch (resume_thread(tid, st)) {
            case Resumed::Listening: listening.insert(tid); break;
            case Resumed::Gone: seized_tids.erase(tid); break;
            case Resumed::Running: break;
            }
            const double stopped_us = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - stop_begin).count();
            stops++;
            stopped_us_total += stopped_us;
            stopped_us_max = std::max(stopped_us_max, stopped_us);

            if (!have_regs) continue;
            const std::vector<uint64_t> pcs = resolver.unwind(
                target_pid, tid, regs, stack_copy.data(), stack_bytes, settings.sample_depth);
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
                    resolver.read_function_bytes(tid, top.sym_start, top.sym_size, code_bytes);
                    out_profile.add_memory_block(top.sym_start, top.function_name, top.module_name, std::move(code_bytes));
                }
                out_profile.record_callstack(static_cast<uint32_t>(tid), frames);
                progress.samples_taken++;
            }
        }

        int64_t now = monotonic_ms();
        if (now - last_refresh_ms >= 100) {
            for (pid_t tid : list_process_threads(target_pid)) {
                seize_tid(tid);
            }
            snapshot_thread_times(target_pid, time_tracks);
            last_refresh_ms = now;
        }
        if (now - last_maps_ms >= 1000) {
            if (const pid_t live = live_thread(target_pid)) resolver.refresh_modules(live);
            last_maps_ms = now;
        }

        if (!manual_duration) {
            int left = static_cast<int>((end_ms - now + 999) / 1000);
            progress.seconds_left_to_profile = std::max(0, left);
            if (now >= end_ms) break;
        }

        if (!is_process_alive(target_pid) || seized_tids.empty()) {
            emit(false, "Target process exited.");
            target_exited = true;
            break;
        }

        // Waits out the period; when it is long, a millisecond at a time,
        // resuming the threads that stopped at a clone meanwhile.
        for (;;) {
            const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - sweep_begin).count();
            const int64_t left_us = period_us - elapsed_us;
            if (left_us <= 0) break;
            if (left_us <= 1000) {
                std::this_thread::sleep_for(std::chrono::microseconds(left_us));
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            serve_stops();
            if (progress.finished_sampling.load()) break;
        }
    }

    if (!target_exited && target_pid > 0) {
        snapshot_thread_times(target_pid, time_tracks);
    }

    cleanup_all();

    // Populate per-thread CPU and running times
    for (auto& [tid, tsi] : out_profile.thread_samples) {
        auto it = time_tracks.find(static_cast<pid_t>(tid));
        if (it != time_tracks.end() && it->second.initialized) {
            tsi.user_time_ms = std::max<int64_t>(0, it->second.end.user_ms - it->second.start.user_ms);
            tsi.kernel_time_ms = std::max<int64_t>(0, it->second.end.kernel_ms - it->second.start.kernel_ms);
            tsi.running_time_ms = std::max<int64_t>(0, it->second.last_ms - it->second.first_ms);
        }
    }

    double secs = std::max(0.001, static_cast<double>(monotonic_ms() - sample_start_ms) / 1000.0);
    uint64_t total = progress.samples_taken.load();
    char summary[320];
    std::snprintf(summary, sizeof(summary),
                  "Done (ptrace + libdwfl): %llu samples collected in %.2fs (%.1f samples/s); "
                  "threads stopped %.1f us per sample on average, %.1f us at most.",
                  static_cast<unsigned long long>(total), secs,
                  static_cast<double>(total) / secs,
                  stops ? stopped_us_total / static_cast<double>(stops) : 0.0, stopped_us_max);
    emit(false, summary);

    progress.finished_sampling = true;
    return total > 0;
}

std::unique_ptr<ISamplerBackend> create_sampler_backend(SamplingBackend kind) {
    if (kind == SamplingBackend::Ptrace) return std::make_unique<PtraceSampler>();
    return std::make_unique<PerfEventSampler>();
}

} // namespace lukesw
