#pragma once
#include <cmath>
#include <cstdint>

// Times refer to real NR frames, not Present or generated frames. A tier changes
// the model subrect and resets history. Choose once per explicit target.
namespace NrBudget
{
constexpr float ratios[] = { .50f,.55f,.60f,.625f,2.f/3.f,.70f,.75f,.80f,5.f/6.f,.875f,.90f,.95f,1.f };
constexpr unsigned full = sizeof(ratios) / sizeof(float) - 1;
constexpr float maxMs = 50.f;
enum class Block { None, TypedLoad, Timing, Size, Model, Rejected };

// Reset the timestamp window on every path change. A temporary change of
// presentation (including loss of UI tags) must not move an established grid.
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
    float nativeMs{}; // calibration, not the continuously reported live timing
    float fixed{}; // fraction of the full cost that does not scale with area

    float Area(unsigned i) const
    {
        return float(Side(width,i)) * Side(height,i) / (float(width) * height);
    }

    float Estimate(unsigned i) const
    {
        return nativeMs * (fixed + (1.f - fixed) * Area(i));
    }

    unsigned Choose(float target) const
    {
        if (!(target > 0) || !(nativeMs > 0)) return full;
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
    unsigned preset{}, route{}, good{};
    float applied{};
    bool reported{};

    bool Configure(unsigned w, unsigned h, unsigned model, unsigned path, Block reason)
    {
        const bool same = profile.width == w && profile.height == h && preset == model &&
                          profile.block == reason;
        if (same && route == path) return false;
        constexpr unsigned twoPassBit = Mode(false,true) << 2;
        const bool keep = same && !(twoPassBit & (route ^ path)) && applied > 0;
        if (!keep)
        {
            *this = {};
            profile.width = w;
            profile.height = h;
            profile.block = reason;
            profile.fixed = w * float(h) >= 6000000.f ? .30f : .46f;
            preset = model;
        }
        route = path;
        good = 0;
        reported = false;
        return true;
    }

    // Returns true once per size/route when a complete timing window lands.
    // The menu and the evaluator use the exact same immutable price curve.
    // Updating cached prices, even slowly, moves both the slider and the
    // sampling footprint under sustained scene load.
    bool Update(float request, bool fresh, float median)
    {
        auto& p = profile;
        if (p.block != Block::None) return false;
        if (request <= 0 && applied > 0)
        {
            p.tier = full;
            p.nativeMs = applied = 0;
            reported = false;
            good = 0;
            return false;
        }
        bool measured = false;
        if (fresh && std::isfinite(median) && median > 0 && median <= 500 && ++good == 16)
        {
            good = 0;
            if (p.tier == full && !applied && (!p.nativeMs || request <= 0)) p.nativeMs = median;
            measured = !reported;
            reported = true;
        }
        if (request > 0 && p.nativeMs > 0 && request != applied)
        {
            applied = request;
            const unsigned next = p.Choose(request);
            if (next != p.tier)
            {
                p.tier = next;
                reported = false;
                good = 0;
            }
        }
        return measured;
    }
};
} // namespace NrBudget
