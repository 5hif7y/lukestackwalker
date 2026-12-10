#pragma once
#include "core/sample_data.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace lukesw {

struct DisasmLine {
    uint64_t address = 0;
    std::string text;
    int samples = 0;
};

struct DisasmResult {
    std::vector<DisasmLine> lines;
    FileLineInfo line_info; // 1-based indexing matching LineSampleView convention
    int hottest_line = 0;   // 0-based index into lines
    int max_samples = 0;
};

// Disassemble the matching function from profile.target_process_memory using Zydis.
bool disassemble_function(const ProfileData& profile,
                          const std::string& function,
                          const std::string& module,
                          DisasmResult& out);

} // namespace lukesw
