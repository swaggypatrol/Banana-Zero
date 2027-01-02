#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <dxgiformat.h>

namespace UiPixels {
constexpr unsigned cols=16, rows=10, edge=24, patches=cols*rows, pitch=256, block=edge*pitch;
constexpr unsigned bytes=patches*block;
inline float Half(uint16_t bits)
{
    const unsigned exponent=(bits>>10)&31u;
    const unsigned mantissa=bits&1023u;
    if(exponent==31u)return -65536.f;
    return std::ldexp(float(exponent?mantissa+1024:mantissa),exponent?int(exponent)-25:-24)*(bits&0x8000?-1.f:1.f);
}
inline unsigned Bpp(DXGI_FORMAT f)
{
    switch(f){
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_TYPELESS:return 1;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:return 2;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:return 8;
    default:return 0;
    }
}
struct RGB{float r,g,b,a;};
inline RGB Read(const uint8_t* p,DXGI_FORMAT fmt)
{
    switch(fmt){
    case DXGI_FORMAT_R8_UNORM:case DXGI_FORMAT_R8_TYPELESS:return {p[0]/255.f,0,0,1};
    case DXGI_FORMAT_R16_FLOAT:case DXGI_FORMAT_R16_UNORM:{
        uint16_t v;memcpy(&v,p,2);return {fmt==DXGI_FORMAT_R16_FLOAT?Half(v):v/65535.f,0,0,1};
    }
    case DXGI_FORMAT_R32_FLOAT:{float v;memcpy(&v,p,4);return {v,0,0,1};}
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:{
        uint16_t v[4];memcpy(v,p,8);return {Half(v[0]),Half(v[1]),Half(v[2]),Half(v[3])};}
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:case DXGI_FORMAT_R10G10B10A2_UNORM:{
        uint32_t v;memcpy(&v,p,4);return {(v&1023u)/1023.f,((v>>10)&1023u)/1023.f,((v>>20)&1023u)/1023.f,(v>>30)/3.f};}
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:case DXGI_FORMAT_B8G8R8A8_UNORM:
        return {p[2]/255.f,p[1]/255.f,p[0]/255.f,p[3]/255.f};
    default:return {p[0]/255.f,p[1]/255.f,p[2]/255.f,p[3]/255.f};
    }
}
inline float Err(RGB a,RGB b)
{
    return std::max({std::fabs(a.r-b.r),std::fabs(a.g-b.g),std::fabs(a.b-b.b)});
}
struct Metrics
{
    unsigned zero{},opaque{},semi{},bad{},clean{},inside{},middle{},busyTiles{},dark{~0u},bright{};
    unsigned changed{},alphaError{},protectedUI{},protectedMid{},peaks{},peakErrors{},solid{},solidErrors{};
    double diff{},uiDiff{};
};
// Keep acquisition strict. Once paired, a small local overlay can cover
// a few more clear samples. Only tolerate it with strong spatial agreement,
// low mean error and valid values. The shader still gates individual pixels.
inline bool Consistent(const Metrics& k, bool established)
{
    if (k.bad || k.clean>k.zero) return false;
    if (k.clean*100>=k.zero*99) return true;
    return established && k.zero>=patches*edge*edge/4 && k.busyTiles>=patches*9/10 &&
           k.clean*100>=k.zero*98 && k.diff<=.001*k.zero;
}
// Only the covered HUD is immutable. Uncovered emitters retain signed
// scene detail. Allow the 10% light envelope plus storage quantization
// (up to 12 PQ steps near 406 nits). Diagnostic overlays draw their own
// colours on the uncovered scene, never on protected UI.
inline bool PeakError(float coverage, float peak, float error, bool linear, bool diagnostic)
{
    if(coverage>.001f)return error>0;
    return !diagnostic && error>(linear ? .103f*peak : 14.f/1023.f);
}
inline Metrics Measure(const uint8_t* buf,DXGI_FORMAT scene,DXGI_FORMAT mask,bool red, bool after,bool flip=false,
                       bool diagnostic=false)
{
    Metrics k{};
    const auto b=Bpp(scene),m=Bpp(mask);
    if(!b||!m||!buf)return k;
    for(unsigned j=0;j<patches;++j)
    {
        unsigned matches{};
        for(unsigned y=0;y<edge;++y)for(unsigned x=0;x<edge;++x)
        {
            const auto* base=buf+j*block+y*pitch;
            const RGB c=Read(base+x*b,scene);
            const RGB d=Read(base+bytes+x*m,mask);
            const RGB t=Read(base+2*bytes+x*b,scene);
            const auto a=red?d.r:d.a;
            const auto e=Err(c,t);
            const auto z=flip?1.f-a:a;
            const auto peak=std::max({c.r,c.g,c.b});
            if(!std::isfinite(a)||a<0||a>1||!std::isfinite(peak)||!std::isfinite(e)||peak>150.f||peak< -1){
                ++k.bad;continue;
            }
            const auto level=unsigned(std::max(0.f,peak)*1023.f+.5f);
            if(z<=.001f)
            {
                ++k.zero;
                k.clean+=e<.0045f;
                matches+=e<.0045f;
                k.dark=std::min(k.dark,level);k.bright=std::max(k.bright,level);
                k.diff+=e;
            }
            else if(z>=.999f){++k.opaque;k.inside+=e>.012f;k.uiDiff+=e;}
            else{++k.semi;k.middle+=e>.012f;}
            if(after)
            {
                const RGB o=Read(base+3*bytes+x*b,scene);
                const float error=Err(t,o);
                const bool changed=error>0;
                k.changed+=changed && z<=.001f;
                k.alphaError+=t.a!=o.a;
                k.protectedUI+=changed && z>=.999f;
                k.solid+=z>=.99f;
                k.solidErrors+=changed && z>=.99f;
                k.protectedMid+=changed && z>.001f && z<.999f;
                const float hot=b==8?5.075f:670.f/1023;
                if(b==8||scene==DXGI_FORMAT_R10G10B10A2_UNORM||scene==DXGI_FORMAT_R10G10B10A2_TYPELESS){
                    const auto shown=std::max({t.r,t.g,t.b});
                    if(shown>=hot){
                        ++k.peaks;
                        k.peakErrors+=PeakError(z,shown,error,b==8,diagnostic);
                    }
                }
            }
        }
        k.busyTiles+=matches>edge*edge/3;
    }
    return k;
}
}
