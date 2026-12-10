#include "platform/linux/ptrace_sampler.hpp"
#include "platform/linux/perf_sampler.hpp"

namespace lukesw {

bool PtraceSampler::run(const ProfilerSettings&,
                        uint32_t,
                        SamplingProgress& progress,
                        ProfileData&,
                        const LogCallback& log) {
    if (log) log(true, "PtraceSampler not implemented yet (scheduled for Phase 5).");
    progress.finished_sampling = true;
    return false;
}

std::unique_ptr<ISamplerBackend> create_sampler_backend(SamplingBackend kind) {
    if (kind == SamplingBackend::Ptrace) return std::make_unique<PtraceSampler>();
    return std::make_unique<PerfEventSampler>();
}

} // namespace lukesw
