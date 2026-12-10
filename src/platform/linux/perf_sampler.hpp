#pragma once
#include "platform/sampler_backend.hpp"

namespace lukesw {

class PerfEventSampler final : public ISamplerBackend {
public:
    const char* name() const override { return "perf_event_open + libdwfl"; }
    bool run(const ProfilerSettings& settings,
             uint32_t attach_pid,
             SamplingProgress& progress,
             ProfileData& out_profile,
             const LogCallback& log) override;
};

} // namespace lukesw
