#pragma once
#include "platform/sampler_backend.hpp"
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace lukesw {

struct ThreadTimes {
    int64_t user_ms = 0;
    int64_t kernel_ms = 0;
};

struct MemoryMapEntry {
    uint64_t start = 0;
    uint64_t end = 0;
    uint64_t offset = 0;
    bool executable = false;
    std::string path;
};

std::vector<pid_t> list_process_threads(pid_t pid);
bool read_thread_times(pid_t pid, pid_t tid, ThreadTimes& out);
bool is_process_alive(pid_t pid);
// The registers of the program pid runs, from the ELF header of /proc/<pid>/exe:
// 32 (i386) or 64 (x86-64, x32 included); 0 when it cannot be read or is neither.
int process_elf_class(pid_t pid);
// The state letter of a thread of pid from /proc/<pid>/task/<tid>/stat (R, S,
// D, T, t, Z, X...); 0 when it is gone.
char thread_state(pid_t pid, pid_t tid);
// A thread of pid that has not exited: pid itself, or another when the leader
// is a zombie whose memory and maps /proc no longer shows; 0 when none is.
pid_t live_thread(pid_t pid);
// The pid tracing tid (TracerPid of /proc/<tid>/status); 0 for none, -1 when gone.
pid_t thread_tracer(pid_t tid);
// Waits until pid has run execve, which /proc/<pid>/exe shows as soon as it
// differs from this process's own; false after timeout_ms or when pid is gone.
bool wait_for_exec(pid_t pid, int timeout_ms);
std::vector<MemoryMapEntry> read_process_maps(pid_t pid);
bool read_remote_memory(pid_t pid, uint64_t addr, void* buf, size_t len, size_t* bytes_read = nullptr);
int64_t monotonic_ms();

// Launches executable with args, cwd, and merged env vars.
// If stop_before_exec is true, child waits on a pipe until parent closes it (so perf_event_open can attach before exec).
struct LaunchedChild {
    pid_t pid = -1;
    int go_pipe_write = -1; // close to release child to exec()
};

bool launch_target_process(const ProfilerSettings& settings,
                           bool wait_for_parent_go,
                           bool ptrace_traceme,
                           LaunchedChild& out,
                           std::string& err);

} // namespace lukesw
