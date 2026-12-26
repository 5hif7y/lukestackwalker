#pragma once
#include "platform/sampler_backend.hpp"

namespace lukesw {

// Samples a Windows program, x64 or x86 (WOW64), without its cooperation: each
// thread is suspended, its registers and the top of its stack are copied, and it
// runs again; the copy is unwound afterwards with dbghelp.
//
// Two ways to choose what a sweep samples, as on Linux:
// - CPU time (SamplingBackend::PerfEvent): the threads that ran since the last sweep.
// - wall-clock (SamplingBackend::Ptrace): every thread, waiting ones included.
class SuspendSampler final : public ISamplerBackend {
public:
    explicit SuspendSampler(bool wall_clock) : wall_clock_(wall_clock) {}
    const char* name() const override { return wall_clock_ ? "SuspendThread + dbghelp (wall-clock)" : "SuspendThread + dbghelp (CPU time)"; }
    bool run(const ProfilerSettings& settings,
             uint32_t attach_pid,
             SamplingProgress& progress,
             ProfileData& out_profile,
             const LogCallback& log) override;

private:
    bool wall_clock_;
};

} // namespace lukesw
