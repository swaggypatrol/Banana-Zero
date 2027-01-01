#pragma once
#include "nr_shared.h"

// Measure the response after the network, before user weights. Moving any
// of the model inputs during play would invalidate its temporal history.
namespace NrLayers
{
constexpr unsigned points=NR_LAYER_COLS*NR_LAYER_ROWS, frames=9, maxAttempts=48;
constexpr unsigned bytes=(points+1)*4;
struct Factors { float intensity=1, structure=1, tone=1; };
struct Limits { unsigned texture{}, light{}, joint{}; };

inline unsigned Quantile(const unsigned* hist,unsigned n,unsigned percent)
{
    unsigned left=(n*percent+99)/100;
    for(unsigned i=0;i<256;++i) {
        if (hist[i]>=left) return i;
        left-=hist[i];
    }
    return 255;
}

inline bool Measure(const uint32_t* data,Limits& out)
{
    unsigned fine[256]{}, broad[256]{}, levels[256]{}, clipped=0;
    unsigned n=0, active=0;
    int bias=0;
    for(unsigned i=0;i<points;++i) {
        const unsigned v=data[i];
        if(!v) continue;
        const int a=int(v&511)-256, b=int((v>>9)&511)-256;
        if (a<-246 || a>246 || b<-246 || b>246 || v>>24) return false;
        const unsigned x=unsigned(a<0?-a:a), y=unsigned(b<0?-b:b);
        // Unit-mix clipping rate at the composite's asymmetric EV limits.
        if (a+b>205 || a+b< -236) ++clipped;
        ++fine[x]; ++broad[y]; ++levels[v>>18];
        bias+=b; ++n;
        if(x>=2) ++active;
    }
    // At least 1/6 coverage, texture support and 4/63 luminance spread.
    if(n<points/6 || active<n/12 || Quantile(levels,n,90)<Quantile(levels,n,10)+4) return false;
    const unsigned drift=unsigned(bias<0?-bias:bias)/n;
    const unsigned p=Quantile(broad,n,95);
    // Treat a coherent DC offset more strictly than local shading.
    out={Quantile(fine,n,95),p>3*drift?p:3*drift,clipped*1000/n};
    return true;
}

struct Calibration {
    Limits history[frames]{};
    unsigned count{}, attempts{}, warm{}, fade{};
    bool locked{}, fallback{};
    Factors model{};
    unsigned age{};
    float visibility{};

    void Baseline() { locked=fallback=true; }
    bool StartFrame(bool reset)
    {
        if(locked) { Advance(); return false; }
        // A game with constant resets must not leave P2 invisible forever.
        if(++age>=180) { Baseline(); return false; }
        if(reset) count=warm=0;
        return true;
    }
    static float Cap(unsigned x,unsigned limit,float minimum)
    {
        if(x<=limit) return 1.f;
        const float k=float(limit)/float(x);
        return k<minimum ? minimum : k;
    }
    unsigned Median(unsigned Limits::*field) const
    {
        unsigned v[frames]{};
        for(unsigned i=0;i<frames;++i) {
            unsigned j=i,x=history[i].*field;
            while(j && v[j-1]>x) { v[j]=v[j-1]; --j; }
            v[j]=x;
        }
        return v[frames/2];
    }
    void Accept(const uint32_t* data)
    {
        if(locked) return;
        ++attempts;
        if(Measure(data,history[count])) ++count;
        if(count==frames) {
            // Conservative one-shot corrections, not an inverse neural model.
            // Leave ordinary texture alone. P95 ~.115 EV, broad ~.17 EV
            // or mean drift ~.057 EV. Only reduce intensity when >8% of
            // representative pixels would hit the output guard at unit mix.
            model.intensity=Cap(Median(&Limits::joint),80,.94f);
            model.structure=Cap(Median(&Limits::texture),118,.90f);
            model.tone=Cap(Median(&Limits::light),174,.75f);
            locked=true;
        }
        else if(attempts>=maxAttempts) Baseline();
    }
    void Advance()
    {
        // The pilot and the first eight frames after applying the final
        // settings never contribute. Fade once, with no feedback or re-fit.
        if (!locked || fade>=56) return;
        if (++fade<=8) return;
        const float u=float(fade-8)/48.f;
        visibility=u*u*(3-2*u);
    }
};
}
