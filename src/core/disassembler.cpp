#include "core/disassembler.hpp"
#include "Zydis.h"
#include <cinttypes>
#include <cstdio>

namespace lukesw {

bool disassemble_function(const ProfileData& profile,
                          const std::string& function,
                          const std::string& module,
                          DisasmResult& out) {
    out = DisasmResult{};
    out.line_info.line_samples.push_back(LineInfo{ 0 }); // 1-based sentinel at index 0

    for (const auto& [_, blk] : profile.target_process_memory) {
        if (blk.symbol != function) continue;
        if (!module.empty() && !blk.module.empty() && blk.module != module) continue;
        if (blk.mem.empty()) continue;

        ZyanU64 runtime_addr = blk.start;
        ZyanUSize offset = 0;
        ZydisDisassembledInstruction inst;
        const ZydisMachineMode mode = profile.samples_are_from_x86
            ? ZYDIS_MACHINE_MODE_LONG_COMPAT_32
            : ZYDIS_MACHINE_MODE_LONG_64;

        while (offset < blk.mem.size() &&
               ZYAN_SUCCESS(ZydisDisassembleIntel(mode, runtime_addr,
                                                  blk.mem.data() + offset,
                                                  blk.mem.size() - offset,
                                                  &inst))) {
            char buf[256];
            if (profile.samples_are_from_x86) {
                std::snprintf(buf, sizeof(buf), "%08X  %s",
                              static_cast<unsigned>(runtime_addr), inst.text);
            } else {
                std::snprintf(buf, sizeof(buf), "%016" PRIX64 "  %s",
                              static_cast<uint64_t>(runtime_addr), inst.text);
            }
            int samples = 0;
            if (profile.displayed) {
                auto it = profile.displayed->top_of_stack_ip_samples.find(runtime_addr);
                if (it != profile.displayed->top_of_stack_ip_samples.end()) samples = it->second;
            }
            if (samples > out.max_samples) {
                out.max_samples = samples;
                out.hottest_line = static_cast<int>(out.lines.size());
            }
            out.lines.push_back(DisasmLine{ runtime_addr, buf, samples });
            out.line_info.line_samples.push_back(LineInfo{ samples });
            offset += inst.info.length;
            runtime_addr += inst.info.length;
        }
        if (!out.lines.empty()) return true;
    }
    return false;
}

} // namespace lukesw
