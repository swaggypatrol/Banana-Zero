// The Neural Rendering pass around the model: the encode (the game's Output -> the
// model's input), the composite (the model's output -> the game's Output, in place, plus the badge, the split
// screen's divider and the sky's stripes), the preview
// picture, the frame dump, and what the game's depth adds to the model's inputs (motion vectors dilated by it, the
// control mask that sets the sky apart). One shader; g.mode picks the pass. The statistics are in nr_stats.hlsl.
// Only the reference tests use the older ModelScale fit in nr_fit.hlsl.
//
// Precompiled: the build turns this file into nr_shader.h (array nr_cso).

#include "nr_common.hlsli"
#include "late_colour.hlsli"

// Live bindings include the Native UI agreement, backbuffer and coverage. The comparison
// tests reuse these slots for the old ModelScale fit.
Texture2D<float4> gSlope : register(t4);
Texture2D<float4> gValue : register(t5);
Texture2D<float4> gRaw : register(t6);
RWTexture2D<float4> gTarget : register(u0); // encode: the proxy. composite: the game's Output. preview: the picture
RWByteAddressBuffer gDump : register(u1);   // the frame dump; for the composite, the cast pass's sums (NR_FLAG_CAST)

// ---------------------------------------------------------------------------------------------------------------
// What the game's depth adds (DilateMotion, the sky sliders, Show sky). The depth comes through t0, read through a
// view of its depth plane alone (its first channel), the motion vectors through t1, each at its own subrect. Both are
// at the render resolution in the two tested games; the passes do not count on it.

bool DepthInverted() { return (g.flags & NR_FLAG_DEPTH_INVERTED) != 0; }

float GuideDepth(uint2 q) { return gFrame.Load(int3(q + uint2(g.depthBaseX, g.depthBaseY), 0)).x; }

// Filter the binary coverage, never the depth or colour. The render-sized depth may have a
// subrect inside a larger allocation. The fully covered interior uses only the sky path.
float SkyCoverage(uint2 pixel, out float surfaceDepth)
{
    const uint2 guide = uint2(g.guideWidth, g.guideHeight);
    if (g.flags & NR_DEPTH_NO_SKY)
    {
        const uint2 q = min((2 * pixel + 1) * guide / (2 * uint2(g.width, g.height)), guide - 1);
        surfaceDepth = GuideDepth(q);
        return 0.0;
    }
    const float2 uv = (float2(pixel) + 0.5) * float2(guide) / float2(g.width, g.height) - 0.5;
    const float2 q = clamp(uv, 0.0, float2(guide - 1));
    const uint2 a = uint2(q), b = min(a + 1, guide - 1);
    const float2 f = frac(q);
    const float4 d = float4(GuideDepth(a), GuideDepth(uint2(b.x, a.y)),
                            GuideDepth(uint2(a.x, b.y)), GuideDepth(b));
    const float tl = IsSky(d.x) ? 1.0 : 0.0;
    const float tr = IsSky(d.y) ? 1.0 : 0.0;
    const float bl = IsSky(d.z) ? 1.0 : 0.0;
    const float br = IsSky(d.w) ? 1.0 : 0.0;
    // Retain the existing sky blend. Choose an actual covered surface for the rest of
    // the pixel. Interpolating device Z here would place branches at fictitious depths.
    const float4 w = float4(1.0 - f.x, f.x, 1.0 - f.x, f.x) * float4(1.0 - f.y, 1.0 - f.y, f.y, f.y)
                     * (1.0 - float4(tl, tr, bl, br));
    // On exact half-texel ties choose right/bottom to match the centre rule in Regions.
    // At 3:2 scale every third output column and row hits such a tie.
    surfaceDepth = max(w.x, w.y) > max(w.z, w.w) ? (w.x > w.y ? d.x : d.y) : (w.z > w.w ? d.z : d.w);
    return lerp(lerp(tl, tr, f.x), lerp(bl, br, f.x), f.y);
}

// Whether depth a is closer to the camera than depth b. Every comparison with a NaN is false: a NaN is never taken,
// and a texel whose own depth is NaN keeps its own motion.
bool Closer(float a, float b) { return DepthInverted() ? a > b : a < b; }

// The depth texel under texel p of a picture of `size` that shows the same view (the motion vectors, the frame): the
// one its centre falls in.
uint2 DepthTexel(uint2 p, uint2 size)
{
    const uint2 guide = uint2(g.guideWidth, g.guideHeight);
    return min((p * 2 + 1) * guide / (size * 2), guide - 1);
}

// ---------------------------------------------------------------------------------------------------------------
// The composite: the model's brightness change as a gain on the frame, its colour change added at the pixel's own
// light up to the top of the display it assumes (Shown). `frame` is the game's value, in its own units; the result is
// in the same units. `change` is the brightness change in EV before DetailStrength and MaxGainEV (ModelGain),
// `chroma` the colour change (ModelChroma).

// The share of a linear HDR pixel's luminance its colour change is added at: all of it while the pixel's largest
// channel fits the display the composite assumes (the encode's own curve, its top at g.peak = 2^HighlightColour white
// points), above that only what such a display would show. Added at a light's own luminance, which has no top, the
// model's glow around a tail light hundreds of times as bright as the white point came back hundreds of times as
// strong, as purple (Forza Horizon 6). HighlightColour 0 is the top of the model's own picture.
float Shown(float3 c, float white)
{
    const float m = Max3(Clean(c)) / (white * g.peak);
    return m > InputShoulder() ? Shoulder(m, InputShoulder()) / m : 1.0;
}

// Shorten the colour vector towards grey until every channel fits. Clipping one channel instead would turn
// the hue again. The vector has zero luminance, so this leaves y alone.
float3 FitColour(float y, float3 offset, float top)
{
    const float lowRoom = y / max(Max3(-offset), 1.0e-20);
    const float highRoom = (top - y) / max(Max3(offset), 1.0e-20);
    return y + offset * saturate(min(lowRoom, highRoom));
}

float CastSum(uint i) { return float(asint(gDump.Load((NR_S_GLOBAL + i) * 4))); }

// Soft colour ranges in peak-normalised linear RGB. For positive adjustments the original full-resolution
// pixel can identify washed-out colours. It has no influence over a strongly coloured result in another band.
float3 Bands(float3 v)
{
    const float green = smoothstep(0.045, 0.24, v.g - v.b) * smoothstep(-0.15, 0.08, v.g - v.r);
    const float warm = smoothstep(0.025, 0.19, v.r - v.b) * smoothstep(-0.035, 0.055, v.r - v.g) *
                       smoothstep(0.005, 0.12, v.g - v.b);
    const float blue = smoothstep(0.05, 0.28, v.b - v.r) * smoothstep(-0.16, 0.05, v.b - v.g) *
                       smoothstep(-0.06, 0.11, v.g - v.r);
    return float3(green, warm, blue);
}

float3 SelectiveColour(float3 c, float3 source, float white, float top)
{
    const float y = dot(c, kLuma);
    if (!(y > 1.0e-20) || any(c < 0.0) || Max3(c) > top)
        return c;

    const float light = smoothstep(0.003, 0.038, y / white);
    const float peak = Max3(c);
    float3 v = c / peak;
    const float sat = 1.0 - min(v.r, min(v.g, v.b));
    const float3 src = max(source, 0.0) / max(Max3(source), 1.0e-20);
    const float3 controls = float3(g.foliage, g.firelight, g.waterSky);
    const float3 here = Bands(v);
    const float3 faded = Bands(src) * (1.0 - smoothstep(0.06, 0.42, sat)) * (controls > 0.0);
    const float highlight = smoothstep(0.55, 0.98, peak / white);
    const float3 weight = max(here, faded) * controls * float3(1.0, highlight, 1.0) * light;

    // Restore some chroma only where the source had evidence. White on both sides stays white.
    const float recover = saturate(dot(faded * max(controls, 0.0), float3(1.0, highlight, 1.0)));
    v = lerp(v, src, 0.65 * light * recover);
    const float green = max(weight.x, 0.0);
    v.r -= 0.75 * green * max(0.0, v.r - lerp(v.b, v.g, 0.53));
    const float fire = max(weight.y, 0.0);
    v = lerp(v, float3(1.0, 0.48, 0.09), 0.60 * fire * (1.0 - smoothstep(0.55, 0.95, sat)));
    // Stone removes a green/magenta cast on muted surfaces. Leave the red-blue difference and selected
    // colours alone, including a pale flame just recovered from the input.
    const float muted = (1.0 - smoothstep(0.10, 0.48, sat)) * (1.0 - Max3(abs(weight)));
    v.rb -= g.stone * light * muted * (0.5 * (v.r + v.b) - v.g);

    const float boost = 0.90 * g.vibrance * (1.0 - sat) * light + 0.68 * (weight.x + weight.z) +
                        0.85 * min(0.0, weight.y);
    // Almost-white SDR flames need a little headroom for orange. No roll-off on neutral whites or in HDR.
    const float outY = y * (1.0 - 0.15 * fire * smoothstep(0.60, 1.0, y / top));
    const float3 offset = v * (outY / max(dot(v, kLuma), 1.0e-20)) - outY;
    return FitColour(outY, offset * max(0.0, 1.0 + boost), top);
}
// Manual balance and hue in linear light. Rotate around (1,1,1) with positive angles going red -> green.
// The component along grey drops out when we restore Rec. 709 luminance. Leave signed HDR undershoots alone.
float3 GradeColour(float3 c, float top)
{
    const float y = dot(c, kLuma);
    if (!(y > 1.0e-20) || any(c < 0.0) || Max3(c) > top)
        return c;
    const float3 balanced = c * float3(g.redGain, 1.0, g.blueGain);
    const float3 v = balanced * (y / dot(balanced, kLuma));
    const float3 rotated = (v - y) * g.hueCos + (v.zxy - v.yzx) * g.hueSinScale;
    return FitColour(y, rotated - dot(rotated, kLuma), top);
}

// Pure NR bypasses the ratio, white balance and manual grade. The SDR model result is display-encoded.
// For a linear target undo the same peak-based shoulder as EncodeLinear, with one scale for all channels.
float3 DirectOutput(float3 encoded, float3 proxy, float3 frame, float white, bool linearHdr)
{
    if (!linearHdr)
        return saturate(encoded);

    const float3 rgb = SrgbDecode(saturate(encoded));
    const float peak = Max3(rgb);
    if (peak <= InputShoulder())
        return min(rgb * white, kMaxOutput);

    // 1 has no finite inverse. At the ceiling use the last distinguishable half-float below 1.
    // If both peaks landed in the same compressed bin, the original peak is more accurate than
    // expanding that quantised bin (particularly for lights already saturated in the proxy).
    const float last = SrgbDecode1(1.0 - 1.0 / 2048.0);
    const float inputPeak = Max3(max(frame, 0.0));
    const float outputPeak = Max3(saturate(encoded));
    float expanded = white * ShoulderInverse(min(peak, last), InputShoulder());
    if (outputPeak == Max3(proxy))
        expanded = inputPeak;
    else if (outputPeak == 1.0)
        // The input may have rounded down to the previous bin. Moving it up to 1 must never dim a light.
        expanded = max(expanded, inputPeak);
    return (rgb / peak) * min(expanded, kMaxOutput);
}

float3 ManualColour(float3 result, float3 source, float white, bool linearHdr)
{
    const float top = linearHdr ? kMaxOutput : 1.0;
    const float3 ungraded = result;
    if ((g.flags & NR_FLAG_BANDS) != 0)
        result = SelectiveColour(linearHdr ? result : saturate(result), source, white, top);
    if ((g.flags & NR_FLAG_GRADE) != 0)
        result = GradeColour(linearHdr ? result : saturate(result), top);
    // Protect neutral emitters from the manual grade, including on an
    // original sky. Never fade out the scene's signed detail with it.
    if (g.flags & NR_FLAG_LATE_HDR)
        result = lerp(result, ungraded, smoothstep(white,2.0*white,Max3(source)));
    return linearHdr ? result : SrgbEncode(saturate(result));
}

// Game light. Only the *change* in log luminance passes through the small spatial filter.
// The 8x8 tile and its 2-pixel border come from immutable input/model textures. Reading
// neighbours from the in-place output would race neighbouring threads at tile boundaries.
groupshared float2 sLighting[12 * 12];

void LoadLighting(int2 origin, uint lane)
{
    [loop] for (uint i = lane; i < 144; i += 64)
    {
        const int2 q = clamp(origin + int2(i % 12, i / 12) - 2, 0, int2(g.width, g.height) - 1);
        const float3 p = gProxy.Load(int3(q, 0)).rgb;
        const float3 o = gModel.Load(int3(q, 0)).rgb;
        const float yp = dot(ProxyLinear(p), kLuma);
        const float yo = dot(ProxyLinear(o), kLuma);
        const bool valid = all(isfinite(p)) && all(isfinite(o)) && min(yp, yo) > 1.0e-6;
        const float2 ev = log2(max(float2(yp, yo), 1.0e-6));
        sLighting[i] = valid ? float2(ev.x, ev.y - ev.x) : float2(-100.0, 0.0);
    }
    GroupMemoryBarrierWithGroupSync();
}

// Interpolate the moments before normalizing. Never fetch a neighbour's colour or a previous
// frame's pixels. Adjacent regions share both samples and a continuous lighting estimate.
float2 BroadLighting(uint2 pixel)
{
    const uint2 grid = uint2(g.lightCols, g.lightRows);
    const float2 uv = (float2(pixel) + 0.5) * float2(grid) / float2(g.width, g.height) - 0.5;
    const float2 p = clamp(uv, 0.0, float2(grid - 1));
    const uint2 a = uint2(p), b = min(a + 1, grid - 1);
    const float2 f = frac(p);
    const float2 tl = asfloat(gDump.Load2(LightAddress(a)));
    const float2 tr = asfloat(gDump.Load2(LightAddress(uint2(b.x, a.y))));
    const float2 bl = asfloat(gDump.Load2(LightAddress(uint2(a.x, b.y))));
    const float2 br = asfloat(gDump.Load2(LightAddress(b)));
    return lerp(lerp(tl, tr, f.x), lerp(bl, br, f.x), f.y);
}

// Interpolate within the pixel's depth layer. A cell containing only sky or an unrelated
// foreground must contribute neither a correction nor a zero that dilutes an adjacent ridge.
float2 RegionEV(uint2 cell, uint layer, float inputEV)
{
    const float4 r = asfloat(gDump.Load4(RegionOutput(cell, layer)));
    const float local = r.x + r.y * clamp(inputEV - r.z, -2.5, 2.5);
    return float2(local * r.w, r.w);
}

float2 LayerEV(uint2 a, uint2 b, float2 f, uint layer, float x)
{
    const float2 tl = RegionEV(a, layer, x);
    const float2 tr = RegionEV(uint2(b.x, a.y), layer, x);
    const float2 bl = RegionEV(uint2(a.x, b.y), layer, x);
    const float2 br = RegionEV(b, layer, x);
    return lerp(lerp(tl, tr, f.x), lerp(bl, br, f.x), f.y);
}

float AdaptiveExposure(uint2 pixel, float3 proxy, float surfaceDepth)
{
    const uint4 global = gDump.Load4(NR_REGION_GLOBAL);
    if (global.w != g.frame || global.z != 0 || !all(isfinite(proxy)))
        return 1.0;
    const uint2 size = uint2(g.lightCols, g.lightRows);
    const float2 uv = (float2(pixel) + 0.5) / float2(g.width, g.height);
    const float2 p = clamp(uv * float2(size) - 0.5, 0.0, float2(size - 1));
    const uint2 a = uint2(p), b = min(a + 1, size - 1);
    const float2 f = frac(p);
    const float x = log2(max(dot(ProxyLinear(proxy), kLuma), 1.0e-6));
    const uint hint = (g.flags & NR_FLAG_RELATIVE_DEPTH) ? gDump.Load(NR_DEPTH_HINT) : 0;
    const float z = (g.flags & NR_FLAG_STABLE_DEPTH) && isfinite(surfaceDepth)
                  ? DepthLayer(SurfaceLogDepth(surfaceDepth, hint)) : 0.0;
    const uint lo = uint(z);
    float2 estimate = LayerEV(a, b, f, lo, x);
    if (frac(z) > 0.0)
        estimate = lerp(estimate, LayerEV(a, b, f, min(lo + 1u, NR_DEPTH_LAYERS - 1u), x), frac(z));
    // Never feed the global input meter or a different surface's gain back into the frame.
    const float delta = estimate.x / max(estimate.y, 1e-5) * smoothstep(0.005, 0.12, estimate.y);
    return exp2(clamp(delta, -1.0, 1.0));
}

float3 GameLight(float3 model, float3 source, uint2 pixel, uint2 local, bool linearHdr, bool changed)
{
    const int centre = int(local.y + 2) * 12 + int(local.x + 2);
    const float2 here = sLighting[centre];
    if (here.x < -90.0 || any(source < 0.0))
        return source;
    // Weight by the original scene to avoid importing a torch's gain into a nearby dark wall.
    // A uniform NR change cancels even when its sign flips every frame. Fine contrast survives.
    float sum = 0.0, mass = 0.0, variation = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
    {
        [unroll] for (int x = -2; x <= 2; ++x)
        {
            const float2 v = sLighting[centre + y * 12 + x];
            const float diff = v.x - here.x;
            const float weight = v.x < -90.0 ? 0.0 : 1.0 / (1.0 + 4.0 * diff * diff);
            sum += weight * v.y;
            mass += weight;
            variation += weight * min(1.0, abs(diff) + abs(v.y - here.y));
        }
    }
    float detail = clamp(here.y - sum / max(mass, 1.0), -0.5, 0.5);
    if (g.nrContrast > 0.0 && (g.flags & NR_FLAG_STABILIZE))
    {
        const float2 broad = BroadLighting(pixel);
        const float adjusted = SurfaceDelta(here.x, here.y, asfloat(gDump.Load(NR_TONE_CORRECTION)));
        const float relative = adjusted - broad.x / max(broad.y, 1.0e-6);
        // A common exposure swing cancels in both residuals. Mix only those residuals.
        // Keep full slope through 1.5 stops, then ease towards 2 stops for outliers.
        const float extra = max(abs(relative) - 1.5, 0.0);
        const float texture = relative - sign(relative) * extra * (extra / (0.5 + extra));
        float confidence = smoothstep(0.01, 0.10, broad.y) * smoothstep(-17.0, -12.5, here.x)
                           * (1.0 - smoothstep(-1.6, -0.55, here.x));
        // When depth is absent, preserve the old response on bright featureless sky.
        if (!(g.flags & NR_FLAG_STABLE_DEPTH))
            confidence *= 1.0 - smoothstep(-4.0, -2.5, here.x)
                                * (1.0 - smoothstep(0.005, 0.05, variation / max(mass, 1.0)));
        detail = lerp(detail, texture, g.nrContrast * confidence);
    }
    if (!changed && detail == 0.0)
        return source;
    const float3 colour = ProxyLinear(model);
    const float top = linearHdr ? kMaxOutput : 1.0;
    const float target = min(top, dot(source, kLuma) * exp2(detail));
    const float3 result = colour * (target / max(dot(colour, kLuma), 1.0e-6));
    return FitColour(target, result - target, top);
}

// Current-frame NR sky. Scale only its relative luminance, keeping the model's colour,
// the game's underlying HDR light and the current spatial pattern of the clouds.
float3 SkyLighting(float3 source, float3 proxy, float3 model, bool linearHdr)
{
    const float3 p = ProxyLinear(proxy), o = ProxyLinear(model);
    const float yp = dot(p, kLuma), yo = dot(o, kLuma);
    if (min(yp, yo) < 1.0e-6 || any(source < 0.0))
        return source;
    const uint4 history = gDump.Load4(NR_SKY_CORRECTION);
    const float2 endpoints = asfloat(history.xy);
    const float correction = lerp(endpoints.x, endpoints.y, SkyBand(yp));
    if (all(proxy == model) && correction == 0.0)
        return source;
    // The saturated sun supplies no reliable exposure reading. Keep its direct emission.
    const float confidence = 1.0 - smoothstep(0.92, 1.0, Max3(p));
    float gain = SkyDeltaEV(p, o, yp, yo) + correction;
    // A bright overcast sky can end up darker than the hazy skyline: the surface
    // fit restores the buildings but deliberately excludes the sky. Reuse the
    // slow sky-only baseline, never the surface histogram or last frame's pixels.
    if (linearHdr && (g.flags & NR_FLAG_AUTO_INPUT) && (g.reserved & NR_MATCH_RANGE) &&
        history.w == g.frame && history.z > 8u)
    {
        const float brightEV = asfloat(gDump.Load(NR_SKY_FILTER + 12));
        const float lift = clamp((-brightEV - 0.04) * 0.80, 0.0, 0.45);
        // A shared offset preserves local cloud contrast. Fade out in dim sky,
        // tiny gaps and near identity. Never turn a negative gain positive.
        const float weight = smoothstep(8.0, 48.0, float(history.z)) * smoothstep(0.33, 0.68, yp);
        gain += min(weight * lift, 0.90 * max(-gain, 0.0));
    }
    const float top = linearHdr ? kMaxOutput : 1.0;
    const float target = min(top, dot(source, kLuma) * exp2(gain));
    const float3 sky = FitColour(target, o * (target / yo) - target, top);
    return lerp(source, sky, confidence);
}

// A single gain for all three channels. Even emitters smaller than a
// sampling cell get the per-pixel check. With no usable histogram use a
// conservative fixed knee, never the previous frame's fit.
float3 MatchRange(float3 light, float3 source, float white, bool linearHdr)
{
    if (!(g.reserved & NR_MATCH_RANGE) || any(light < 0.0) || any(source < 0.0)) return light;
    const float peak = Max3(light);
    if (!(peak > 0.0) || !isfinite(peak)) return light;
    const uint4 stamp = gDump.Load4(NR_RANGE_OFFSET);
    float tail = linearHdr ? 1.50 : 0.80;
    float gain = 1.0;
    if (stamp.x == g.frame && stamp.w == 1u)
    {
        const float4 x = asfloat(gDump.Load4(NR_RANGE_OFFSET + 16));
        const float4 y = asfloat(gDump.Load4(NR_RANGE_OFFSET + 32));
        const float level = log2(max(1e-8, dot(light, kLuma) / white));
        const float3 t = saturate((level - x.xyz) / max(0.001, x.yzw - x.xyz));
        gain = exp2(y.x + dot(y.yzw - y.xyz, t*t*(3.0 - 2.0*t)));
        tail = asfloat(stamp.z);
    }
    const float matched = peak * gain;
    const float rolled = NrRangePeak(matched, Max3(source), tail * white);
    const float limited = min(rolled, linearHdr ? kMaxOutput : 1.0);
    return light * (limited < matched ? limited / peak : gain);
}

// A bright light keeps its immediate response. Both lighting paths meet in linear light.
// Their highlights are protected separately and the player's manual grade is applied once.
float3 ProtectOutput(float3 direct, float3 frame, float white, bool linearHdr, float exposure,
                     float sky, float3 skyLight, float2 band)
{
    const float3 source = linearHdr ? frame : SrgbDecode(saturate(frame));
    float3 light = linearHdr ? direct : SrgbDecode(saturate(direct));
    float factor = 1.0;
    if (exposure != 1.0)
    {
        const float level = max(Max3(source), Max3(light)) / white;
        // Wide transition keeps the luminance ramp monotone even at the maximum +1 EV.
        factor = lerp(exposure, 1.0, smoothstep(0.10, 0.72, level));
        if (!linearHdr)
            factor = min(factor, 1.0 / max(Max3(light), 1.0e-8));
        light *= factor;
    }
    const float3 uncorrected = light;
    light = MatchRange(light, source, white, linearHdr);
    if (band.x < 0 && sky == 0.0 && factor == 1.0 && all(light == uncorrected) &&
             (g.flags & (NR_FLAG_GRADE | NR_FLAG_BANDS)) == 0)
        return direct; // preserve even the SDR code values exactly
    if (sky > 0.0)
    {
        // SkyLighting already referenced the game sky. Running it through the
        // surface histogram again made a lamp on the ground relight the clouds.
        // Retain the emergency roll-off, independent of the surface fit.
        if (g.reserved & NR_MATCH_RANGE)
        {
            const float peak = Max3(skyLight);
            const float rolled = NrRangePeak(peak, Max3(source), linearHdr ? 1.50 * white : 0.80);
            if (rolled < peak) skyLight *= rolled / peak;
        }
        light = sky >= 1.0 ? skyLight : lerp(light, skyLight, sky);
    }
    // The same residual covers a marked sky, linear RR depth with no
    // clear value and the boundary between the sky and a surface.
    if (band.x >= 0) light = NrLightMix(source, light, band, white,
                                       (g.reserved & (NR_MATCH_RANGE | NR_LOCAL_HDR)) != 0);
    return ManualColour(light, source, white, linearHdr);
}

float3 ApplyChange(float3 frame, float change, float3 chroma, float white, bool linearHdr)
{
    const float requested = change * g.detail;
    const float gain = (g.flags & NR_FLAG_UNRESTRICTED) != 0 ? requested : clamp(requested, -g.maxGain, g.maxGain);
    const float3 c = linearHdr ? frame : SrgbDecode(saturate(frame));
    const float3 scaled = c * exp2(gain);
    const float at = (linearHdr ? Shown(c, white) : 1.0) * dot(max(scaled, 0.0), kLuma);
    float3 result = scaled + (g.detail * g.colour * at) * chroma;
    // A colour change may not push a channel below zero, or further below than the frame itself had it; nothing may
    // go above what the Output can store, unless the frame was already there.
    result = clamp(result, min(scaled, 0.0), max(c, kMaxOutput));
    if ((g.flags & NR_FLAG_UNRESTRICTED) != 0)
        result = clamp(result, -kMaxOutput, kMaxOutput);
    return ManualColour(result, c, white, linearHdr);
}

// GlobalColour (NR_FLAG_CAST): the model's white balance, measured on this frame by the cast pass (nr_stats.hlsl) as a
// gain per channel on the greyish parts of its picture (Greyness, Tint, CastTint), castColour of it divided out of the
// model's colour at this pixel, whose light in the model's input is `light`. So greys stay grey, a white-balance cast
// comes off every pixel exactly, a saturated colour loses only its own share of it (a red light has no blue to lose),
// and what the model changes here against there stays. In Forza Horizon 6 the model's white balance moves a grey's B/G
// by several per cent within seconds as the scene changes. The model can white-balance only what its output has room
// for, so the share divided out fades from all of it below the shoulder to none where the model's input is at its top
// (a white highlight it left white keeps its colour).

// The white balance from the cast and spread passes' sums, R and B over G in EV: the intercept b of the tint as a
// linear function of the greyish pixel's own chroma c (GreyChroma), tint = b + A c, by least squares weighted by
// greyness. The model changes saturation too, and a near-grey colour shows that as a tint of its own (a warm-lit
// near-grey loses some of its warmth, which reads as blue): the mean tint over the greyish pixels mixes the two, and
// swung the greys' colour from frame to frame more than no correction at all (Quake II RTX through tools/nrloop.py);
// the intercept is the tint of a grey. A ridge of NR_GREY_SPREAD^2 on A: greyish pixels with little spread of chroma
// give no slope, and b is then their mean tint; nor do covariances the sums' rounding could make up: each of the
// cast pass's groups rounds its sums once to 1/statsScale, so the ridge grows by that much over the greyness at most.
// In means: b = mean t - Cov(c, t)' (Cov(c) + ridge)^-1 mean c. The
// slope's share counts only as far as the fit is trusted to reach grey from its pixels: times NR_GREY_REACH /
// (NR_GREY_REACH + d^2), d^2 = mean c' (Cov(c) + spread^2)^-1 mean c, so that greyish pixels all far from grey, a frame
// of one saturated colour, give their mean tint. Then shrunk as a white balance measured on little grey should be:
// NR_GREY_PRIOR of the picture counts as grey that is untinted, so a loading screen with 0.1% of grey loses a fifth of
// it, a road with 18% nearly all. `grey` is the weights' sum, above 0; `prior` the prior's, in the same units.
float2 CastTint(float grey, float prior)
{
    const float2 c = float2(CastSum(NR_G_CHROMA_R), CastSum(NR_G_CHROMA_B)) / grey;
    const float2 t = float2(CastSum(NR_G_TINT_R), CastSum(NR_G_TINT_B)) / grey;
    const float shrink = grey / (grey + prior);
    // Cov(c) + ridge, and Cov(c, t) one column per tint (R, then B): the spread pass summed them around the means.
    const float groups = float((g.modelWidth + 31) / 32) * float((g.modelHeight + 31) / 32);
    if (grey <= 0.5 * groups)
        return t * shrink; // the spread pass cannot locate a mean within the sums' rounding error
    const float ridge = NR_GREY_SPREAD * NR_GREY_SPREAD + 0.5 * groups / grey;
    const float rr = CastSum(NR_G_RR) / grey + ridge;
    const float rb = CastSum(NR_G_RB) / grey;
    const float bb = CastSum(NR_G_BB) / grey + ridge;
    const float2 ctR = float2(CastSum(NR_G_R_TINT_R), CastSum(NR_G_B_TINT_R)) / grey;
    const float2 ctB = float2(CastSum(NR_G_R_TINT_B), CastSum(NR_G_B_TINT_B)) / grey;
    const float det = rr * bb - rb * rb;
    if (!(det > 0.0))
        return t * shrink;
    // (Cov + ridge)^-1 mean c: symmetric, so its product with Cov(c, t) gives the slope's share of b, and with mean c d^2.
    const float2 m = float2(bb * c.x - rb * c.y, rr * c.y - rb * c.x) / det;
    const float trust = NR_GREY_REACH / (NR_GREY_REACH + max(dot(m, c), 0.0));
    return (t - trust * float2(dot(m, ctR), dot(m, ctB))) * shrink;
}

void TakeCastOff(inout float3 chroma, float3 light)
{
    if ((g.flags & NR_FLAG_CAST) == 0 || g.castColour == 0.0)
        return;
    const float grey = CastSum(NR_G_GREY);
    const float luminance = dot(light, kLuma);
    if (!(grey > 0.0) || !(luminance > kChromaFloor))
        return;
    const float prior = NR_GREY_PRIOR * g.statsScale * float(g.modelWidth) * float(g.modelHeight);
    const float room = saturate((1.0 - Max3(light)) / (1.0 - InputShoulder()));
    const float2 tint = g.castColour * room * CastTint(grey, prior);
    const float3 own = light / luminance;
    const float3 c = (own + chroma) * float3(exp2(-tint.x), 1.0, exp2(-tint.y));
    const float y = dot(c, kLuma);
    if (y > 0.0)
        chroma = c / y - own;
}

// ---------------------------------------------------------------------------------------------------------------
// ModelScale (NR_FLAG_SCALED): the model works on a smaller copy of the frame, modelWidth x modelHeight at the top left
// of the proxy and of its output; each of its texels spans stepX x stepY frame pixels.

// The light the model's input holds for a frame value, before sRGB (what ProxyLinear gives back): the white point and
// the shoulder for linear HDR, the decoded value for a display-encoded frame.
float3 ProxyLight(float3 frame, float white, bool linearHdr)
{
    return linearHdr ? min(EncodeLinear(frame, white, InputShoulder()), 1.0) : SrgbDecode(saturate(Clean(frame)));
}

// The model's input at texel q: the mean of that light over the frame pixels the texel spans, each weighted by how
// much of it the texel covers, sRGB-encoded as the full-size encode stores it.
float4 EncodeScaled(uint2 q, bool linearHdr, bool packUI)
{
    const float2 step = float2(g.stepX, g.stepY);
    const float2 frameSize = float2(g.width, g.height);
    const float2 lo = float2(q) * step;
    const float2 hi = min(lo + step, frameSize);
    const uint2 first = uint2(lo);
    const uint2 end = min(uint2(ceil(hi)), uint2(g.width, g.height));
    const float white = linearHdr ? WhitePoint() : 1.0;
    float3 sum = float3(0.0, 0.0, 0.0);
    float weight = 0.0, coverage = 0.0;
    [loop] for (uint y = first.y; y < end.y; ++y)
    {
        const float wy = min(hi.y, float(y) + 1.0) - max(lo.y, float(y));
        [loop] for (uint x = first.x; x < end.x; ++x)
        {
            const float w = wy * (min(hi.x, float(x) + 1.0) - max(lo.x, float(x)));
            if (w <= 0.0)
                continue;
            const uint2 pixel = uint2(x, y);
            const float3 frame = gFrame.Load(int3(pixel + uint2(g.baseX, g.baseY), 0)).rgb;
            sum += w * ProxyLight(LateDecode(frame), white, linearHdr);
            // Pack the actual displayed RGB and area coverage on exactly
            // the same footprint as the HUD-less scene. Never decimate alpha.
            if (packUI)
            {
                float4 mask = gModel.Load(int3(pixel + uint2(g.baseX, g.baseY), 0));
                coverage += w * SafeCoverage((g.flags & NR_FLAG_UI_RED) ? mask.r : mask.a);
            }
            weight += w;
        }
    }
    float3 rgb = SrgbEncode(weight > 0.0 ? min(sum / weight, 1.0) : float3(0.0, 0.0, 0.0));
    return float4(rgb, packUI && weight > 0.0 ? saturate(coverage / weight) : 1.0);
}

float3 ApplyLayers(uint2 p, float3 first, bool nativeUI);

// Reconstruct the NR change, preserving the full-size source signal. Bilinear taps
// follow proxy edges. Clamp to the active subrect, never sample stale border texels.
float3 BudgetOutput(uint2 pixel, float3 proxy)
{
    uint2 last = uint2(g.modelWidth, g.modelHeight) - 1;
    float2 uv = clamp((float2(pixel) + 0.5) / float2(g.stepX,g.stepY) - 0.5, 0.0, float2(last));
    float2 t = frac(uv);
    float3 delta = 0;
    float total = 0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        uint2 offset = uint2(i & 1, i >> 1);
        uint2 q = min(uint2(uv) + offset, last);
        float3 input = gProxy.Load(int3(q,0)).rgb;
        float3 output = gModel.Load(int3(q,0)).rgb;
        // Bands live on the model grid. Apply the same detail/light controls
        // to each tap before reconstruction, including the range probe.
        if (g.reserved & NR_COMBINE_LAYERS)
            output = ApplyLayers(q,output,(g.flags & NR_FLAG_UI_NATIVE) != 0);
        float2 blend = lerp(1.0 - t, t, float2(offset));
        float3 distance = input - proxy;
        float weight = blend.x * blend.y / (1.0 + 24.0 * dot(distance, distance));
        delta += (output - input) * weight;
        total += weight;
    }
    return saturate(proxy + delta / max(total, 1.0e-6));
}

// The model texel frame pixel q falls in; q itself while the model works at the frame's size.
uint2 ModelTexel(uint2 q)
{
    if (!Scaled())
        return q;
    return min(uint2((float2(q) + 0.5) / float2(g.stepX, g.stepY)), uint2(g.modelWidth, g.modelHeight) - 1);
}

// The model's change at frame pixel id, whose own guide is `guide`: the fits (nr_fit.hlsl) of the four model texels
// around the pixel's centre, blended bilinearly and applied to that guide, then held within the least and the most the
// model itself changed at those four, so that no edge the frame has and the model's picture lacks can make more of a
// change than the model made. False when the model changed nothing at any of the four: the pixel stays as it was.
bool ScaledChange(uint2 id, float guide, out float change, out float3 chroma)
{
    const float2 last = float2(g.modelWidth, g.modelHeight) - 1.0;
    const float2 u = clamp((float2(id) + 0.5) / float2(g.stepX, g.stepY) - 0.5, 0.0, last);
    const uint2 q0 = uint2(u);
    const uint2 q1 = min(q0 + 1, uint2(last));
    const float2 f = u - float2(q0);
    const uint2 taps[4] = { q0, uint2(q1.x, q0.y), uint2(q0.x, q1.y), q1 };
    const float weights[4] = { (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y };
    float3 sum = float3(0.0, 0.0, 0.0);
    float3 low = float3(1.0e30, 1.0e30, 1.0e30), high = float3(-1.0e30, -1.0e30, -1.0e30);
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        const float3 slope = gSlope.Load(int3(taps[i], 0)).xyz;
        const float4 value = gValue.Load(int3(taps[i], 0));
        const float3 raw = gRaw.Load(int3(taps[i], 0)).xyz;
        sum += weights[i] * (slope * (guide - value.w) + value.xyz);
        low = min(low, raw);
        high = max(high, raw);
    }
    const float3 held = clamp(sum, low, high);
    change = held.x;
    chroma = ChromaFromRedBlue(held.y, held.z);
    return any(low != 0.0) || any(high != 0.0);
}

// ---------------------------------------------------------------------------------------------------------------
// The zebra classes of a proxy pixel: 1 when its largest channel went into the shoulder, 2 when it was
// compressed by more than 3 EV (the curve's slope below 1/8), 0 elsewhere and whenever the frame is not linear HDR.
// The curve is the identity below the shoulder and rises monotonically above it, so the proxy's own largest channel
// tells where the frame's was.

uint ZebraClass(float3 proxyEncoded, bool linearHdr)
{
    if (!linearHdr)
        return 0;
    const float m = Max3(SrgbDecode(saturate(proxyEncoded)));
    if (m > InputShoulder() + kHeavyU * (1.0 - InputShoulder()))
        return 2u;
    return m > InputShoulder() ? 1u : 0u;
}

// ---------------------------------------------------------------------------------------------------------------
// The frame dump (nr_shared.h): four halves per pixel, two words.

uint2 Pack(float4 v) { return uint2(f32tof16(v.r) | (f32tof16(v.g) << 16), f32tof16(v.b) | (f32tof16(v.a) << 16)); }

uint2 ReducedSize() { return uint2(g.width, g.height) / NR_DUMP_SCALE; }
uint2 CropSize() { return min(uint2(NR_DUMP_CROP, NR_DUMP_CROP), uint2(g.width, g.height)); }
uint2 CropOrigin() { return (uint2(g.width, g.height) - CropSize()) / 2; }

// Where the closing word goes: after the header and the eight pictures.
uint DumpEnd()
{
    const uint2 reduced = ReducedSize();
    const uint2 crop = CropSize();
    return NR_DUMP_HEADER_BYTES + NR_DUMP_PICTURES * (reduced.x * reduced.y + crop.x * crop.y) * 8;
}

void DumpStore(uint picture, uint2 id, float4 value)
{
    const uint2 reduced = ReducedSize();
    const uint2 crop = CropSize();
    uint pixel;
    if (g.part == 0)
        pixel = picture * reduced.x * reduced.y + id.y * reduced.x + id.x;
    else
        pixel = NR_DUMP_PICTURES * reduced.x * reduced.y + picture * crop.x * crop.y + id.y * crop.x + id.x;
    gDump.Store2(NR_DUMP_HEADER_BYTES + pixel * 8, Pack(value));
}

// The value of `source` for dump pixel `id`: the mean of its NR_DUMP_SCALE square in the reduced picture, the pixel
// itself in the crop from the centre. `base` offsets into the game's Output.
float4 DumpRead(Texture2D<float4> source, uint2 id, uint2 base)
{
    if (g.part != 0)
        return source.Load(int3(id + CropOrigin() + base, 0));
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    [loop] for (uint y = 0; y < NR_DUMP_SCALE; ++y)
    {
        [loop] for (uint x = 0; x < NR_DUMP_SCALE; ++x)
            sum += source.Load(int3(id * NR_DUMP_SCALE + uint2(x, y) + base, 0));
    }
    return sum / float(NR_DUMP_SCALE * NR_DUMP_SCALE);
}

// The same for the model's output, which may be smaller than the frame (ModelScale): each frame pixel reads the
// model texel it falls in.
float4 DumpReadModel(uint2 id)
{
    if (g.part != 0)
        return gModel.Load(int3(ModelTexel(id + CropOrigin()), 0));
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    [loop] for (uint y = 0; y < NR_DUMP_SCALE; ++y)
    {
        [loop] for (uint x = 0; x < NR_DUMP_SCALE; ++x)
            sum += gModel.Load(int3(ModelTexel(id * NR_DUMP_SCALE + uint2(x, y)), 0));
    }
    return sum / float(NR_DUMP_SCALE * NR_DUMP_SCALE);
}

// The proxy for the dump, its alpha replaced by the zebra class (the largest in the square for the reduced picture),
// read like the model's output.
float4 DumpProxy(uint2 id, bool linearHdr)
{
    if (g.part != 0)
    {
        const float3 e = gProxy.Load(int3(ModelTexel(id + CropOrigin()), 0)).rgb;
        return float4(e, float(ZebraClass(e, linearHdr)));
    }
    float3 sum = float3(0.0, 0.0, 0.0);
    uint zebra = 0;
    [loop] for (uint y = 0; y < NR_DUMP_SCALE; ++y)
    {
        [loop] for (uint x = 0; x < NR_DUMP_SCALE; ++x)
        {
            const float3 e = gProxy.Load(int3(ModelTexel(id * NR_DUMP_SCALE + uint2(x, y)), 0)).rgb;
            sum += e;
            zebra = max(zebra, ZebraClass(e, linearHdr));
        }
    }
    return float4(sum / float(NR_DUMP_SCALE * NR_DUMP_SCALE), float(zebra));
}

// ---------------------------------------------------------------------------------------------------------------

// A previous good frame is not evidence for a new terminal surface. Recheck
// 256 distributed points this frame before applying any change, on the GPU.
#include "material.hlsli"
#include "nr_layers.hlsli"

float4 NrLightTap(int2 q)
{
    const bool scaled = Scaled();
    const bool nativeUI = (g.flags & NR_FLAG_UI_NATIVE) != 0;
    int2 size = scaled ? int2(g.modelWidth,g.modelHeight) : int2(g.width,g.height);
    q = clamp(q, 0, size-1);
    float3 a = gProxy.Load(int3(q,0)).rgb;
    float3 b = gModel.Load(int3(q,0)).rgb;
    // Budgeted UI has already been uncovered on the model grid. The
    // native full-size path still has the packed HUD. Do not sample ink.
    if (nativeUI && !scaled)
    {
        float4 u = gRaw.Load(int3(q + int2(g.baseX,g.baseY),0));
        if (DisplayCoverage(u) > .001) return float4(0,0,0,16);
        b = RecoverScene(a,b,u.rgb,1.0);
    }
    if (g.reserved & NR_COMBINE_LAYERS)
        b = ApplyLayers(q,b,nativeUI);
    if (!all(isfinite(a)) || !all(isfinite(b))) return float4(0,0,0,16);
    return float4(a, NrCodeGain(a,b));
}

// One thread per 4x4 focus site. Reference and preceding outputs stay on
// the GPU. Only per-site errors leave it, never colour samples. Identical
// coordinates across all candidates, irrespective of the model subrect.
float3 FocusRead(uint address)
{
    const uint v = gDump.Load(address);
    return float3(v & 1023, (v>>10) & 1023, (v>>20) & 1023) / 1023.0;
}
void MeasureFocus(uint2 id)
{
    const uint2 grid=uint2(NR_FOCUS_COLS,NR_FOCUS_ROWS);
    if (any(id>=grid)) return;
    const uint i=id.y*grid.x+id.x;
    const uint2 size=uint2(g.width,g.height);
    const uint2 a=id*size/grid, b=(id+1)*size/grid;
    // Desynchronise sampling from periodic fence/grass textures.
    uint hash=(i+1)*0x9e3779b9u;
    hash=(hash^(hash>>16))*0x85ebca6bu;
    const uint2 top=a+uint2(hash>>16,hash & 65535u)%(b-a-3);
    float4 sum=0;
    float2 left=0, above[4];
    bool valid=true;
    [loop] for (uint n=0; n<16; ++n)
    {
        const uint2 q=top+uint2(n&3,n>>2);
        const float3 original=gFrame.Load(int3(q,0)).rgb;
        float3 output;
        [branch] if (Scaled()) output=BudgetOutput(q,original);
        else {
            output=gModel.Load(int3(q,0)).rgb;
            if(g.reserved & NR_COMBINE_LAYERS) output=ApplyLayers(q,output,false);
        }
        const uint address=(i*16+n)*4;
        const uint prev=address+NR_FOCUS_SCORES/2;
        valid=valid && all(isfinite(output));
        const uint3 bits=uint3(round(saturate(output)*1023));
        const uint packed=bits.x | (bits.y<<10) | (bits.z<<20);
        if (g.part==1) { gDump.Store(prev,packed); continue; }
        output=float3(bits)/1023.0;
        float3 delta=0;
        if(g.part==0) gDump.Store(address,packed);
        else delta=output-FocusRead(address);
        sum.x+=dot(abs(delta),float3(1,1,1));
        sum.z+=dot(abs(output-FocusRead(prev)),float3(1,1,1));
        const float2 y=float2(dot(delta,kLuma),dot(original,kLuma));
        if(n&3) sum.yw+=abs(y-left);
        if(n>=4) sum.yw+=abs(y-above[n&3]);
        left=above[n&3]=y;
    }
    if(g.part!=1) {
        if(!valid) sum.x=-1;
        gDump.Store4(NR_FOCUS_SCORES+i*16,asuint(sum/float4(48,24,48,24)));
        if(!i) gDump.Store(NR_FOCUS_SCORES+NR_FOCUS_POINTS*16,g.frame);
    }
}
groupshared uint2 uiMatches[64];
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
    const uint2 base = uint2(g.baseX, g.baseY);
    const bool linearHdr = (g.flags & NR_FLAG_LINEAR_HDR) != 0;
    if (g.mode == NR_MODE_FOCUS) {
        if (g.part==3) {
            if(id.x<g.width && id.y<g.height)
                gTarget[id.xy]=float4(BudgetOutput(id.xy,gFrame.Load(int3(id.xy,0)).rgb),1);
        }
        else MeasureFocus(id.xy);
        return;
    }
    if (g.mode == NR_MODE_STILL) {
        if(id.x<g.width && id.y<g.height) gTarget[id.xy]=0;
        return;
    }
    // Use a single area filter for scene, UI and P1 -> P2. Keep the original
    // separate encode below in the comparison build to preserve its test DXIL.
    const bool encodeHere = !kComparison && (g.mode == NR_MODE_ENCODE || g.mode == NR_MODE_UI_PACK) && Scaled();
    if (g.mode == NR_MODE_RESIZE_PASS || encodeHere)
    {
        if (id.x>=g.modelWidth || id.y>=g.modelHeight) return;
        // P1 is already display encoded. Downsample its light, not its codes.
        if (encodeHere || (g.stepX >= 1 && g.stepY >= 1))
            gTarget[id.xy] = EncodeScaled(id.xy, encodeHere && linearHdr, encodeHere && g.mode == NR_MODE_UI_PACK);
        else
        {
            uint2 last=uint2(g.width,g.height)-1;
            float2 uv=clamp((float2(id.xy)+.5)*float2(g.stepX,g.stepY)-.5,0,float2(last));
            float2 t=frac(uv);
            float3 light=0;
            [unroll] for(uint j=0;j<4;j++)
            {
                uint2 offset=uint2(j&1,j>>1);
                uint2 q=min(uint2(uv)+offset,last);
                float2 w=lerp(1-t,t,float2(offset));
                light+=w.x*w.y*SrgbDecode(saturate(gFrame.Load(int3(q,0)).rgb));
            }
            gTarget[id.xy]=float4(SrgbEncode(light),1);
        }
        return;
    }
    if (g.mode == NR_MODE_LAYER_SAMPLE) { SampleLayers(id.xy); return; }
    if (g.mode == NR_MODE_LAYERS) { ExtractLayers(id.xy,local.xy,lane); return; }
    if (g.mode == NR_MODE_UNCOVER)
    {
        // Scaled UI: P1 is no longer needed in corrected form. Recover in
        // place, one thread per texel, after the model's UAV barrier.
        if (id.x < g.modelWidth && id.y < g.modelHeight)
        {
            float3 corrected;
            [branch] if (Scaled()) corrected = gTarget[id.xy].rgb;
            else corrected = gModel.Load(int3(id.xy,0)).rgb;
            gTarget[id.xy] = float4(Uncover(id.xy,corrected),1);
        }
        return;
    }
    if (g.mode == NR_MODE_UI_CHECK)
    {
        uint2 valid = 0;
        // 64x64 stratified taps in the same workgroup. Three isolated
        // outliers used to switch the entire frame (and pre-FG) off.
        [loop] for (uint i=0; i<64; ++i)
        {
            uint2 xy = local.xy + 8 * uint2(i&7, i>>3);
            int3 uv = int3((2*xy+1)*uint2(g.width,g.height)/128,0);
            float4 mask = gModel.Load(uv);
            float a = (g.flags & NR_FLAG_UI_RED) ? mask.r : mask.a;
            float3 delta = abs(gProxy.Load(uv).rgb - gFrame.Load(uv).rgb);
            if (!isfinite(a) || a<0 || a>1 || !all(isfinite(delta))) valid.y += 4096;
            else if (a<=0.001)
            {
                ++valid.x;
                if (Max3(delta)>0.0045) ++valid.y;
            }
        }
        uiMatches[lane] = valid;
        [unroll] for (uint step=32; step>0; step>>=1)
        {
            GroupMemoryBarrierWithGroupSync();
            if (lane<step) uiMatches[lane] += uiMatches[lane+step];
        }
        if (lane==0)
        {
            uint2 count=uiMatches[0];
            float miss=float(count.y)/max(1u,count.x);
            float confidence=count.x>=1024 ? 1.0-smoothstep(.02,.04,miss) : 0.0;
            gTarget[uint2(0,0)]=confidence;
        }
        return;
    }
    // Uniform branch, before all per-thread bounds checks, including the split divider.
    if (kComparison && g.mode == NR_MODE_COMPOSITE && (g.flags & NR_FLAG_GAME_LIGHT) != 0)
        LoadLighting(int2(id.xy - local.xy), lane);

    if (g.mode == NR_MODE_DILATE)
    {
        // Each motion vector texel takes the motion of the nearest, by depth, of itself and its four neighbours (as
        // nrprobe's T7 did): along the edge of something in front, the texels just outside it move with it, so the
        // display pixels its edge covers between two texels follow it rather than what lies behind.
        if (id.x >= g.outWidth || id.y >= g.outHeight)
            return;
        const uint2 size = uint2(g.outWidth, g.outHeight);
        const uint2 taps[4] = { uint2(id.x > 0 ? id.x - 1 : 0, id.y), uint2(min(id.x + 1, size.x - 1), id.y),
                                uint2(id.x, id.y > 0 ? id.y - 1 : 0), uint2(id.x, min(id.y + 1, size.y - 1)) };
        uint2 best = id.xy;
        float bestDepth = GuideDepth(DepthTexel(best, size));
        [unroll] for (uint i = 0; i < 4; ++i)
        {
            const float d = GuideDepth(DepthTexel(taps[i], size));
            if (Closer(d, bestDepth))
            {
                best = taps[i];
                bestDepth = d;
            }
        }
        gTarget[id.xy] = float4(gModel.Load(int3(best + uint2(g.motionBaseX, g.motionBaseY), 0)).xy, 0.0, 0.0);
        return;
    }
    if (g.mode == NR_MODE_MAT_VIEW)
    {
        if(id.x<g.width && id.y<g.height)
        {
            uint2 q=(2*id.xy+1)*uint2(g.outWidth,g.outHeight)/(2*uint2(g.width,g.height));
            gTarget[id.xy]=float4(.5*gFrame.Load(int3(q,0)).xyz,1.0);
        }
        return;
    }
    if (g.mode == NR_MODE_MATERIAL)
    {
        if (id.x < g.outWidth && id.y < g.outHeight) gTarget[id.xy] = MaterialControls(id.xy);
        return;
    }
    if (g.mode == NR_MODE_SKY)
    {
        // The control mask, one texel per depth texel: .x times Intensity (the model's final blend), .y times
        // LocalTone, .z times LocalStructure; .w unused (the teardown, nrprobe's T8). The sky gets the sky sliders,
        // everything else 1, which is what no mask at all does.
        if (id.x >= g.outWidth || id.y >= g.outHeight)
            return;
        const bool sky = IsSky(GuideDepth(id.xy));
        gTarget[id.xy] = float4(1.0, sky ? g.skyTone : 1.0, sky ? g.skyStructure : 1.0, 1.0);
        return;
    }

    if (g.mode == NR_MODE_PREVIEW || g.mode == NR_MODE_DUMP_BEFORE || g.mode == NR_MODE_DUMP_AFTER)
    {
        if (id.x >= g.outWidth || id.y >= g.outHeight)
            return;
        if (g.mode == NR_MODE_DUMP_BEFORE)
        {
            DumpStore(0, id.xy, DumpRead(gFrame, id.xy, base));
            DumpStore(1, id.xy, DumpProxy(id.xy, linearHdr));
            DumpStore(2, id.xy, DumpReadModel(id.xy));
            if (g.part == 0 && all(id.xy == 0))
            {
                const float exposure = InputExposure();
                if (g.flags & NR_FLAG_AUTO_INPUT)
                    gDump.Store2(NR_D_INPUT_FIT * 4, asuint(float2(gExposure.Load(int3(2,0,0)).x, InputShoulder())));
                gDump.Store3(NR_D_TAG * 4, uint3(g.frame, asuint(linearHdr ? WhitePoint() : 1.0), asuint(exposure)));
            }
            return;
        }
        if (g.mode == NR_MODE_DUMP_AFTER)
        {
            DumpStore(3, id.xy, DumpRead(gFrame, id.xy, base));
            if (g.part == 0 && all(id.xy == 0))
                gDump.Store(DumpEnd(), g.frame);
            return;
        }

        // The preview: the mean of a g.scale square of the proxy or the model's output, as the SDR
        // picture it is. The zebra stripes mark squares where any one pixel went into the shoulder (magenta) or was
        // compressed by more than 3 EV (red), so a single bright reflection is not averaged away.
        const bool showOutput = (g.flags & NR_FLAG_PREVIEW_OUTPUT) != 0;
        const bool zebra = (g.flags & NR_FLAG_ZEBRA) != 0 && !showOutput && linearHdr;
        float3 sum = float3(0.0, 0.0, 0.0);
        uint marked = 0;
        [loop] for (uint y = 0; y < g.scale; ++y)
        {
            [loop] for (uint x = 0; x < g.scale; ++x)
            {
                const uint2 q = ModelTexel(min(id.xy * g.scale + uint2(x, y), uint2(g.width - 1, g.height - 1)));
                const float3 e = saturate(showOutput ? gModel.Load(int3(q, 0)).rgb : gProxy.Load(int3(q, 0)).rgb);
                sum += e;
                if (zebra)
                    marked = max(marked, ZebraClass(e, true));
            }
        }
        float3 colour = sum / float(g.scale * g.scale);
        if (marked != 0 && ((id.x + id.y) / 4) % 2 == 0)
            colour = marked == 2 ? float3(1.0, 0.15, 0.15) : float3(0.95, 0.3, 0.95);
        gTarget[id.xy] = float4(colour, 1.0);
        return;
    }

    if (kComparison && (g.mode == NR_MODE_ENCODE || g.mode == NR_MODE_UI_PACK) && Scaled())
    {
        // The dispatch covers the model's picture.
        if (id.x >= g.modelWidth || id.y >= g.modelHeight)
            return;
        gTarget[id.xy] = EncodeScaled(id.xy, linearHdr, g.mode == NR_MODE_UI_PACK);
        return;
    }

    // A separate sparse dispatch uses the *same* current scene, pass mix, regional
    // corrections and sky as the composite. Never write u0 (scene) or u2 (pre-FG).
    const bool measuring = g.mode == NR_MODE_RANGE_SAMPLE;
    uint tap = 0;
    if (measuring)
    {
        const uint2 grid = uint2(NrRangeCols(g.width), NrRangeRows(g.height));
        if (id.x >= 2 * grid.x || id.y >= grid.y) return;
        const uint2 cell = uint2(id.x / 2, id.y);
        const uint2 size = uint2(g.width, g.height);
        const uint2 a = cell * size / grid, b = (cell + 1) * size / grid;
        const uint index = id.y * grid.x + cell.x;
        // Stable spatial jitter avoids repeatedly sampling a particular texture phase.
        uint hash = (index + 1) * 0x9e3779b9u;
        hash = (hash ^ (hash >> 16)) * 0x85ebca6bu;
        const uint2 step = (hash & 1) && b.y > a.y + 1 ? uint2(0, 1) : uint2(1, 0);
        const uint2 start = a + uint2(hash >> 16, hash & 65535u) % (b - a - step);
        tap = NR_STABILITY_BYTES + NR_RANGE_HEADER + (index * 2 + (id.x & 1)) * 8;
        if (all(id.xy == 0)) gDump.Store4(NR_STABILITY_BYTES, uint4(g.frame, grid, g.flags));
        gDump.Store2(tap, uint2(0xffffffffu, 0xffffffffu)); // invalid, including early exits
        id.xy = start + (id.x & 1) * step;
        if (g.splitX && id.x < g.splitX + 2) return;
    }

    if (id.x >= g.width || id.y >= g.height)
        return;
    const uint2 pos = id.xy + base;

    if (g.mode == NR_MODE_UI_PACK)
    {
        // The old and new model builds both read only UI.a and Backbuffer.rgb.
        // Never feed raw HDR codes, camera-linear values or premultiplied UI to NR.
        float3 back = gFrame.Load(int3(pos,0)).rgb;
        float4 mask = gModel.Load(int3(pos,0));
        float a = (g.flags & NR_FLAG_UI_RED) ? mask.r : mask.a;
        float3 encoded = linearHdr ? SrgbEncode(min(EncodeLinear(LateDecode(back), WhitePoint(), InputShoulder()), 1.0))
                                   : saturate(Clean(back));
        gTarget[pos] = float4(encoded, SafeCoverage(a));
        return;
    }

    if (g.mode == NR_MODE_ENCODE)
    {
        const float4 frame = gFrame.Load(int3(pos, 0));
        float3 proxy;
        if (linearHdr)
        {
            const float white = WhitePoint();
            proxy = SrgbEncode(min(EncodeLinear(LateDecode(frame.rgb), white, InputShoulder()), 1.0));
        }
        else
            proxy = saturate(Clean(frame.rgb)); // display-encoded already: the model gets it as it is
        gTarget[id.xy] = float4(proxy, 1.0);
        return;
    }

    // The composite, in place: this pixel of the game's Output is read, then written, by this thread alone (a typed
    // UAV load; nr_dx12.cpp checks the format supports it).
    const float4 rawFrame = gTarget[pos];
    const float4 frame = float4(LateDecode(rawFrame.rgb), rawFrame.a);
    const bool withUI = (g.flags & NR_FLAG_UI_NATIVE) != 0;
    const bool share = !measuring && withUI && (g.reserved & NR_SHARE_SCENE);
    if (share) gCompanion[id.xy] = rawFrame;
    const float4 back = withUI ? gValue.Load(int3(pos,0)) : rawFrame;
    float4 ui = withUI ? gRaw.Load(int3(pos,0)) : 0.0;
    if (withUI) ui.a = DisplayCoverage(ui);
    const float visible = 1.0 - ui.a;
    const float white = linearHdr ? WhitePoint() : 1.0;
    bool write = false;
    float4 result = frame;
    // DLSS on the left, NR on the right. The divider is dark on one side and white on the other.
    const bool left = g.splitX != 0 && id.x < g.splitX;
    float agreement=1.0;
    if (withUI)
    {
        // A split or unmodified pixel must always come from the real game image.
        // Refuse untagged UI, opaque edges, out-of-range colours and bright UI.
        agreement = gSlope.Load(int3(0,0,0)).r;
        if (ui.a <= 0.001)
        {
            // Keep the hard protection boundary. Ease the NR contribution
            // out before reaching it, so one PQ code cannot flip a highlight.
            float difference = Max3(abs(back.rgb-rawFrame.rgb));
            agreement *= 1.0-smoothstep(.001,.005,difference);
        }
        // Uncovered peaks still carry signed scene detail. Keep the HUD
        // bypass identical to the coverage threshold in UiPixels.
        bool hot = ((g.flags & NR_FLAG_LATE_PQ) && max(Max3(back.rgb),Max3(rawFrame.rgb)) >= 669.5/1023.0) ||
                   ((g.flags & NR_FLAG_LATE_SCRGB) && max(Max3(back.rgb),Max3(rawFrame.rgb)) >= 406.0/80.0);
        if (!(agreement>0) || visible <= 0.01 || (hot && (measuring || ui.a > 0.001)) || !all(isfinite(back)) || !all(isfinite(frame)) ||
            (left && id.x + 2 < g.splitX))
        {
            if (!measuring) gTarget[pos] = back;
            return;
        }
    }
    if (g.splitX != 0 && id.x + 2 >= g.splitX && id.x < g.splitX + 2)
    {
        result.rgb = id.x < g.splitX ? float3(0.0, 0.0, 0.0) : float3(white, white, white);
        result.rgb = LateEncode(result.rgb);
        gTarget[pos] = withUI && ui.a > 0.001 ? back : float4(result.rgb,back.a);
        return;
    }
    // Colour correction covers the whole NR side, even where the model did nothing. DetailStrength 0 and non-finite
    // inputs still bypass the whole composite.
    const bool active = !left && g.detail != 0.0 && all(isfinite(frame.rgb));
    float wideSurface=0;
    // NrSetOutput fixes Pure and Protect for both the composite and RangeProbe.
    if (active && (!kComparison || (g.flags & NR_FLAG_PURE) != 0))
    {
        float3 model, proxy;
        [branch] if (Scaled())
        {
            proxy = linearHdr ? SrgbEncode(ProxyLight(frame.rgb, white, true)) : saturate(Clean(frame.rgb));
            model = BudgetOutput(id.xy, proxy);
        }
        else
        {
            model = gModel.Load(int3(id.xy, 0)).rgb;
            proxy = gProxy.Load(int3(id.xy, 0)).rgb;
        }
        // Native output already includes the game's UI. Recover just the scene
        // for the nonlinear HDR inverse and manual controls; reapply coverage
        // exactly once in linear light against the real, untouched backbuffer.
        if (!Scaled())
        {
            if (withUI) model = RecoverScene(proxy,model,ui.rgb,visible);
            if (g.reserved & NR_COMBINE_LAYERS) model=ApplyLayers(id.xy,model,withUI);
        }
        const bool changed = any(model != proxy);
        const bool protect = !kComparison || (g.flags & NR_FLAG_PROTECT) != 0;
        const bool grade = (g.flags & (NR_FLAG_GRADE | NR_FLAG_BANDS)) != 0;
        const bool lateHdr = linearHdr && (g.flags & NR_FLAG_LATE_HDR) != 0;
        float exposure = 1.0;
        const bool gameLight = kComparison && (g.flags & NR_FLAG_GAME_LIGHT) != 0;
        float sky = 0.0, surfaceDepth = 0.0;
        if (protect && (g.flags & NR_FLAG_STABLE_DEPTH) && ((g.flags & NR_FLAG_STABLE_SCENE) || gameLight))
            sky = SkyCoverage(id.xy, surfaceDepth);
        if (sky < 1.0 && (g.flags & NR_FLAG_STABILIZE) && !gameLight)
            exposure = (g.flags & NR_FLAG_STABLE_SCENE) && g.lightCols && g.lightRows
                     ? AdaptiveExposure(id.xy, proxy, surfaceDepth) : asfloat(gDump.Load(0));
        const bool useSky = sky > 0.0 && (g.flags & NR_FLAG_NR_SKY) && (g.flags & NR_FLAG_STABILIZE);
        if (sky >= 1.0 && !useSky)
        {
            // SkyTone and SkyStructure are only model inputs. Guarantee an actual bypass here,
            // including clipped highlights and the midtone exposure correction.
            if (grade)
            {
                const float3 source = lateHdr ? max(frame.rgb, 0.0) : (linearHdr ? frame.rgb : ProxyLinear(frame.rgb));
                const float3 graded = ManualColour(source, source, white, linearHdr);
                if (!lateHdr || any(graded != source))
                {
                    result.rgb = graded;
                    write = true;
                }
            }
        }
        // An isolated pixel can round to the proxy code at a curve crossing.
        // It must receive the same global correction as its neighbours.
        else if (all(isfinite(model)) && (changed || useSky || (protect &&
                 (grade || exposure != 1.0 || g.nrContrast > 0.0 || (g.reserved & (NR_MATCH_RANGE | NR_LOCAL_HDR))))))
        {
            // Match against the proxy's reference through the 709 boundary, including
            // GameLight, SkyLighting and isolated unchanged pixels. Keep the signed
            // original for the meter and the final residual.
            const float3 reference = lateHdr ? max(frame.rgb, 0.0) : frame.rgb;
            float3 direct = reference;
            const float3 source = linearHdr ? reference : ProxyLinear(frame.rgb);
            float3 skyLight = source;
            if (useSky)
                skyLight = SkyLighting(source, proxy, model, linearHdr);
            if (sky < 1.0 && gameLight && (changed || g.nrContrast > 0.0))
            {
                const float3 light = GameLight(model, source, id.xy, local.xy, linearHdr, changed);
                direct = linearHdr ? light : SrgbEncode(saturate(light));
            }
            else if (sky < 1.0 && changed)
                direct = DirectOutput(model, proxy, frame.rgb, white, linearHdr);
            float2 band = float2(-1,0);
            bool matched = (g.reserved & (NR_MATCH_RANGE | NR_LOCAL_HDR)) != 0;
            if (!measuring && protect && linearHdr && (matched || lateHdr))
            {
                band.x = NrLightWeight(Max3(reference),white,matched);
                [branch] if (band.x > 0 && (!withUI || ui.a <= .001) && all(isfinite(proxy)))
                {
                    float2 posModel = Scaled() ? (float2(id.xy)+.5)/float2(g.stepX,g.stepY)-.5 : float2(id.xy);
                    band.y = NrLightDetail(posModel,proxy,model,Scaled());
                }
            }
            const float3 output = protect ? ProtectOutput(direct, reference, white, linearHdr, exposure, sky, skyLight, band) : direct;
            if (!lateHdr || any(output != reference))
            {
                wideSurface = 1.0 - sky;
                result.rgb = output;
                write = true;
            }
        }
    }
    else if (active)
    {
        float change = 0.0;
        float3 chroma = 0.0;
        bool changed;
        if (Scaled())
        {
            const float3 light = ProxyLight(frame.rgb, white, linearHdr);
            changed = ScaledChange(id.xy, Guide(light), change, chroma);
            if (changed)
                TakeCastOff(chroma, light);
        }
        else
        {
            const float3 proxyEncoded = gProxy.Load(int3(id.xy, 0)).rgb;
            const float3 modelEncoded = gModel.Load(int3(id.xy, 0)).rgb;
            changed = any(modelEncoded != proxyEncoded);
            if (changed)
            {
                const float3 p = ProxyLinear(proxyEncoded);
                const float3 o = ModelLinear(modelEncoded, proxyEncoded);
                change = ModelGain(p, o);
                chroma = ModelChroma(p, o);
                TakeCastOff(chroma, p);
            }
        }
        if (changed || (g.flags & (NR_FLAG_GRADE | NR_FLAG_BANDS)) != 0)
        {
            result.rgb = ApplyChange(frame.rgb, change, chroma, white, linearHdr);
            write = true;
        }
    }

    // Fade the scene correction before both range metering and composition.
    // The HUD-less pre-FG copy and backbuffer must receive the same change.
    if (withUI && write && agreement<1)
        result.rgb=lerp((g.flags & NR_FLAG_LATE_HDR)?max(frame.rgb,0.0):frame.rgb,result.rgb,agreement);
    if (measuring)
    {
        // Exclude even semi-transparent tagged UI. HDR display paths also leave
        // signed colours and protected emitters out of the range fit.
        if (!active || (withUI && ui.a > 0.001) || !all(isfinite(result.rgb))) return;
        const float3 a = linearHdr ? frame.rgb / white : SrgbDecode(saturate(frame.rgb));
        const float3 b = linearHdr ? result.rgb / white : SrgbDecode(saturate(result.rgb));
        if (!all(isfinite(a)) || !all(isfinite(b)) || min(min(a.r, a.g), a.b) < -0.0001 ||
            ((g.flags & NR_FLAG_LATE_HDR) && Max3(a) >= 2.0)) return;
        // Exclude true black bars. Keep real shadow crush in either image.
        const float2 luma = float2(dot(a, kLuma), dot(b, kLuma));
        if (luma.x > 1.0e-5 && all(isfinite(luma)))
            gDump.Store2(tap, asuint(log2(max(luma, 1.0e-6))));
        return;
    }

    // Show sky: purple stripes over what counts as sky, on both sides of the split screen, as bright as the white point.
    if ((g.flags & NR_FLAG_SHOW_SKY) != 0 && ((id.x + id.y) / 8) % 2 == 0)
    {
        if (IsSky(GuideDepth(DepthTexel(id.xy, uint2(g.width, g.height)))))
        {
            result.rgb = float3(0.95, 0.3, 0.95) * white;
            write = true;
        }
    }

    // The badge: a green square in the bottom-right corner for a few seconds after NR starts, so that
    // NR being on is visible at a glance. Inset by half its side from both edges; as bright as the white point.
    if (g.badgeSize != 0)
    {
        const uint inset = g.badgeSize / 2;
        const uint2 corner = uint2(g.width - inset - g.badgeSize, g.height - inset - g.badgeSize);
        if (id.x >= corner.x && id.x < corner.x + g.badgeSize && id.y >= corner.y && id.y < corner.y + g.badgeSize)
        {
            result.rgb = float3(0.0, white, 0.0);
            write = true;
        }
    }
    if (withUI)
    {
        float3 raw = back.rgb;
        if (write && all(isfinite(result.rgb)))
        {
            if (g.flags & NR_FLAG_LATE_HDR)
            {
                float3 mapped = LateResult(rawFrame.rgb,frame.rgb,result.rgb,white,id.xy,wideSurface);
                if (share) gCompanion[id.xy]=float4(mapped,rawFrame.a);
                if (any(mapped != rawFrame.rgb))
                {
                    float3 scene = LateDecode(mapped);
                    float3 shown = LateDecode(back.rgb);
                    float3 candidate = shown + visible*(scene-frame.rgb);
                    float limit = max(Max3(shown)*1.10,2.0*white);
                    candidate *= min(1.0,limit/max(1e-6,Max3(candidate)));
                    if (all(isfinite(candidate))) raw = all(back.rgb == rawFrame.rgb) && ui.a == 0.0 ? mapped : LateEncode(candidate);
                }
            }
            else
            {
                if (share) gCompanion[id.xy]=float4(saturate(result.rgb),rawFrame.a);
                raw = saturate(back.rgb + visible*(result.rgb-rawFrame.rgb));
            }
        }
        gTarget[pos]=float4(raw,back.a);
        return;
    }
    if (write)
    {
        if (g.flags & NR_FLAG_LATE_HDR)
            result.rgb = LateResult(rawFrame.rgb, frame.rgb, result.rgb, white, id.xy, wideSurface);
        gTarget[pos] = result;
    }
}
