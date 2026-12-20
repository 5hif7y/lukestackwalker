#pragma once
#include <filesystem>
#include <list>
#include <map>
#include <string>

namespace lukesw {

enum class SamplingBackend {
    PerfEvent = 0, // Primary: perf_event_open + libdwfl (CPU sampling, low overhead)
    Ptrace = 1     // Secondary: ptrace + libdwfl (wall-clock / sleeping threads)
};

struct ProfilerSettings {
    static constexpr int CURRENT_VERSION = 11;
    static constexpr int SAMPLINGTIME_MANUALCONTROL = -1;

    bool attach_to_process = true;
    bool changed = false;
    bool use_debuginfod = true; // Linux equivalent of m_bConnectToSymServer
    std::string executable;
    std::string command_line_args;
    std::string current_directory;
    std::list<std::string> debug_info_paths;
    std::string debuginfod_cache_path; // Linux equivalent of m_symbolServerCachePath
    std::string debuginfod_urls;       // Default: $DEBUGINFOD_URLS or https://debuginfod.archlinux.org
    int sample_depth = 0;              // 0 = unlimited
    int sampling_start_delay = SAMPLINGTIME_MANUALCONTROL;
    int sampling_time = SAMPLINGTIME_MANUALCONTROL;
    int sample_freq_hz = 999;
    // Bytes of stack copied from the stack pointer up with each sample, which
    // bounds how deep a stack unwinds. 0: what the backend takes by default.
    int stack_copy_bytes = 0;
    static constexpr int STACK_COPY_MAX = 65528; // what perf_event_open takes
    // stack_copy_bytes for a backend that takes fallback by default: a multiple
    // of 8 from 1024 to STACK_COPY_MAX.
    int stack_copy_or(int fallback) const;
    bool include_kernel = false;
    SamplingBackend backend = SamplingBackend::PerfEvent;

    std::map<std::string, std::string> source_file_substitutions;
    std::map<std::string, std::string> symbol_abbreviations;
    std::map<std::string, std::string> environment_variables;
    bool stop_at_pc_outside_modules = true;
    std::string settings_file_name;

    ProfilerSettings();

    bool save_as(const std::filesystem::path& path);
    // Loads path in place of these settings; a file that does not parse leaves them as they were.
    bool load(const std::filesystem::path& path);
    std::string do_abbreviations(std::string input) const;

    bool operator==(const ProfilerSettings& rhs) const;
    bool operator!=(const ProfilerSettings& rhs) const { return !(*this == rhs); }

private:
    bool read(const std::filesystem::path& path);
};

} // namespace lukesw
