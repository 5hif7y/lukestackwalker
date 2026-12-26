#include "platform/sampler_backend.hpp"
#include <cstdio>

namespace lukesw {

double lost_samples_pct(const SamplingProgress& progress) {
    const double lost = static_cast<double>(progress.lost_samples.load());
    const double all = lost + static_cast<double>(progress.samples_taken.load());
    return all > 0 ? 100.0 * lost / all : 0.0;
}

std::string lost_samples_text(const SamplingProgress& progress) {
    const uint64_t lost = progress.lost_samples.load();
    if (lost == 0) return "";
    char text[64];
    std::snprintf(text, sizeof(text), "%llu lost (%.1f%% of all)", static_cast<unsigned long long>(lost), lost_samples_pct(progress));
    return text;
}

} // namespace lukesw
