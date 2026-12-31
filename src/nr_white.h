#pragma once

#include "nr_shared.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace NrWhite
{
// Sample the full scene before manual grading and range correction. In
// particular outWidth/outHeight carry the second-pass mix and must survive.
inline NrConstants RangeProbe(NrConstants c)
{
    c.mode = NR_MODE_RANGE_SAMPLE;
    c.flags &= ~(NR_FLAG_GRADE | NR_FLAG_BANDS | NR_FLAG_SHOW_SKY);
    c.reserved &= ~(NR_SHARE_SCENE | NR_MATCH_RANGE);
    c.splitX = c.badgeSize = 0;
    return c;
}

// Suggest an absolute WhiteEV for a single linear HDR frame. This only
// allocates model input headroom. Do not change paper white or output EV.
inline bool FitInput(const uint32_t* histogram, const uint32_t* counts,
                     float current, float shoulder, float& result)
{
    const uint32_t total = counts[NR_C_PIXELS];
    const uint32_t invalid = counts[NR_C_NONFINITE] + counts[NR_C_BLACK];
    if (total < 256 || invalid > total / 2 || counts[NR_C_NONFINITE] > total / 100 ||
        !std::isfinite(current) || std::abs(current) > 4.0f ||
        !(shoulder >= 0.50f && shoulder <= 0.95f)) return false;
    const uint32_t n = total - invalid;
    uint64_t valid = uint64_t(counts[NR_C_BELOW]) + counts[NR_C_ABOVE];
    for (unsigned i = 0; i < NR_HIST_BINS; ++i) valid += histogram[i];
    if (valid != n || counts[NR_C_ABOVE] > n / 100 || counts[NR_C_BELOW] > n / 4) return false;
    const auto percentile = [&](float fraction) {
        const float at = fraction * n;
        uint32_t below = counts[NR_C_BELOW];
        for (unsigned i = 0; i < NR_HIST_BINS; ++i)
        {
            const uint32_t count = histogram[i];
            if (count && below + count >= at)
                return current + NR_HIST_EV_MIN + (float(i) + (at - below) / count) / NR_HIST_PER_EV;
            below += count;
        }
        return current + NR_HIST_EV_MIN + float(NR_HIST_BINS) / NR_HIST_PER_EV;
    };
    // Leave room before the knee for ordinary bright surfaces. A tiny sun
    // cannot move the estimate more than two stops beyond the 90th percentile.
    // Limit the cost in shadow precision on high-contrast frames.
    const float mid = percentile(0.50f), bright = percentile(0.90f);
    if (mid < -8.0f || bright < -5.0f) return false;
    const float highlight = std::min(percentile(0.99f), bright + 2.0f);
    const float requested = std::max(bright - std::log2(0.75f * shoulder), highlight);
    const float bounded = std::clamp(std::min(requested, mid + 5.25f), 0.0f, 3.0f);
    result = std::round(6.0f * bounded) / 6.0f;
    return true;
}
} // namespace NrWhite
