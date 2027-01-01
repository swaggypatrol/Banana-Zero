#pragma once
#include "nr_budget.h"
#include "nr_shared.h"

// One bounded experiment. No frame-to-frame feedback once the result lands.
namespace NrFocus
{
using NrBudget::Size;
using NrBudget::Profile;
constexpr unsigned capacity = 8; // reference and up to seven legal candidates
constexpr unsigned repeats = 6;  // three warm-up frames, three timed
constexpr unsigned extra = 2;    // two more timing samples near the budget
struct Trial
{
    Size grid{};
    float ms{}, rgb{}, edge{}, drift{}, loss{};
};

inline float Median3(float a,float b,float c)
{
    if (a>b) { const float t=a;a=b;b=t; }
    return b>c ? (c>a ? c : a) : b;
}

// All inputs in proxy space, independent of candidate width, height or order.
// Coverage rejects a loading screen. Keep low-contrast tiles in the colour
// metric so a sharp yet globally wrong reconstruction is still penalized.
struct Patch { float rgb,edge,drift,contrast; };
static_assert(sizeof(Patch)==16);
inline bool Measure(const Patch* patches, Trial& t)
{
    double colour=0, edge=0, drift=0, mass=0;
    unsigned textured=0;
    for(unsigned i=0;i<NR_FOCUS_POINTS;++i)
    {
        const auto& v=patches[i];
        if (!(v.rgb>=0 && v.rgb<=1 && v.edge>=0 && v.edge<=2 &&
              v.drift>=0 && v.drift<=1 && v.contrast>=0 && v.contrast<=1)) return false;
        textured+=v.contrast>.006f;
        const float weight=.75f+.25f*std::fmin(1.f,24*v.contrast);
        colour+=v.rgb*weight;
        edge+=v.edge*weight;
        drift+=v.drift*weight;
        mass+=weight;
    }
    t.rgb=float(colour/mass);
    t.edge=float(edge/mass);
    t.drift=float(drift/mass);
    return textured>=NR_FOCUS_POINTS/32;
}

struct Search
{
    Trial trials[capacity]{};
    unsigned count{};
    float target{},extras{};

    // The price curve proposes scopes. The evidence ranks actual outputs.
    void Plan(const Profile& p,float request)
    {
        *this={};
        target=request;
        const float nativeMs=p.nativeMs;
        const unsigned tier=p.Choose(request);
        if ((p.testedPreset!=1 && p.testedPreset!=2) || tier==NrBudget::full || request<=p.Estimate(0)+.005f ||
            p.width<320 || p.height<180) return;
        const Size original{p.width,p.height};
        const Size floor=p.Grid(0);
        trials[count++].grid=original;
        auto add=[&](Size a)
        {
            a=NrBudget::Screen(a,p.testedPreset);
            if (a.w<floor.w || a.h<floor.h || a.w>=p.width || a.h>=p.height) return;
            for(unsigned i=0;i<count;++i) if (trials[i].grid==a) return;
            if(count<capacity) trials[count++].grid=a;
        };
        auto scale=[&](float r) {
            if (r>=.5f && r<1.f)
                add({unsigned(r*p.width/8+.5f)*8,unsigned(r*p.height/8+.5f)*8});
        };
        add(p.Grid(tier));
        scale(NrBudget::ratios[tier]-.01f);
        scale(NrBudget::ratios[tier]+.01f);
        scale(std::sqrt(std::fmax(0.f,(request/nativeMs-p.fixed)/(1.f-p.fixed))));
        if(tier) add(p.Grid(tier-1));
        if(tier>2) add(p.Grid(tier-2));
        add(floor);
        if (count<3) count=0;
    }

    // Timed steps include private encode, network(s), band extraction and
    // scaled reconstruction. Add only the remaining measured live overhead.
    float Cost(unsigned i) const
    {
        return trials[i].ms+extras;
    }
    bool NearLimit(float ms) const
    {
        return std::fabs(ms+extras-target)<=target*.03f;
    }
    // After the reference warms up, centre the search again. This is a
    // private estimate only. Leave the menu marks and visible grid alone.
    void Reprice(Profile p,float live)
    {
        const float measured=Cost(0);
        if (!(measured>0)) return;
        p.nativeMs=live>0 ? Median3(measured,p.nativeMs,live) : measured;
        if(measured<=target+.005f && p.nativeMs<=target+.005f) { count=1; return; }
        Search refined{};
        refined.Plan(p,target);
        if(!refined.count) return;
        const auto original=trials[1].grid;
        count=refined.count;
        bool included=false;
        for(unsigned i=1;i<count;++i) {
            trials[i]=refined.trials[i];
            included|=trials[i].grid==original;
        }
        // Keep the committed estimate as a control even across a large
        // reprice. Preserve both neighbours and the minimum-cost fallback.
        if(!included && count>=7) trials[count-2].grid=original;
    }
    unsigned Select()
    {
        if(count<2 || !(trials[0].ms>0)) return 0;
        unsigned best=0;
        for(unsigned i=1;i<count;++i)
        {
            auto& t=trials[i];
            t.loss=t.rgb+.35f*t.edge+.5f*std::fmax(0.f,t.drift-trials[0].drift);
            if (!(t.ms>0 && Cost(i)<=target+.005f && std::isfinite(t.loss))) continue;
            if (!best || t.loss<trials[best].loss) best=i;
        }
        if (!best) return 0;
        // Within a tenth of a code value prefer the cheaper evaluation.
        const float limit=trials[best].loss+.10f/255.f;
        for(unsigned i=1;i<count;++i)
            if (trials[i].ms>0 && trials[i].loss<=limit && Cost(i)<Cost(best)) best=i;
        return best;
    }
};
} // namespace NrFocus
