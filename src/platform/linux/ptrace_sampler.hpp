#pragma once
#include "platform/sampler_backend.hpp"

namespace lukesw {

class PtraceSampler final : public ISamplerBackend {
public:
    const char* name() const override { return "ptrace + libdwfl"; }
    bool run(const ProfilerSettings& settings,
             uint32_t attach_pid,
             SamplingProgress& progress,
             ProfileData& out_profile,
             const LogCallback& log) override;
};

} // namespace lukesw
