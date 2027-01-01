#pragma once
#include <atomic>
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

enum class Phase { Idle, Waiting, Testing, Locked, NoScene, NoMemory, Failed, NoFit };
struct FocusStatus
{
    Phase phase{};
    unsigned done{}, count{};
    float projected{};
};
// A button press is a transient request, never an INI change.
inline std::atomic_uint focusRequest{};

// Reset the timestamp window on every path change. A temporary change of
// presentation (including loss of UI tags) must not move an established grid.
constexpr unsigned Mode(bool ui, bool two) { return unsigned(ui) | (unsigned(two) << 1); }
constexpr unsigned Route(unsigned flags, bool rr, bool linear, unsigned mode)
{
    return flags | (rr ? 2u : 0u) | unsigned(linear) | (mode << 2); // display flags occupy bits 27-28
}

constexpr unsigned Side(unsigned pixels, unsigned tier)
{
    if (tier >= full || pixels <= 64) return pixels;
    const unsigned n = unsigned(float(pixels) * ratios[tier] / 8.f + .5f) * 8;
    return n < 64 ? 64 : n > pixels ? pixels : n;
}

struct Size
{
    unsigned w{}, h{};
    bool operator==(const Size&) const = default;
};

// Measured 310.9.16 subrects. Columns are requested w/h, replacement
// w/h and preset bits (HT=1, FP8=2). No rule for untested dimensions.
// tools/river/budget_marks.py replays the selection from paired measurements.
struct Repair { uint16_t w, h, x, y, presets; };
constexpr Repair repairs[] = {
    {1680,920,1680,912,2},
    {1680,936,1680,928,2},
    {1680,952,1680,944,2},
    {1680,968,1680,960,2},
    {1680,976,1680,960,2},
    {1680,984,1664,976,2},
    {1680,992,1664,992,2},
    {1680,1000,1664,992,2},
    {1696,952,1696,944,2},
    {1696,968,1696,960,2},
    {1696,976,1696,960,2},
    {1704,952,1696,944,3},
    {1704,968,1696,960,3},
    {1704,976,1696,960,2},
    {1704,976,1696,976,1},
    {1704,984,1696,976,1},
    {1704,984,1696,984,2},
    {1704,992,1696,992,3},
    {1704,1000,1696,992,3},
    {1712,952,1712,944,2},
    {1712,968,1712,960,2},
    {1712,976,1712,960,2},
    {1720,712,1712,704,3},
    {1720,720,1712,720,3},
    {1720,728,1712,720,3},
    {1728,952,1728,944,2},
    {1728,968,1728,960,2},
    {1728,976,1712,960,2},
    {1736,976,1728,960,3},
    {2216,1248,2208,1248,3},
    {2216,1264,2208,1264,3},
    {2232,1264,2224,1264,3},
    {2248,1264,2240,1264,3},
    {2248,1272,2240,1264,3},
    {2248,1280,2240,1280,3},
    {2256,1256,2256,1248,3},
    {2256,1272,2256,1264,3},
    {2264,1264,2256,1264,3},
    {2264,1272,2256,1264,3},
    {2272,1256,2272,1248,3},
    {2272,1272,2272,1264,3},
    {3024,1704,3024,1696,3},
    {3024,1720,3024,1712,3},
    {3032,1704,3024,1696,3},
    {3032,1720,3024,1712,3},
    {3040,1704,3040,1696,3},
    {3040,1720,3040,1712,3},
    {3048,1704,3040,1696,3},
    {3048,1720,3040,1712,3},
    {3056,1704,3056,1696,3},
    {3056,1720,3056,1712,3},
    {3064,1704,3056,1696,3},
    {3064,1720,3056,1712,3},
    {3072,1704,3072,1696,3},
    {3072,1720,3072,1712,3},
    {3072,1736,3072,1728,3},
    {3072,1752,3072,1744,3},
    {3072,1768,3072,1760,3},
};

constexpr Size Screen(Size raw, unsigned testedPreset)
{
    if (testedPreset == 1 || testedPreset == 2)
        for (const auto& r : repairs)
            if (r.w == raw.w && r.h == raw.h && (r.presets & testedPreset))
                return {r.x,r.y};
    return raw;
}

struct Profile
{
    unsigned width{}, height{}, tier = full;
    unsigned testedPreset{}; // resolved HT / FP8 on the measured build, otherwise zero
    Block block = Block::Timing;
    float nativeMs{}; // calibration, not the continuously reported live timing
    float fixed{}; // fraction of the full cost that does not scale with area

    Size Raw(unsigned i) const { return {Side(width,i),Side(height,i)}; }
    Size Grid(unsigned i) const
    {
        const Size raw = Raw(i);
        return i >= full ? raw : Screen(raw,testedPreset);
    }

    float Area(unsigned i) const
    {
        const auto [x,y] = Grid(i);
        return float(x) * y / (float(width) * height);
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

// Offline selection (tools/river/budget_marks.py). Each of ten cases and
// two reversed-order repeats must beat BOTH probes, not their average.
// Match physical sizes so a changed grid cannot inherit an old badge.
enum class Mark { None, Fidelity, Speed };
struct Finding { Size output, input; Mark kind; };
constexpr Finding marks[] = {
    {{2560,1440},{2048,1152},Mark::Speed},
    {{2560,1440},{2240,1264},Mark::Fidelity},
    {{3840,2160},{2560,1440},Mark::Speed},
};

inline Mark Hint(const Profile& p, unsigned i)
{
    if ((p.testedPreset != 1 && p.testedPreset != 2) || i >= full) return Mark::None;
    const Size input = p.Raw(i);
    for (const auto& mark : marks)
        if (mark.output == Size{p.width,p.height} && mark.input == input && p.Grid(i) == input)
            return mark.kind;
    return Mark::None;
}

inline float MarkCost(const Profile& p, unsigned i)
{
    const float cost = std::ceil(p.Estimate(i) * 100.f) * .01f;
    return cost >= .1f && cost <= maxMs && p.Choose(cost) == i ? cost : 0.f;
}

inline float Snap(const Profile& p, float value, float radius)
{
    float result = value;
    for (unsigned i = 0; i < full; ++i)
    {
        if (Hint(p,i) == Mark::None) continue;
        const float cost = MarkCost(p,i);
        const float distance = std::fabs(value - cost);
        if (distance <= radius && cost > 0)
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
    Size locked{}; // cached once per commitment, including any size substitution
    Size second{}; // empty follows the first grid
    unsigned secondPreset{}; // zero follows P1
    unsigned preset{}, route{}, good{};
    float applied{},nativeExtras{}; // live pre/post processing outside the model(s)
    bool reported{};

    bool NativeReference() const
    {
        return locked==Size{profile.width,profile.height} && (!second.w || second==locked) &&
               (!secondPreset || secondPreset==preset);
    }

    bool Configure(unsigned w, unsigned h, unsigned model, unsigned path, Block reason, bool measuredBuild = false)
    {
        const unsigned tested = measuredBuild ? model : 0;
        const bool same = profile.width == w && profile.height == h && preset == model &&
                          profile.testedPreset == tested && profile.block == reason;
        if (same && route == path) return false;
        constexpr unsigned twoPassBit = Mode(false,true) << 2;
        const bool keep = same && !(twoPassBit & (route ^ path)) && applied > 0;
        if (!keep)
        {
            *this = {};
            profile.width = w;
            profile.height = h;
            profile.testedPreset = tested;
            locked = {w,h};
            profile.block = reason;
            profile.fixed = w * float(h) >= 6000000.f ? .30f : .46f;
            preset = model;
        }
        route = path;
        good = 0;
        reported = false;
        return true;
    }

    void Commit(Size result, Size next={}, unsigned model=0)
    {
        if (locked == result && second == next && secondPreset == model) return;
        locked = result;
        second = next;
        secondPreset = model;
        // A measured winner may fall between two coarse tiers. The actual
        // dimensions live in locked, tier only describes the starting price.
        profile.tier = NativeReference() ? full : profile.Choose(applied);
        reported = false;
        good = 0;
    }

    // The price curve is immutable while enabled. With a deferred request,
    // keep the old footprint until a single final Commit.
    bool Update(float request, bool fresh, float median, bool defer = false)
    {
        auto& p = profile;
        if (p.block != Block::None) return false;
        if (request <= 0 && applied > 0)
        {
            p.tier = full;
            locked = {p.width,p.height};
            second = {};
            secondPreset = 0;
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
            if (!defer) Commit(p.Grid(p.Choose(request)));
        }
        return measured;
    }
};
} // namespace NrBudget
