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

// The registers an unwind starts from, in the DWARF numbering of the ABI of the
// target: x86-64 (rax rdx rcx rbx rsi rdi rbp rsp r8-r15, 16 = rip: 17 of them)
// or i386 (eax ecx edx ebx esp ebp esi edi, 8 = eip: 9 of them).
struct UnwindRegs {
    uint64_t dwarf[17]{};
    int count = 0;   // 17 or 9; 0: none
    uint64_t pc = 0;
    uint64_t sp = 0; // where the copy of the stack begins
};

// From the registers perf_event_open copied: in the order of the bits of mask,
// for a thread of the ABI regs_abi says (PERF_SAMPLE_REGS_ABI_64 or _32).
UnwindRegs unwind_regs_from_perf(const uint64_t* perf_regs, uint64_t mask, uint64_t regs_abi);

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

    // Whether the target is a 32-bit (i386) program, read by init_for_process.
    bool target_is_32() const noexcept { return target_is_32_; }

    // Offline DWARF CFI unwinding from registers and a copy of the stack from
    // regs.sp up, taken while the thread was stopped: perf_event_open takes
    // them in the kernel, the ptrace backend before it resumes the thread.
    std::vector<uint64_t> unwind(pid_t pid,
                                 pid_t tid,
                                 const UnwindRegs& regs,
                                 const uint8_t* stack_data,
                                 size_t stack_size,
                                 int max_depth);

    Dwfl* raw_dwfl() const noexcept { return dwfl_; }
    static std::string demangle(const char* name);

    struct SnapshotCtx {
        pid_t tid = 0;
        UnwindRegs regs;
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
    bool target_is_32_ = false;
};

} // namespace lukesw
