#pragma once
#include <cmath>
#include <cstdint>

// Times refer to real NR frames, not Present or generated frames. A tier changes
// the model subrect and resets history. Never resize just because one frame spiked.
namespace NrBudget
{
constexpr float ratios[] = { .50f,.55f,.60f,.625f,2.f/3.f,.70f,.75f,.80f,5.f/6.f,.875f,.90f,.95f,1.f };
constexpr unsigned full = sizeof(ratios) / sizeof(float) - 1;
constexpr float maxMs = 50.f;
enum class Block { None, TypedLoad, Timing, Size, Model, Rejected };

// The fixed work (including coverage and layer extraction) changes between paths.
// Force a native calibration before changing tiers on the new path.
constexpr unsigned Mode(bool ui, bool two) { return unsigned(ui) | (unsigned(two) << 1); }
constexpr unsigned Route(unsigned flags, bool rr, bool linear, unsigned mode)
{
    return flags | (rr ? 2u : 0u) | unsigned(linear) | (mode << 2); // display flags occupy bits 27-28
}

inline unsigned Side(unsigned pixels, unsigned tier)
{
    if (tier >= full || pixels <= 64) return pixels;
    const unsigned n = unsigned(float(pixels) * ratios[tier] / 8.f + .5f) * 8;
    return n < 64 ? 64 : n > pixels ? pixels : n;
}

struct Profile
{
    unsigned width{}, height{}, tier = full;
    Block block = Block::Timing;
    float costs[full+1]{};
    float fixed{}; // fraction of the full cost that does not scale with area

    float Area(unsigned i) const
    {
        return float(Side(width,i)) * Side(height,i) / (float(width) * height);
    }

    float Estimate(unsigned i) const
    {
        if (costs[i] > 0 || !costs[full]) return costs[i];
        return costs[full] * (fixed + (1.f - fixed) * Area(i));
    }

    unsigned Choose(float target) const
    {
        if (!(target > 0) || !(costs[full] > 0)) return full;
        for (unsigned i = full; i; --i)
            if (Estimate(i) <= target + .005f) return i;
        return 0;
    }
};

// Gold: lower RGB error vs the mean of the two neighboring settings in the
// sample captures. Blue: lower GPU time by the same test. Only measurements
// on this GPU set tick positions. See docs/NR_BUDGET.md for limitations.
enum class Mark { None, Fidelity, Speed };
inline Mark Hint(const Profile& p, unsigned i)
{
    if (p.width == 2560 && p.height == 1440 && i == 4) return Mark::Fidelity;
    if (p.width == 3840 && p.height == 2160 && i == 8) return Mark::Fidelity;
    if (i == 6 && ((p.width == 3840 && p.height == 2160) || (p.width == 2560 && p.height == 1440)))
        return Mark::Speed;
    return Mark::None;
}

inline float Snap(const Profile& p, float value, float radius)
{
    float result = value;
    for (unsigned i = 0; i < full; ++i)
    {
        if (Hint(p,i) == Mark::None) continue;
        const float cost = std::ceil(p.Estimate(i) * 100.f) * .01f;
        const float distance = std::fabs(value - cost);
        if (distance <= radius && cost > 0 && p.Choose(cost) == i)
        {
            radius = distance;
            result = cost;
        }
    }
    return result;
}

struct Controller
{
    Profile profile{};
    unsigned preset{}, route{}, good{}, missing{}, over{}, under{}, hold{};
    float applied{};

    bool Configure(unsigned w, unsigned h, unsigned model, unsigned path, Block reason)
    {
        if (profile.width == w && profile.height == h && preset == model && route == path && profile.block == reason)
            return false;
        *this = {};
        profile.width = w;
        profile.height = h;
        profile.block = reason;
        // Bootstrap only. Replace with an estimate from two measured sizes.
        profile.fixed = w * float(h) >= 6000000.f ? .30f : .46f;
        preset = model;
        route = path;
        return true;
    }

    void Switch(unsigned next)
    {
        if (next == profile.tier) return;
        profile.tier = next;
        over = under = good = missing = 0;
        hold = 6;
    }

    void Update(float request, bool fresh, float median)
    {
        auto& p = profile;
        if (p.block != Block::None) return;
        if (request <= 0)
        {
            if (p.tier != full)
            {
                Switch(full);
                applied = 0;
                return;
            }
            applied = 0;
        }
        if (!fresh || !std::isfinite(median) || median <= 0 || median > 500)
        {
            if (missing < 120 && ++missing == 120)
            {
                Switch(full);
                applied = 0;
                good = 0;
                for (float& v : p.costs) v = 0;
            }
            return;
        }
        missing = 0;
        if (++good < 16) return; // one non-overlapping timing window
        good = 0;
        const unsigned i = p.tier;
        float& measured = p.costs[i];
        const float prior = measured;
        measured = prior > 0 ? .75f * prior + .25f * median : median;
        // A sustained clock or load change also changes the price of other
        // tiers. Do not keep a stale, expensive full-size observation forever.
        if (prior > 0 && hold < 6)
        {
            const float shift = measured / prior;
            const float trend = shift < .95f ? .95f : shift > 1.05f ? 1.05f : shift;
            for (unsigned j = 0; j <= full; ++j)
                if (j != i) p.costs[j] *= trend;
        }
        if (i != full && p.costs[full] > 0 && p.Area(i) < .85f)
        {
            const float area = p.Area(i);
            float f = (measured / p.costs[full] - area) / (1.f - area);
            f = f < 0 ? 0 : f > .85f ? .85f : f;
            p.fixed = .5f * (p.fixed + f);
        }
        if (!(request > 0)) return;
        if (request != applied)
        {
            applied = request;
            over = under = 0;
            Switch(p.Choose(request));
            return;
        }
        if (hold) { --hold; return; }
        over = median > request * 1.07f && i ? over + 1 : 0;
        under = median < request * .89f && i < full ? under + 1 : 0;
        if (over >= 3)
        {
            const unsigned next = p.Choose(request * .98f);
            Switch(next < i ? next : i - 1);
        }
        else if (under >= 6)
        {
            under = 0;
            const unsigned next = p.Choose(request * .95f);
            if (next > i) Switch(next);
        }
    }
};
} // namespace NrBudget
