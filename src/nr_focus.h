#pragma once
#include "nr_budget.h"
#include "nr_shared.h"

// One bounded experiment. No frame-to-frame feedback once the result lands.
namespace NrFocus
{
using NrBudget::Size;
using NrBudget::Profile;
constexpr unsigned capacity = 14; // reference, same-model pairs, then optional mixed pairs
constexpr unsigned singleCapacity = 8;
constexpr unsigned repeats = 6;  // three warm-up frames, three timed
constexpr unsigned extra = 2;    // two more timing samples near the budget
struct Trial
{
    Size grid{};
    float ms{}, rgb{}, edge{}, drift{}, loss{};
    Size second{};     // zero for a single pass
    unsigned preset{}; // resolved P2 model, P1 always follows the user's choice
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
    unsigned controls{},mixedStart{};
    bool allowMixed{};
    float slope{},firstShare{};

    // Only native sizes may be unaligned. Each model has its own measured
    // exclusions. At the minimum, a replacement may fall below half width
    // (e.g. 3440 -> 1720 -> 1712). Move one tick up until both axes are legal.
    static Size Legal(const Profile& p, Size a, unsigned preset)
    {
        while(a.w<p.width && a.h<p.height)
        {
            const auto b=NrBudget::Screen(a,preset);
            if (2*b.w>=p.width && 2*b.h>=p.height) return b;
            if (2*b.w<p.width) a.w+=8;
            if (2*b.h<p.height) a.h+=8;
        }
        return {p.width,p.height};
    }
    void Pair(const Profile& p,Size first,Size second,unsigned preset)
    {
        first=Legal(p,first,p.testedPreset);
        second=Legal(p,second,preset);
        for(unsigned j=0;j<count;++j)
            if(trials[j].grid==first && trials[j].second==second && trials[j].preset==preset) return;
        if(count==capacity) return;
        auto& t=trials[count++];
        t={}; t.grid=first; t.second=second; t.preset=preset;
    }
    static Size Scaled(const Profile& p,float ratio)
    {
        if (ratio>=1.f) return {p.width,p.height};
        ratio=std::fmax(.5f,ratio);
        return {unsigned(ratio*p.width/8+.5f)*8,unsigned(ratio*p.height/8+.5f)*8};
    }
    static float Area(const Profile& p,Size a)
    {
        return float(a.w)*a.h/(float(p.width)*p.height);
    }

    // Price a constant-area swap between P1 and P2. The common-size control
    // includes reconstruction, which is absent in the native reference.
    // The optional other model is timed on that same footprint first.
    void Allocate(const Profile& p,bool alternate)
    {
        const auto& control=trials[alternate?mixedStart:1];
        const float a=Area(p,control.grid);
        const float first=firstShare*slope;
        float second=slope-first;
        if(alternate && control.ms>0 && trials[1].ms>0)
        {
            const float delta=(control.ms-trials[1].ms)/a;
            second=std::fmax(.25f*second,std::fmin(3.f*second,second+delta));
        }
        const float cost=control.ms>0 ? control.ms+extras : p.nativeMs-(1-a)*slope;
        auto area=[&](float ms) {
            return std::fmin(1.f,std::fmax(.25f,a+(ms-cost)/(first+second)));
        };
        auto add=[&](float x,float y) {
            Pair(p,Scaled(p,std::sqrt(x)),Scaled(p,std::sqrt(y)),control.preset);
        };
        const float equal=area(target);
        add(equal,equal);
        // Leave a little room for the extra resample. Spend every possible
        // pixel on P1, try the reverse as a control, then a milder P1 bias.
        const float base=area(.97f*target);
        const float toFirst=std::fmin(first*(1-base),second*(base-.25f));
        const float toSecond=std::fmin(second*(1-base),first*(base-.25f));
        add(base+toFirst/first,base-toFirst/second);
        // When the model swap pays for nearly full size, a noisy prediction
        // can collapse every proposal onto native. Keep a measured fallback
        // with P1 intact, even if the full mixed pair just misses the target.
        if(alternate && base>.62f) add(1.f,4.f/9.f);
        add(base-toSecond/first,base+toSecond/second);
        if(!alternate) add(base+.5f*toFirst/first,base-.5f*toFirst/second);
    }
    void DropMixed()
    {
        allowMixed=false;
        if(mixedStart) count=mixedStart;
        mixedStart=0;
    }
    void Propose(const Profile& p)
    {
        count=controls;
        Allocate(p,false);
        if(!allowMixed) return;
        mixedStart=count;
        Pair(p,trials[1].grid,trials[1].grid,3-p.testedPreset);
        Pair(p,p.Raw(0),p.Raw(0),3-p.testedPreset);
        Allocate(p,true);
    }
    void PairControls(const Profile& p,Size original)
    {
        count=1; // preserve the measured reference
        const unsigned tier=p.Choose(target);
        auto both=[&](Size a){ Pair(p,a,a,p.testedPreset); };
        both(p.Raw(tier));
        both(p.Raw(0));
        both(Scaled(p,NrBudget::ratios[tier]-.01f));
        both(Scaled(p,NrBudget::ratios[tier]+.01f));
        both(original);
        controls=count;
        slope=p.nativeMs*(1-p.fixed);
        Propose(p);
    }
    // Refine only unmeasured candidates. Never compare live frames or adjust
    // a locked pair. No timing ratio between HT and FP8 is assumed.
    void RefinePairs(const Profile& p,unsigned done)
    {
        if(!controls || done>=count) return;
        if(done+1==controls)
        {
            const auto& center=trials[1];
            const auto& floor=trials[2];
            const float span=Area(p,center.grid)-Area(p,floor.grid);
            if(span>.1f && center.ms>0 && floor.ms>0)
            {
                const float measured=(center.ms-floor.ms)/span;
                if(measured>.4f*slope && measured<1.8f*slope) slope=measured;
            }
            Propose(p);
        }
        else if(done && done==mixedStart)
        {
            if(!(trials[done].ms>0)) { count=done+1; return; }
            count=done+1;
            Pair(p,p.Raw(0),p.Raw(0),3-p.testedPreset);
            Allocate(p,true);
        }
    }

    // The price curve proposes scopes. The evidence ranks actual outputs.
    void Plan(const Profile& p,float request,bool dual=false,bool mixed=true)
    {
        *this={};
        firstShare=.5f;
        target=request;
        const float nativeMs=p.nativeMs;
        const unsigned tier=p.Choose(request);
        // An alternate P2 can beat the minimum cost inferred from two P1
        // evaluations. Measure its floor before declaring a budget miss.
        if ((p.testedPreset!=1 && p.testedPreset!=2) || tier==NrBudget::full ||
            request<=0 || (!dual && request<=p.Estimate(0)+.005f) ||
            !std::isfinite(request) || !std::isfinite(nativeMs) ||
            p.width<320 || p.height<180) return;
        const Size original{p.width,p.height};
        if(dual)
        {
            allowMixed=mixed;
            Pair(p,original,original,p.testedPreset);
            PairControls(p,p.Raw(tier));
            return;
        }
        const Size floor=p.Grid(0);
        trials[count++].grid=original;
        auto add=[&](Size a)
        {
            a=NrBudget::Screen(a,p.testedPreset);
            if (a.w<floor.w || a.h<floor.h || a.w>=p.width || a.h>=p.height) return;
            for(unsigned i=0;i<count;++i) if (trials[i].grid==a) return;
            if(count<singleCapacity) trials[count++].grid=a;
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
    void Reprice(Profile p,float live,float firstMs=0)
    {
        const float measured=Cost(0);
        if (!(measured>0)) return;
        p.nativeMs=live>0 ? Median3(measured,p.nativeMs,live) : measured;
        if(measured<=target+.005f && p.nativeMs<=target+.005f) { count=1; return; }
        if(controls)
        {
            if(firstMs>0 && firstMs<trials[0].ms)
                firstShare=std::fmax(.25f,std::fmin(.75f,firstMs/trials[0].ms));
            // If the private replay is more expensive than the live median,
            // the native tier may look affordable but cannot be trial 1.
            if(p.Choose(target)==NrBudget::full) p.nativeMs=measured;
            PairControls(p,trials[1].grid);
            return;
        }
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
    bool Usable(unsigned i) const
    {
        const auto& t=trials[i];
        return t.ms>0 && std::isfinite(Cost(i)) && t.rgb>=0 && t.rgb<=1 &&
               t.edge>=0 && t.edge<=2 && t.drift>=0 && t.drift<=1;
    }
    unsigned Cheapest() const
    {
        unsigned best=0;
        for(unsigned i=1;i<count;++i)
            if(Usable(i) && (!best || Cost(i)<Cost(best))) best=i;
        return best;
    }
    unsigned Select()
    {
        if(count<2 || !Usable(0)) return 0;
        unsigned best=0;
        for(unsigned i=1;i<count;++i)
        {
            auto& t=trials[i];
            t.loss=t.rgb+.35f*t.edge+.5f*std::fmax(0.f,t.drift-trials[0].drift);
            if (!Usable(i) || Cost(i)>target+.005f) continue;
            if (!best || t.loss<trials[best].loss) best=i;
        }
        if (!best) return 0;
        // Retimed pairs can trade up to 3% for a substantial reduction in
        // error. Keep the strict winner when the gain is within noise.
        if(controls) {
            const float ceiling=trials[best].loss-std::fmax(.5f/255.f,.15f*trials[best].loss);
            for(unsigned i=1;i<count;++i)
                if(Usable(i) && Cost(i)<=target*1.03f && trials[i].loss<ceiling &&
                   trials[i].loss<trials[best].loss) best=i;
        }
        // Within a tenth of a code value prefer the cheaper evaluation.
        const float limit=trials[best].loss+.10f/255.f;
        for(unsigned i=1;i<count;++i)
            if (Usable(i) && trials[i].loss<=limit && Cost(i)<Cost(best)) best=i;
        return best;
    }
};
} // namespace NrFocus
