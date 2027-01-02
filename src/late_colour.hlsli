// Display-referred RGB only. Work in linear Rec.709, with 1 = 80 cd/m2.
// PQ values MUST be decoded before the primaries change. Never put PQ codes
// or negative scRGB values through the model's sRGB transfer function.
#include "nr_highlights.hlsli"

float3 LateDecode(float3 raw)
{
    if (!(g.flags & NR_FLAG_LATE_PQ))
        return raw;
    const float3 t = pow(saturate(raw), 32.0 / 2523.0);
    const float3 rgb = 125.0 * pow(max(t - 3424.0/4096.0, 0.0) / (2413.0/128.0 - (2392.0/128.0) * t), 16384.0/2610.0);
    return mul(float3x3(1.660491,-0.587641,-0.072850,
                       -0.124550,1.132900,-0.008350,
                       -0.018151,-0.100579,1.118730), rgb);
}

float3 To2020(float3 light)
{
    return mul(float3x3(0.627404,0.329283,0.043313,
                        0.069097,0.919540,0.011363,
                        0.016391,0.088013,0.895596), light);
}

float3 LateEncode(float3 light)
{
    if (!(g.flags & NR_FLAG_LATE_PQ))
        return light;
    const float3 rgb = To2020(light);
    const float3 t = pow(saturate(rgb / 125.0), 2610.0 / 16384.0);
    return pow((3424.0/4096.0 + (2413.0/128.0) * t) / (1.0 + (2392.0/128.0) * t), 2523.0/32.0);
}

// Only a verified display transform establishes the primaries. A signed
// filter undershoot outside even BT.2020 is not a wide-gamut surface.
bool WideDisplay(float3 c)
{
    return dot(c,kLuma)>0 && ((g.flags & NR_FLAG_LATE_PQ) ||
           ((g.flags & NR_FLAG_LATE_SCRGB) && all(To2020(c)>=-1e-5*Max3(c))));
}

// Require detail on opposite sides of a pixel. A flat sign, a light or
// one isolated silhouette does not provide support for a new texture.
// Include 1-texel checks when radius > 1 so fine 2px textures at 4K/8K do not alias.
float WideContrast(int2 q, int2 end, float3 c, int radius)
{
    int2 x=int2(radius,0), y=int2(0,radius);
    float dx=min(Max3(abs(gProxy[max(q-x,0)].rgb-c)),Max3(abs(gProxy[min(q+x,end)].rgb-c)));
    float dy=min(Max3(abs(gProxy[max(q-y,0)].rgb-c)),Max3(abs(gProxy[min(q+y,end)].rgb-c)));
    return max(dx,dy);
}

float WideTexture(uint2 p)
{
    // gProxy is only valid inside the current NR input, even though its
    // allocation stays display-sized across subrect changes.
    uint2 size=Scaled()?uint2(g.modelWidth,g.modelHeight):uint2(g.width,g.height);
    int2 end=int2(size)-1;
    int2 q=Scaled()?min(int2((float2(p)+.5)*float2(size)/float2(g.width,g.height)),end):int2(p);
    int radius=clamp(int((size.y+540)/1080),1,3);
    float3 c=gProxy[q].rgb;
    float contrast=WideContrast(q,end,c,1);
    if (radius>1) contrast=max(contrast,WideContrast(q,end,c,radius));
    return smoothstep(.002,.030,contrast);
}

// Fade to a bounded luminance change on the original chromaticity as the
// model loses colour information. Matching has already separated the NR
// texture from the game's light, even above the display shoulder.
float3 LateResult(float3 raw, float3 source, float3 light, float white, uint2 p, float surface)
{
    if (!all(isfinite(light)) || !all(isfinite(source)) || all(light == source))
        return raw;
    const float peak = max(Max3(source), 0.0);
    const float outside = max(-min(source.r, min(source.g, source.b)), 0.0);
    const bool matched = (g.reserved & (NR_MATCH_RANGE | NR_LOCAL_HDR)) != 0;
    // Peak-limit only newly created light. Preserve the original peak if higher.
    light *= min(1.0, max(peak * 1.10, white * 2.0) / max(Max3(light), 1.0e-6));
    [branch] if (outside>0)
    {
        float wide=smoothstep(0.0,0.025,outside/max(peak,0.00001));
        float delta=0;
        float band = NrLightWeight(peak,white,matched);
        [branch] if ((surface>0 || band>0) && WideDisplay(source))
        {
            // The existing model proxy clips negative 709 channels. Measure
            // NR against that same input, then return the relative change to
            // the signed original. Do not relight neighbours via a new proxy.
            float y=dot(max(source,0),kLuma);
            float relative=(dot(light,kLuma)-y)/max(y,white*kGainFloor);
            float texture=WideTexture(p);
            delta=surface*texture*relative/(1+4*abs(relative));
            delta=min(delta,max(0,white*2/max(peak,1e-6)-1));
            // A flat, out-of-gamut display plate has no trustworthy
            // chroma in the proxy. Preserve its existing edge guard.
            delta=lerp(delta,texture*clamp(relative,-.10,.10),band);
        }
        if (wide==1 && delta==0) return raw;
        light=lerp(light,source*(1+delta),wide);
    }
    if (all(light == source)) return raw;
    return LateEncode(light);
}
