#pragma once
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include "platform/sampler_backend.hpp"
#include <cstdint>
#include <elfutils/libdwfl.h>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace lukesw {

class SymbolResolver {
public:
    SymbolResolver();
    ~SymbolResolver();

    SymbolResolver(const SymbolResolver&) = delete;
    SymbolResolver& operator=(const SymbolResolver&) = delete;

    bool init_for_process(pid_t pid,
                          const ProfilerSettings& settings,
                          SamplingProgress& progress,
                          const LogCallback& log);

    bool refresh_modules(pid_t pid);
    void report_mmap(const std::string& path, uint64_t start, uint64_t len, uint64_t pgoff);

    StackFrame resolve_address(uint64_t pc);

    bool read_function_bytes(pid_t pid, uint64_t func_start, uint64_t func_size, std::vector<uint8_t>& out);

    // Offline DWARF CFI unwinding from perf_event_open user regs + stack snapshot (x86_64).
    std::vector<uint64_t> unwind_x86_64_snapshot(pid_t pid,
                                                 pid_t tid,
                                                 const uint64_t* perf_regs,
                                                 uint64_t regs_mask,
                                                 const uint8_t* stack_data,
                                                 size_t stack_size,
                                                 int max_depth);

    // Same offline unwind from registers already in System V AMD64 DWARF order
    // (0..15 general purpose, 16 = RIP) and a copy of the stack from RSP up.
    // Used by the ptrace backend, which resumes the thread before unwinding.
    std::vector<uint64_t> unwind_x86_64_dwarf(pid_t pid,
                                              pid_t tid,
                                              const uint64_t dwarf_regs[17],
                                              const uint8_t* stack_data,
                                              size_t stack_size,
                                              int max_depth);

    Dwfl* raw_dwfl() const noexcept { return dwfl_; }
    static std::string demangle(const char* name);

    struct SnapshotCtx {
        pid_t tid = 0;
        uint64_t dwarf_regs[17]{};
        uint64_t rip = 0;
        uint64_t rsp = 0;
        const uint8_t* stack_data = nullptr;
        size_t stack_size = 0;
    };

private:
    Dwfl* dwfl_ = nullptr;
    std::string debuginfo_path_storage_;
    char* debuginfo_path_ptr_ = nullptr;
    Dwfl_Callbacks callbacks_{};
    SnapshotCtx snapshot_ctx_{};
    bool snapshot_attached_ = false;
    std::unordered_map<uint64_t, StackFrame> addr_cache_;
    std::unordered_map<std::string, std::string> demangle_cache_;
    bool stop_outside_modules_ = true;
};

} // namespace lukesw
