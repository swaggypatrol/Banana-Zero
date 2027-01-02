// What nr.hlsl, nr_stats.hlsl and nr_fit.hlsl all compute: the white point, the encode's shoulder and its inverse,
// sRGB, the brightness and colour change the composite applies, and the guide that brings that change back to the
// frame's size. One copy, so that the statistics and the fit measure exactly what the passes do.

#include "nr_shared.h"

// The shader test harness also dispatches pre-Pure NR modes. Make this a
// compile-time choice so those reference filters never enter the shipped DXIL.
#if defined(NR_SHIPPING)
static const bool kComparison = false;
#else
static const bool kComparison = true;
#endif

ConstantBuffer<NrConstants> g : register(b0);
Texture2D<float4> gFrame : register(t0);    // the game's Output (see nr_shared.h)
Texture2D<float4> gModel : register(t1);    // the model's output
Texture2D<float4> gProxy : register(t2);    // the model's input
Texture2D<float4> gExposure : register(t3); // game exposure or the GPU input curve

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722); // luminance of linear Rec. 709 RGB

// Added to both luminances before the model's change is taken as a ratio: in the near-black the model's changes are
// small in absolute terms but huge as ratios, and would otherwise all hit MaxGainEV. 1/4096 of the white point is
// below one 8-bit step of the sRGB-encoded proxy.
static const float kGainFloor = 1.0 / 4096.0;
// Below this luminance (proxy units) the model's colour change is ignored: its hue there is noise.
static const float kChromaFloor = 1.0 / 16384.0;
// How close to 1 the inverse shoulder is taken: 1 itself is infinitely far above the white point.
static const float kMaxU = 1.0 - 1.0 / 4096.0;
// The largest value the composite writes where the frame had less: the top of R11G11B10_FLOAT, just under the top of
// R16G16B16A16_FLOAT, so that no gain turns a finite pixel into infinity when the Output stores it.
static const float kMaxOutput = 65024.0;
// The curve's slope is below 1/8 (more than 3 EV of compression) above s + kHeavyT (1 - s): (1 + t)^2 > 8.
static const float kHeavyT = 1.8284271;
// The same point on the output side of the curve: s + kHeavyU (1 - s), where u = t / (1 + t).
static const float kHeavyU = 0.64644661;

float Max3(float3 v) { return max(v.r, max(v.g, v.b)); }

// A cleared depth sample. Use the same predicate for the overlay, the meter and the final sky.
bool IsSky(float d)
{
    return !(g.flags & NR_DEPTH_NO_SKY) && d >= 0.0 && d <= 1.0 &&
           ((g.flags & NR_FLAG_DEPTH_INVERTED) ? d <= 1e-6 : d >= 1.0 - 1e-6);
}

float SurfaceDepthAt(uint2 pixel)
{
    const uint2 size = uint2(g.guideWidth, g.guideHeight);
    const uint2 q = min((2 * pixel + 1) * size / (2 * uint2(g.width, g.height)), size - 1);
    return gFrame.Load(int3(q + uint2(g.depthBaseX, g.depthBaseY), 0)).x;
}

bool SkyAtPixel(uint2 pixel)
{
    if (g.flags & NR_DEPTH_NO_SKY)
        return false;
    return IsSky(SurfaceDepthAt(pixel));
}

// Work in device depth measured from the sky endpoint, for either depth convention.
// No camera near plane, distance in metres or game-specific threshold is assumed.
float SurfaceLogDepth(float d, uint hint)
{
    // Match the existing log bands for ordinary hardware Z. Linear view Z can
    // use either sign. With no direction, preserve ordering and resolution at
    // both ends of [0,1] without declaring either endpoint to be the sky.
    if (g.flags & NR_FLAG_LINEAR_DEPTH)
        return -min(19.0, log2(1.0 + abs(d)));
    if (g.flags & NR_FLAG_RELATIVE_DEPTH)
    {
        const float z = saturate(d);
        // Use all ten layers at the densely populated end if the current
        // distribution favours it. This hint never enables a sky mask.
        if (hint != 0)
            return log2(max(hint == 2 ? z : 1.0 - z, 1e-6));
        const float odds = max(z, 1e-6) / max(1.0 - z, 1e-6);
        return clamp(0.5 * log2(odds) - 9.5, -19.0, 0.0);
    }
    return log2(max((g.flags & NR_FLAG_DEPTH_INVERTED) ? d : 1.0 - d, 1e-6));
}

float DepthLayer(float logDepth)
{
    return clamp(-0.5 * logDepth - 0.5, 0.0, float(NR_DEPTH_LAYERS - 1));
}

uint RegionIndex(uint2 cell, uint layer)
{
    return (cell.y * g.lightCols + cell.x) * NR_DEPTH_LAYERS + layer;
}
uint RegionOutput(uint2 cell, uint layer) { return NR_LIGHT_OFFSET + RegionIndex(cell, layer) * 16u; }
uint RegionHistory(uint2 cell, uint layer, uint frame)
{
    return NR_REGION_BANKS + ((frame & 1u) * NR_REGION_RECORDS + RegionIndex(cell, layer)) * NR_REGION_STRIDE;
}

uint LightAddress(uint2 cell)
{
    return NR_LIGHT_OFFSET + 8u * (cell.y * g.lightCols + cell.x);
}

float SurfaceBand(float logY) { return saturate((logY + 10.0) / 8.0); }

// Remove a fast change in the slope of NR's response to input light. Both the broad
// field and its full-resolution residual must use exactly the same adjusted change.
float SurfaceDelta(float logY, float deltaEV, float slopeCorrection)
{
    return deltaEV + (SurfaceBand(logY) - 0.5) * slopeCorrection;
}

// A channel the model can be given: NaN is 0, below zero is 0, infinity is a very large number.
float Clean1(float v) { return isnan(v) ? 0.0 : clamp(v, 0.0, 1.0e30); }
float3 Clean(float3 c) { return float3(Clean1(c.r), Clean1(c.g), Clean1(c.b)); }

float SrgbEncode1(float v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
float3 SrgbEncode(float3 v) { return float3(SrgbEncode1(v.r), SrgbEncode1(v.g), SrgbEncode1(v.b)); }
float SrgbDecode1(float e) { return e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4); }
float3 SrgbDecode(float3 e) { return float3(SrgbDecode1(e.r), SrgbDecode1(e.g), SrgbDecode1(e.b)); }

// The fitted curve lives beside 1/W so every pass sees the same values.
float InputShoulder()
{
    return (g.flags & NR_FLAG_AUTO_INPUT) ? gExposure.Load(int3(1,0,0)).x : g.shoulder;
}

float InputExposure()
{
    if (!(g.flags & NR_FLAG_EXPOSURE)) return 0.0;
    return gExposure.Load(int3((g.flags & NR_FLAG_AUTO_INPUT) ? 3 : 0,0,0)).x;
}

// Legacy settings supply pre-exposure times 2^EV. Automatic fitting
// supplies 1 and folds the entire scale into the first exposure texel.
float WhitePoint()
{
    float white = g.whiteScale;
    if ((g.flags & NR_FLAG_EXPOSURE) != 0)
    {
        const float exposure = gExposure.Load(int3(0, 0, 0)).x;
        if (exposure > 1.0e-20 && exposure < 1.0e20) // NaN fails both
            white /= exposure;
    }
    return white > 1.0e-20 && white < 1.0e20 ? white : 1.0;
}

// The encode's curve on m, the largest channel of frame / white point: m itself up to s (Shoulder), then
// s + (1 - s) t / (1 + t) with t = (m - s) / (1 - s). Continuous with slope 1 at s, approaching 1 as m grows, and
// with a closed-form inverse. Applied to the largest channel and then to all three alike, so the hue stays.
float Shoulder(float m, float s)
{
    if (m <= s)
        return m;
    const float t = (m - s) / (1.0 - s);
    return s + (1.0 - s) * (t / (1.0 + t));
}

float ShoulderInverse(float y, float s)
{
    if (y <= s)
        return y;
    const float u = min((y - s) / (1.0 - s), kMaxU);
    return s + (1.0 - s) * (u / (1.0 - u));
}

// What undoing the shoulder multiplies a proxy pixel by, given its largest channel y: 1 below the shoulder.
float InverseScale(float y, float s) { return y > s ? ShoulderInverse(y, s) / max(y, 1.0e-20) : 1.0; }

// A continuous coordinate on the game's sky, from dim cloud to bright sky. Both meter
// and composite use the *input*, so a change in the model cannot move the reference.
float SkyBand(float yp)
{
    return smoothstep(-5.5, -1.75, log2(max(yp, 1.0e-6)));
}

// RGB values are linear in the proxy's range. Use the game's HDR radiance as the reference.
// Around a clipped sun, a one-code difference can explode through the inverse shoulder. Soften
// just the extra expansion above the shoulder, keeping the original sun's radiance available.
float SkyDeltaEV(float3 p, float3 o, float yp, float yo)
{
    float delta = log2(max(yo, 1.0e-6)) - log2(max(yp, 1.0e-6));
    if (g.flags & NR_FLAG_LINEAR_HDR)
    {
        const float extra = log2(InverseScale(Max3(o), InputShoulder()) / InverseScale(Max3(p), InputShoulder()));
        delta += (1.0 - smoothstep(0.90, 1.0, Max3(p))) * extra / (1.0 + abs(extra));
    }
    return clamp(delta, -3.0, 3.0);
}


// The frame as the model's input (linear, before sRGB): white point, then the shoulder on the largest channel.
float3 EncodeLinear(float3 frame, float white, float s)
{
    const float3 x = Clean(frame) / white;
    const float m = Max3(x);
    return m > s ? x * (Shoulder(m, s) / m) : x;
}

// The model's input and output as linear light in the proxy's units. A NaN from the model counts as no change.
float3 ProxyLinear(float3 encoded) { return SrgbDecode(saturate(encoded)); }
float3 ModelLinear(float3 encoded, float3 proxyEncoded)
{
    const float3 e = float3(isnan(encoded.r) ? proxyEncoded.r : encoded.r, isnan(encoded.g) ? proxyEncoded.g : encoded.g,
                            isnan(encoded.b) ? proxyEncoded.b : encoded.b);
    return SrgbDecode(clamp(e, 0.0, 2.0));
}

// The brightness change the composite applies, in EV, before DetailStrength and MaxGainEV: the model's luminance
// over the proxy's. Exactly 0 when the model returned its input.
float ModelGain(float3 p, float3 o)
{
    const float yp = dot(p, kLuma);
    const float yo = dot(o, kLuma);
    return yo == yp ? 0.0 : log2((yo + kGainFloor) / (yp + kGainFloor));
}

// The model's colour change: its chromaticity (colour over luminance) minus the proxy's. 0 in the near-black.
float3 ModelChroma(float3 p, float3 o)
{
    const float yp = dot(p, kLuma);
    const float yo = dot(o, kLuma);
    return yp > kChromaFloor && yo > kChromaFloor ? o / yo - p / yp : float3(0.0, 0.0, 0.0);
}

// Both chromaticities have luminance 1, so the colour change has none: its red and blue say what its green is. The fit
// (nr_fit.hlsl) carries those two, and the composite takes green from them.
float3 ChromaFromRedBlue(float r, float b) { return float3(r, -(kLuma.r * r + kLuma.b * b) / kLuma.g, b); }

// The model's white balance, for GlobalColour, measured where a white balance shows: on the greyish parts of its
// picture. How much a pixel counts: (its smallest channel over its largest)^2 in the proxy, below the shoulder, with
// every channel of both pictures above 1/1024 (the near black's colour is noise, a compressed highlight's is the
// encode's); 0 elsewhere. Its tint there: the model's gain on red and on blue over its gain on green, in EV, held to
// +-2. The white balance is then fitted from these (nr.hlsl's CastTint).
static const float kTintFloor = 1.0 / 1024.0;
float Greyness(float3 p, float3 o)
{
    const float lo = min(p.r, min(p.g, p.b));
    const float hi = Max3(p);
    if (!(lo > kTintFloor) || !(min(o.r, min(o.g, o.b)) > kTintFloor) || hi >= InputShoulder())
        return 0.0;
    const float share = lo / hi;
    return share * share;
}
float2 Tint(float3 p, float3 o)
{
    return clamp(float2(log2((o.r * p.g) / (p.r * o.g)), log2((o.b * p.g) / (p.b * o.g))), -2.0, 2.0);
}
// A greyish pixel's own chroma in the proxy, log2 of red over green and of blue over green: what the fit of the tint
// (nr.hlsl's CastTint) tells a change of saturation from white balance by. Only where Greyness counts it, so every
// channel is above kTintFloor.
float2 GreyChroma(float3 p) { return float2(log2(p.r / p.g), log2(p.b / p.g)); }

// ModelScale (NR_FLAG_SCALED): the model works on a smaller copy of the frame, and the fit and the composite bring its
// change back to the frame's size along a guide: the log2 luminance of the model's input in linear light, with the
// gain's floor, so that an edge is a step in it as large as the eye sees it, in the darks as in the lights.
bool Scaled() { return (g.flags & NR_FLAG_SCALED) != 0; }

float SafeCoverage(float a)
{
    return isfinite(a) && a >= 0.0 && a <= 1.0 ? a : 1.0;
}

// At native resolution t6 contains our FP16 pack with coverage in A. When
// scaled, final composition and metering use the *full* game coverage instead.
float DisplayCoverage(float4 texel)
{
    return SafeCoverage(Scaled() && (g.flags & NR_FLAG_UI_RED) ? texel.r : texel.a);
}
float Guide(float3 p) { return log2(dot(p, kLuma) + kGainFloor); }
