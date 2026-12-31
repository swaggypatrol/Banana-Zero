#pragma once

#include "nr_shared.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

// One menu publication requests one scene reading. Only the render thread writes
// an answer. The menu compares generations before accepting it, even after a reload.
namespace NrWhite
{
enum class State : unsigned { Idle, Applied, TooFew, NoLift, Unavailable, Timeout };
struct Result
{
    State state{};
    unsigned percent{};
};
inline std::atomic<uint64_t> answer{};
inline void Submit(unsigned generation, Result value)
{
    answer.store((uint64_t(generation) << 32) | (unsigned(value.state) << 8) | value.percent);
}
inline Result Poll(unsigned generation)
{
    const uint64_t word = answer.load();
    if (unsigned(word >> 32) != generation) return {};
    return { State(unsigned(word) >> 8), unsigned(word) & 255 };
}

// No changes to the rendering dispatch. Measure the scene immediately before
// protection and the manual grade, including the selected NR sky and Adaptive.
inline NrConstants Probe(NrConstants c)
{
    c.mode = NR_MODE_WHITE_SAMPLE;
    c.flags &= ~(NR_FLAG_GRADE | NR_FLAG_BANDS | NR_FLAG_SHOW_SKY);
    c.reserved &= ~NR_SHARE_SCENE;
    c.highlightCompression = 0;
    c.badgeSize = 0;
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

struct Reading
{
    Result result{State::TooFew, 0};
    unsigned valid{}, lifted{}, hot{}, flat{};
    float shoulder{};
};

struct Pixel
{
    float original, peak, before, after;
    float Protected(unsigned p, bool hdr) const
    {
        return NrProtectedPeak(peak, original, 1.0f, hdr, NrHighlightCompression(float(p)));
    }
    float Luma(unsigned p, bool hdr) const
    {
        return after * Protected(p, hdr) / std::max(peak, 1.0e-6f);
    }
};

// Q12 peak and luminance per pixel, relative to this frame's actual working
// white. 0xffffffff marks an unusable tap, including UI, the divider and bypasses.
inline Pixel Decode(const uint32_t* values)
{
    return { float(values[0] & 65535) / NR_WHITE_SCALE, float(values[1] & 65535) / NR_WHITE_SCALE,
             float(values[0] >> 16) / NR_WHITE_SCALE, float(values[1] >> 16) / NR_WHITE_SCALE };
}

template<class Test> inline unsigned FirstPassing(Test pass)
{
    unsigned lo = 1, hi = 100;
    while (lo < hi)
    {
        const unsigned mid = (lo + hi) / 2;
        if (pass(mid)) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

// The fraction of added light removed by NrProtectedPeak depends on the NR
// peak and slider, independent of the source. This lets us compare all 101
// settings against a small set of weighted bins rather than rereading the image.
inline float Fraction(float peak, unsigned percent, bool hdr)
{
    return (peak - NrProtectedPeak(peak, 0.40f, 1.0f, hdr, NrHighlightCompression(float(percent)))) /
           (peak - 0.40f);
}

struct Bin
{
    float weight{}, sumPeak{}, sumTarget{};
};

// A bright plateau may still be below the peak limit. Count an edge only if
// both sides are bright, NR washed it out and rolling off the added light can
// actually recover most of the contrast. Ignore edges reversed by new content.
inline unsigned DetailNeed(Pixel a, Pixel b, bool hdr)
{
    if (a.before > b.before) std::swap(a, b);
    if (a.original < 0.40f || b.original < 0.40f || a.peak < 0.50f ||
        a.peak <= a.original + 0.01f || b.peak < b.original - 0.005f) return 0;
    const float original = (b.before - a.before) / std::max(b.before + a.before, 0.001f);
    if (original < 0.015f || original > 0.22f) return 0;
    const float ratio = (b.after - a.after) / std::max(b.after + a.after, 0.001f);
    if (ratio >= original * 0.50f || ratio < -original * 0.25f) return 0;
    const auto recovered = [&](unsigned p) {
        const float x = a.Luma(p, hdr), y = b.Luma(p, hdr);
        return y - x >= 0.70f * original * (x + y);
    };
    return recovered(100) ? FirstPassing(recovered) : 0;
}

inline Reading Measure(const uint32_t* samples, unsigned pairs, unsigned flags)
{
    Reading r;
    const bool hdr = (flags & NR_FLAG_LINEAR_HDR) != 0;
    const bool late = (flags & NR_FLAG_LATE_HDR) != 0;
    unsigned bins[129]{};
    for (unsigned i = 0; i < 2 * pairs; ++i)
    {
        const uint32_t* v = samples + 2 * i;
        if (v[0] == UINT32_MAX || v[1] == UINT32_MAX) continue;
        ++bins[std::min(128u, (v[0] & 65535u) >> 6)];
        ++r.valid;
    }
    if (r.valid < 256) return r;
    // Approximate the original's 99th percentile. Small specular glints
    // cannot set the reference for an entire dark scene.
    unsigned sum = 0, bin = 0;
    while (bin < 128 && (sum += bins[bin]) * 100 < 99 * r.valid) ++bin;
    r.shoulder = std::clamp((float(bin) + 0.5f) / 64.0f, 0.65f, hdr ? 1.40f : 0.98f);
    // Estimate an allowable lift above each original pixel. Near the scene
    // shoulder leave a small relative margin; below it leave additional room
    // for NR's lighting. The reference is a soft knee, not a display nit value.
    Bin curve[256]{};
    unsigned measured = 0;
    for (unsigned i = 0; i < pairs; ++i)
    {
        const uint32_t* v = samples + i * 4;
        Pixel a[2]{};
        unsigned count = 0;
        for (unsigned j = 0; j < 2; ++j, v += 2)
        {
            if (v[0] == UINT32_MAX || v[1] == UINT32_MAX) continue;
            a[j] = Decode(v);
            ++count;
        }
        const unsigned detail = count == 2 ? DetailNeed(a[0], a[1], hdr) : 0;
        if (detail) ++r.flat;
        bool included = false, hot = false;
        for (const Pixel& sample : a)
        {
            const float peak = sample.peak;
            const float base = std::max(0.40f, sample.original);
            const float lift = peak - base;
            if (lift <= 0.005f || peak < 0.50f) continue;
            ++r.lifted;
            included = true;
            float room = std::max(0.015f, 0.07f * base) + 0.35f * std::max(0.0f, r.shoulder - base);
            if (!hdr || late)
                room = std::min(room, std::max(0.005f, (hdr ? 1.96f : 0.98f) - base));
            // A smooth shoulder leaves lift * room / (room + lift). Ordinary
            // additions thus vote for retaining most of the model's light.
            float target = lift / (room + lift);
            hot |= lift > room;
            if (detail) target = std::max(target, Fraction(peak, detail, hdr));
            // Bound each pixel's influence. Give extra weight to actual
            // washout or exceeded headroom, without ignoring normal highlights.
            const float weight = std::min(lift / peak, 0.10f) * (detail || lift > room ? 2.0f : 1.0f);
            Bin& group = curve[std::min(255u, unsigned((peak - 0.40f) * 64.0f))];
            group.weight += weight;
            group.sumPeak += weight * peak;
            group.sumTarget += weight * target;
        }
        if (included) ++measured;
        if (hot) ++r.hot;
    }
    if (measured < 6)
    {
        r.result.state = State::NoLift;
        return r;
    }
    // Least squared error in the fraction of *added* light removed. Collapse
    // each bin around its measured mean peak. Prefer the lighter touch on ties.
    double costs[101]{};
    for (const Bin& group : curve)
    {
        if (group.weight <= 0) continue;
        const float peak = group.sumPeak / group.weight;
        const float target = group.sumTarget / group.weight;
        for (unsigned p = 0; p <= 100; ++p)
        {
            const double error = Fraction(peak, p, hdr) - target;
            costs[p] += group.weight * error * error;
        }
    }
    unsigned best = 0;
    for (unsigned p = 1; p <= 100; ++p)
        if (costs[p] < costs[best]) best = p;
    r.result = { State::Applied, best };
    return r;
}
} // namespace NrWhite
