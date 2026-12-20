#pragma once
#include <cstdint>
#include <filesystem>
#include <limits>
#include <list>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace lukesw {

struct FunctionSample;
struct Caller;

struct Call {
    Caller* target = nullptr;
    int count = 0;
};

struct Caller {
    FunctionSample* function_sample = nullptr;
    std::list<Call> calls_from_here;
    int sample_count = 0;
    int line_number = -1;
    int ordinal_for_saving = 0;
};

struct LineInfo {
    int sample_count = 0;
};

struct FileLineInfo {
    std::string file_name;
    std::vector<LineInfo> line_samples;
};

struct FunctionSample {
    std::string function_name;
    std::string file_name;
    std::string module_name;

    int min_line = std::numeric_limits<int>::max();
    int max_line = -1;
    int sample_count = 0;    // samples it was the top of the stack in: its own time
    int inclusive_count = 0; // samples it was anywhere in the stack, once each: with what it calls
    std::list<Caller> callgraph; // Front is top-of-stack self node
    bool ignored_from_display = false;
};

struct ProcessMemoryBlock {
    std::string symbol;
    std::string module;
    uint64_t start = 0;
    std::vector<uint8_t> mem;
};

// Where record_callstack finds a node of a callgraph and an edge between two
// nodes without walking lists that grow with every call site seen.
struct CallerKey {
    const FunctionSample* top;      // whose callgraph
    const FunctionSample* function; // the node's function
    int line;
    bool operator==(const CallerKey&) const = default;
};
struct CallKey {
    const Caller* from;
    const Caller* to;
    bool operator==(const CallKey&) const = default;
};
// The golden ratio of the hash combine in the width of size_t: 32 bits on i386.
inline constexpr size_t kHashGolden = sizeof(size_t) == 8 ? static_cast<size_t>(0x9e3779b97f4a7c15ull) : static_cast<size_t>(0x9e3779b9u);
struct CallerKeyHash {
    size_t operator()(const CallerKey& k) const noexcept {
        size_t h = std::hash<const void*>{}(k.top);
        h ^= std::hash<const void*>{}(k.function) + kHashGolden + (h << 6) + (h >> 2);
        h ^= std::hash<int>{}(k.line) + kHashGolden + (h << 6) + (h >> 2);
        return h;
    }
};
struct CallKeyHash {
    size_t operator()(const CallKey& k) const noexcept {
        size_t h = std::hash<const void*>{}(k.from);
        return h ^ (std::hash<const void*>{}(k.to) + kHashGolden + (h << 6) + (h >> 2));
    }
};

struct ThreadSampleInfo {
    std::map<std::string, FunctionSample> function_samples; // by function_key(module, name)
    std::map<std::string, FileLineInfo> line_samples;
    std::vector<FunctionSample*> sorted_function_samples; // Descending by sample_count
    std::map<uint64_t, int> top_of_stack_ip_samples;
    // Whole call paths, outermost first and ';'-separated, and their samples:
    // what --folded writes for flame graphs. Kept in memory only, not in .lsd.
    std::map<std::string, int> folded_stacks;
    // Built by record_callstack as it records; a profile loaded from .lsd is
    // displayed, never recorded into, and leaves them empty.
    std::unordered_map<CallerKey, Caller*, CallerKeyHash> caller_index;
    std::unordered_map<CallKey, Call*, CallKeyHash> call_index;

    int total_samples = 0;
    int64_t kernel_time_ms = 0;
    int64_t user_time_ms = 0;
    int64_t running_time_ms = 0;
    bool first_sample = true;
    bool selected_for_display = false;

    int64_t cpu_time_ms() const noexcept { return kernel_time_ms + user_time_ms; }
    int ignored_samples() const noexcept;
};

// What tells two functions apart: two static functions or lambdas of the same
// name in different modules are two functions.
std::string function_key(const std::string& module_name, const std::string& function_name);
inline std::string function_key(const FunctionSample& fs) { return function_key(fs.module_name, fs.function_name); }

struct StackFrame {
    uint64_t pc = 0;
    uint64_t sym_start = 0;
    uint64_t sym_size = 0;
    std::string function_name;
    std::string file_name;
    std::string module_name;
    int line_number = 0;
};

class ProfileData {
public:
    // 4: a caller names its function by its place among the functions of
    // its thread, since two functions may share a name. 5: a function keeps
    // its inclusive count. 1 to 4 still load.
    static constexpr int LSD_FILEVERSION = 5;

    bool dirty_unsaved = false;
    bool samples_are_from_x86 = false;
    std::map<uint32_t, ThreadSampleInfo> thread_samples;
    std::map<uint64_t, ProcessMemoryBlock> target_process_memory;

    // Aggregated display data across selected threads (or direct pointer when 1 selected)
    ThreadSampleInfo summed_display;
    ThreadSampleInfo* displayed = nullptr;

    void clear();

    // Record one captured callstack for tid (frames[0] = top-of-stack).
    void record_callstack(uint32_t tid, const std::vector<StackFrame>& frames);

    // Ensure code bytes are stored for a top-of-stack function (for Zydis disassembly).
    bool has_memory_block(uint64_t func_start) const;
    void add_memory_block(uint64_t func_start, std::string symbol, std::string module, std::vector<uint8_t> bytes);

    void select_thread(uint32_t tid, bool selected);
    void sort_all_threads();
    void produce_display_data();

    // Loads path in place of what this holds; on failure this is left as it was.
    bool load_lsd(const std::filesystem::path& path);
    // Writes folded_stacks of every thread, a line "tid <tid>;<path> <samples>" each,
    // for flamegraph.pl, inferno or speedscope. Returns the lines written, -1 on error.
    int save_folded(const std::filesystem::path& path) const;
    bool save_lsd(const std::filesystem::path& path);

private:
    bool read_lsd(const std::filesystem::path& path);
};

} // namespace lukesw
