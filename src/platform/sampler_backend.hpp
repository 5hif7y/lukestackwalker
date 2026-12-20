#pragma once
#include "core/profiler_settings.hpp"
#include "core/sample_data.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lukesw {

struct ProcessEntry {
    uint32_t pid = 0;
    uint32_t uid = 0;
    std::string name;
    std::string cmdline;
    bool owned_by_current_user = false;
};

struct SamplingProgress {
    std::atomic<int> total_modules{ 0 };
    std::atomic<int> loaded_modules{ 0 };
    std::atomic<int> seconds_left_to_start{ 0 };
    std::atomic<int> seconds_left_to_profile{ 0 };
    std::atomic<bool> started_sampling{ false };
    std::atomic<bool> sampling_paused{ false };
    std::atomic<bool> finished_sampling{ false };
    std::atomic<int> samples_taken{ 0 };
    std::atomic<uint64_t> lost_samples{ 0 };
    // A stop asked for before the run began (Ctrl+C right away): reset keeps it.
    std::atomic<bool> stop_requested{ false };

    void reset() {
        total_modules = 0;
        loaded_modules = 0;
        seconds_left_to_start = 0;
        seconds_left_to_profile = 0;
        started_sampling = false;
        sampling_paused = false;
        finished_sampling = stop_requested.load();
        samples_taken = 0;
        lost_samples = 0;
    }
};

// The samples the kernel dropped, as a person reads them: "" when none,
// else "N lost (x.x% of all)". Above 2% the profile under-counts what ran.
std::string lost_samples_text(const SamplingProgress& progress);
constexpr double kLostSamplesWarnPct = 2.0;
double lost_samples_pct(const SamplingProgress& progress);

using LogCallback = std::function<void(bool is_error, const std::string& msg)>;

class ISamplerBackend {
public:
    virtual ~ISamplerBackend() = default;
    virtual const char* name() const = 0;

    // Runs a profiling session (either launching settings.executable or attaching to pid).
    // Populates `out_profile` and updates `progress` atomically.
    virtual bool run(const ProfilerSettings& settings,
                     uint32_t attach_pid,
                     SamplingProgress& progress,
                     ProfileData& out_profile,
                     const LogCallback& log) = 0;
};

// Enumerates currently running Linux processes via /proc.
std::vector<ProcessEntry> enumerate_processes();

// Sets the environment the libraries of the backends read (debuginfod) from
// settings. setenv is not thread-safe: call it on the thread that starts
// sampling, before it starts the sampling thread.
void apply_sampler_environment(const ProfilerSettings& settings);

// Factory creating the backend selected by settings.backend.
std::unique_ptr<ISamplerBackend> create_sampler_backend(SamplingBackend kind);

} // namespace lukesw
