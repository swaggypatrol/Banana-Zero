// Statistics of the Neural Rendering pass (StatsLog, and the menu's readouts): how the frame's brightness lies
// relative to the white point, how much of it the encode compresses, and how much the model changed. Accumulated in
// group shared memory, merged into a small buffer (u1) that nr_dx12.cpp copies into a readback ring; the counts and
// the layout are in nr_shared.h.
//
// The legacy scene meter uses a histogram followed by a resolve. Automatic
// fitting uses one group and the previous frame's output range summary.
//
// Each thread of the statistics looks at a 2x2 square of pixels, so a 16x16 group covers 32x32 and merges its
// histogram once; each thread of the meter looks at one pixel of a NR_METER_STEP square (nr_shared.h).
//
// Precompiled: the build turns this file into nr_stats_shader.h (array nr_stats_cso).

#include "nr_common.hlsli"

// The input and gain histograms are sampled only for menu/log diagnostics.
// Avoid inlining four copies of their HDR and gain calculations in production.
#if defined(NR_SHIPPING)
#define NR_HIST_LOOP [loop]
#else
#define NR_HIST_LOOP [unroll]
#endif

// Scene meters use frame coordinates for depth and motion. stepX/Y carry
// motion scale here, so map only the model and its input by the size ratio.
uint2 MeterModelTexel(uint2 q)
{
    return Scaled() ? min((2 * q + 1) * uint2(g.modelWidth,g.modelHeight) /
                          (2 * uint2(g.width,g.height)), uint2(g.modelWidth,g.modelHeight)-1) : q;
}
#include "late_colour.hlsli"

RWTexture2D<float> gScene : register(u0); // meter resolve: the scene white point, stored as an exposure (1 / W)
RWByteAddressBuffer gStats : register(u1); // the statistics buffer, or for the meter its histogram
Texture2D<float4> gStableMotion : register(t4); // optional game motion vectors for the stability pass
Texture2D<float4> gUICoverage : register(t6);
groupshared float2 sCameraMotion;
groupshared uint sDepthHint; // packed votes in Stabilize, layer orientation in Regions

groupshared uint sHist[NR_HIST_BINS * 2];
groupshared uint sCount[NR_COUNTS];
groupshared uint sMeter[NR_METER_BINS];
// The frame-wide sums of each wave of the group, in floats, and how many waves have put theirs in: the group adds them
// up and rounds once into the buffer's fixed point (AddToGroup). 64 waves at most: 256 threads in waves of 4.
static const uint kMaxWaves = 64;
groupshared float sWave[NR_GLOBALS * kMaxWaves];
groupshared uint sWaveKey[kMaxWaves]; // each slot's wave by its first thread's index in the group
groupshared uint sWaves;

// Into the group's frame-wide sums: across the wave in floats, into the wave's own slot. The merge after the group's
// barrier adds the slots up, still in floats, and rounds once per group: rounding per wave, in v0.3.1, made the fit's
// sums of a frame of little grey mostly rounding. Every thread of the group calls it.
void AddToGroup(float global[NR_GLOBALS], uint gi)
{
    uint slot = 0;
    if (WaveIsFirstLane())
        InterlockedAdd(sWaves, 1u, slot);
    slot = WaveReadLaneFirst(slot);
    const uint key = WaveReadLaneFirst(gi);
    if (WaveIsFirstLane())
        sWaveKey[slot] = key;
    [unroll] for (uint k = 0; k < NR_GLOBALS; ++k)
    {
        const float sum = WaveActiveSum(global[k]);
        if (WaveIsFirstLane())
            sWave[k * kMaxWaves + slot] = sum;
    }
}

// A pixel's share of the white balance's first sums (nr.hlsl's CastTint): its greyness, and that times its tint and its
// own chroma. The chroma of a pixel greyness weighs is within its own +-log2 of (smallest / largest), so weight times
// chroma stays under 1 (the spread pass sums its squares and products). The cast pass sums these alone, the gain
// pass beside its own, in the same order, so the two give the same words.
void AddGrey(inout float global[NR_GLOBALS], float3 p, float3 o)
{
    const float grey = Greyness(p, o);
    if (grey > 0.0)
    {
        const float2 tint = Tint(p, o);
        const float2 c = GreyChroma(p);
        global[NR_G_GREY] += grey;
        global[NR_G_TINT_R] += grey * tint.x;
        global[NR_G_TINT_B] += grey * tint.y;
        global[NR_G_CHROMA_R] += grey * c.x;
        global[NR_G_CHROMA_B] += grey * c.y;
    }
}

// The scene white point: the frame's middle brightness, the mean log2 luminance of the middle half of its pixels (the
// 25th to the 75th percentile, which moves smoothly as a bright sky comes into view or leaves it, where a median
// would jump), is put kSceneKey below the white point. 0.2 (-2.32 EV) is where the middle half of Witcher 3's own
// finished pictures lies, measured on four in-game screenshots (-2.17 to -2.54 EV), and the
// middle of section 2's 2-3 EV. WhiteEV moves it further, as with the other sources.
static const float kSceneKey = 0.2;
static const float kSceneLow = 0.25;
static const float kSceneHigh = 0.75;
// How the white point follows the scene (Follow): the first kSceneSlackEv of any difference is not followed at all,
// and the rest at one of two speeds, 63% of it after this many seconds, 95% after three times as long. A scene that
// got brighter is followed fast enough to spare its highlights the shoulder; one that got darker slowly, so a scene
// that keeps changing (a road through trees, the sky in and out of view) holds the white point near its brightest
// rather than swinging it both ways, and the model's history sees a picture that changes seldom and smoothly. With
// one speed of 0.5 s and no slack, Forza Horizon 6's white point moved by up to 3 EV within two seconds of driving,
// and the picture breathed.
static const float kSceneBrighterSeconds = 1.0;
static const float kSceneDarkerSeconds = 4.0;
static const float kSceneSlackEv = 0.25;

// The next log2 exposure from the last and this frame's target, `seconds` later. The slack is a dead band that moves
// with the value, so it needs no memory: inside it nothing moves, and a new level is settled kSceneSlackEv short of.
float Follow(float last, float target, float seconds)
{
    const float difference = target - last;
    const float beyond = difference - clamp(difference, -kSceneSlackEv, kSceneSlackEv);
    const float time = beyond < 0.0 ? kSceneBrighterSeconds : kSceneDarkerSeconds; // a lower exposure: brighter
    return last + beyond * (1.0 - exp(-max(seconds, 0.0) / time));
}

// The pixel the meter takes of square `cell` (NR_METER_STEP a side): a different one in each square, the same every
// frame. With the same one in every square, a pattern in the frame that repeats in step with the squares would be
// metered by only a part of itself (stripes three rows high in six colours came out 0.1 EV off).
uint2 MeterPixel(uint2 cell)
{
    uint h = cell.x * 0x9E3779B1u ^ cell.y * 0x85EBCA6Bu;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    return cell * NR_METER_STEP + uint2(h % NR_METER_STEP, (h >> 8) % NR_METER_STEP);
}

uint HistBin(float value, float lowEv, float perEv, uint bins, inout uint below, inout uint above)
{
    const float at = floor((log2(value) - lowEv) * perEv);
    if (at < 0.0)
    {
        ++below;
        return 0xFFFFFFFF;
    }
    if (at >= float(bins))
    {
        ++above;
        return 0xFFFFFFFF;
    }
    return uint(at);
}

// Pure NR+ exposure stability. A single group takes the same 4096 stratified samples every frame.
// Reuse the existing shared arrays for two 128-bin histograms. Store the sums inside each bin as
// well as its population so crossing a bin boundary does not quantise the result to 1/8 EV.
void ExposureSample(uint base, float ev, uint weight)
{
    const float v = clamp(ev + 14.0, 0.0, 16.0);
    const uint bin = base + min(127u, uint(v * 8.0));
    // The largest sum is 4096 samples * 8 weight * 65536 fixed-point units, within uint32.
    InterlockedAdd(sHist[bin], weight);
    InterlockedAdd(sMeter[bin], weight * uint(v * 4096.0 + 0.5));
}

// Middle half by accumulated weight. A lamp that covers a few percent of the screen
// cannot dominate this estimate just by being hundreds of times brighter than the background.
float ExposureMiddle(uint base, float total)
{
    float before = 0.0;
    float sum = 0.0;
    [loop] for (uint i = 0; i < 128; ++i)
    {
        const float count = float(sHist[base + i]);
        const float inside = min(before + count, total * 0.75) - max(before, total * 0.25);
        if (inside > 0.0)
            sum += float(sMeter[base + i]) * (inside / count);
        before += count;
    }
    return sum / (2048.0 * total) - 14.0;
}

float2 StabilityFlow(float2 uv)
{
    const uint2 size = uint2(g.outWidth, g.outHeight);
    const uint2 pos = min(uint2(uv * size), size - 1) + uint2(g.motionBaseX, g.motionBaseY);
    return gStableMotion.Load(int3(pos, 0)).xy * float2(g.stepX, g.stepY);
}

float2 MedianFlow(float2 a, float2 b, float2 c) { return max(min(a, b), min(max(a, b), c)); }

// Estimate screen-wide translation from nine widely separated points. A common pan is not a
// moving lamp. Invalid motion contributes no directional information and never discards a sample.
float2 BackgroundFlow()
{
    float2 rows[3];
    [unroll] for (uint y = 0; y < 3; ++y)
    {
        float2 v[3];
        [unroll] for (uint x = 0; x < 3; ++x)
        {
            const float2 m = StabilityFlow((float2(x, y) + 0.5) / 3.0);
            v[x] = all(isfinite(m)) && all(abs(m) <= 1.0) ? m : 0.0;
        }
        rows[y] = MedianFlow(v[0], v[1], v[2]);
    }
    return MedianFlow(rows[0], rows[1], rows[2]);
}

uint ExposureWeight(uint2 q)
{
    const float2 uv = (float2(q) + 0.5) / float2(g.width, g.height);
    if ((g.flags & NR_FLAG_STABLE_MOTION) != 0)
    {
        const float2 v = StabilityFlow(uv);
        if (all(isfinite(v)) && all(abs(v) <= 1.0))
        {
            const float dt = g.seconds > 0.0 ? max(g.seconds, 1.0 / 240.0) : 1.0 / 40.0;
            const float speed = length(v - sCameraMotion) / dt;
            return 8u - uint(7.0 * smoothstep(0.12, 0.90, speed) + 0.5);
        }
    }
    return 8;
}

// Estimate the broad NR gain, measured relative to the SAME frame of the game. The tent
// footprint overlaps adjacent cells. Keep the mass as well as the sum so sky, letterbox
// bars and sparse cells do not pull interpolated lighting towards an arbitrary exposure.
groupshared float2 sLightTotals[256];

void LightField(uint2 cell, uint gi)
{
    const float2 dimensions = float2(g.lightCols, g.lightRows);
    const float correction = asfloat(gStats.Load(NR_TONE_CORRECTION));
    float2 total = 0.0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        const uint n = gi + 256 * i;
        const uint2 stratum = uint2(n & 31, n >> 5);
        const float2 sub = (float2(MeterPixel(stratum)) + 0.5) / (32 * NR_METER_STEP);
        const float2 offset = 2.0 * sub - 1.0;
        const float2 uv = (float2(cell) + 0.5 + offset) / dimensions;
        if (any(uv < 0.0) || any(uv >= 1.0))
            continue;
        const uint2 q = min(uint2(uv * float2(g.width, g.height)), uint2(g.width, g.height) - 1);
        if (g.flags & NR_FLAG_STABLE_DEPTH)
        {
            if (SkyAtPixel(q))
                continue;
        }
        if ((g.flags & NR_FLAG_UI_NATIVE) && DisplayCoverage(gUICoverage.Load(int3(q,0))) > 0.001) continue;
        const uint2 m = MeterModelTexel(q);
        const float3 p = gProxy.Load(int3(m, 0)).rgb;
        const float3 o = gModel.Load(int3(m, 0)).rgb;
        if (!all(isfinite(p)) || !all(isfinite(o)))
            continue;
        const float3 source = ProxyLinear(p);
        const float yp = dot(source, kLuma), yo = dot(ProxyLinear(o), kLuma);
        if (min(yp, yo) <= 1.0e-6)
            continue;
        // Weights depend on input alone. An NR pulse must not change the population.
        const float2 tent = 1.0 - abs(offset);
        const float weight = tent.x * tent.y * smoothstep(0.000015, 0.0002, yp)
                             * (1.0 - smoothstep(0.30, 0.65, Max3(source)));
        const float change = SurfaceDelta(log2(yp), log2(yo) - log2(yp), correction);
        total += weight * float2(clamp(change, -3.0, 3.0), 1.0);
    }
    sLightTotals[gi] = total;
    [unroll] for (uint stride = 128; stride > 0; stride >>= 1)
    {
        GroupMemoryBarrierWithGroupSync();
        if (gi < stride)
            sLightTotals[gi] += sLightTotals[gi + stride];
    }
    if (gi == 0)
        gStats.Store2(LightAddress(cell), asuint(sLightTotals[0] / 256.0));
}

// A regularized line fit in stops. Quantized moments allow the whole group to reduce
// reproducibly. The largest possible sum is 4096 * 64 * (4 + 3) * 1024, within uint32.
void AddLightingSample(inout uint4 moments, inout uint square, float position, float delta)
{
    const uint t = uint(position * 64.0 + 0.5);
    const uint gain = uint((clamp(delta, -3.0, 3.0) + 4.0) * 1024.0 + 0.5);
    moments += uint4(1, t, gain, t * gain);
    square += t * t;
}

float4 LightingFit(uint start, float regularization, float limit)
{
    const float n = max(1.0, float(sCount[start]));
    const float t = float(sCount[start + 1]) / (64.0 * n);
    const float gain = float(sCount[start + 2]) / (1024.0 * n) - 4.0;
    const float crossMoment = float(sCount[start + 3]) / (65536.0 * n) - t * (gain + 4.0);
    const float variance = max(0.0, float(sCount[start + 4]) / (4096.0 * n) - t * t);
    return float4(t, gain, variance, clamp(crossMoment / (variance + regularization), -limit, limit));
}

// The mean lighting can remain steady while shadows and highlights pulse in opposite
// directions. Follow only the slope, leaving the game's exposure and steady NR contrast
// intact. A flat wall, a change of scene or missing frames invalidate the estimate.
void SurfaceHistory()
{
    const float4 fit = LightingFit(11, 0.001, 4.0);
    float trend = fit.w, base = fit.w, correction = 0.0;
    if (sCount[11] >= 128 && fit.z > 0.001 && g.seconds > 0.0)
    {
        const uint4 history = gStats.Load4(NR_TONE_CORRECTION);
        const float4 old = asfloat(gStats.Load4(NR_TONE_FILTER));
        if (history.w == g.frame - 1 && history.z >= 128 && all(isfinite(old)) &&
            old.w > 0.001 && abs(fit.x - old.z) < 0.16 && min(fit.z, old.w) * 3.0 > max(fit.z, old.w))
        {
            trend = lerp(fit.w, old.x, exp(-g.seconds / 0.075));
            base = lerp(trend, old.y, exp(-g.seconds / 0.44));
            correction = clamp(base - fit.w, -2.5, 2.5) * smoothstep(0.001, 0.008, fit.z);
        }
    }
    gStats.Store4(NR_TONE_FILTER, asuint(float4(trend, base, fit.x, fit.z)));
    gStats.Store4(NR_TONE_CORRECTION, uint4(asuint(correction), asuint(g.nrContrast), sCount[11], g.frame));
}

// Track short-term fluctuations at render cadence. The periodic log samples this history
// asynchronously. These are input and raw NR measurements, before correction.
void SkyHistory(float logWhite)
{
    float2 now = 0.0;
    float2 step = 0.0;
    bool continuous = false;
    if (sCount[3] >= 32)
    {
        const float2 ev = float2(sCount[4], sCount[5]) / (4096.0 * float(sCount[3]));
        now = float2(logWhite - ev.x, ev.x - ev.y);
        if (g.seconds > 0.0)
        {
            const uint4 a = gStats.Load4(NR_SKY_OFFSET);
            const uint4 b = gStats.Load4(NR_SKY_OFFSET + 16);
            if (a.x == g.frame - 1 && a.x == b.w && a.z >= 32)
            {
                const float2 previous = float2(asfloat(a.w), asfloat(b.x));
                step = lerp(abs(now - previous), asfloat(b.yz), exp(-g.seconds / 0.75));
                // A large change in view or input discards the old sky. Never carry the
                // outdoor adjustment into a new view through a tiny window.
                continuous = abs(now.x - previous.x) < 1.5 &&
                             min(a.y, sCount[2]) * 2 >= max(a.y, sCount[2]);
            }
        }
    }
    // Fit the NR gain as a function of the input sky brightness. A single gain cannot handle
    // dim clouds and a bright horizon pulsing by different amounts. Only two coefficients
    // have a history. The current frame supplies all spatial detail and all chromaticity.
    float2 trend = 0.0, base = 0.0, correction = 0.0;
    const float n = float(sCount[6]);
    if (n >= 8.0)
    {
        const float4 fit = LightingFit(6, 0.0025, 2.5);
        const float2 measured = fit.y + fit.w * (float2(0.0, 1.0) - fit.x);
        trend = base = measured;
        if (continuous)
        {
            const uint4 history = gStats.Load4(NR_SKY_CORRECTION);
            const float4 old = asfloat(gStats.Load4(NR_SKY_FILTER));
            if (history.w == g.frame - 1 && history.z >= 32 && all(isfinite(old)))
            {
                trend = lerp(measured, old.xy, exp(-g.seconds / 0.075));
                base = lerp(trend, old.zw, exp(-g.seconds / 0.44));
                correction = clamp(base - measured, -1.5, 1.5) * smoothstep(8.0, 48.0, n);
            }
        }
    }
    gStats.Store4(NR_SKY_FILTER, asuint(float4(trend, base)));
    gStats.Store4(NR_SKY_CORRECTION, uint4(asuint(correction), sCount[6], g.frame));
    gStats.Store4(NR_SKY_OFFSET, uint4(g.frame, sCount[2], sCount[3], asuint(now.x)));
    gStats.Store4(NR_SKY_OFFSET + 16, uint4(asuint(now.y), asuint(step), g.frame));
}

void Stabilize(uint gi)
{
    sHist[gi] = 0;
    sMeter[gi] = 0;
    if (gi < NR_COUNTS)
        sCount[gi] = 0;
    if (gi == 0)
    {
        sDepthHint = 0;
        sCameraMotion = 0.0;
        if ((g.flags & NR_FLAG_STABLE_MOTION) != 0)
            sCameraMotion = BackgroundFlow();
    }
    GroupMemoryBarrierWithGroupSync();
    uint valid = 0, mass = 0, skyPixels = 0, skyValid = 0;
    uint depthVotes = 0;
    uint2 skySum = 0;
    uint4 moments = 0;
    uint square = 0;
    uint4 surfaces = 0;
    uint surfaceSquare = 0;
    [loop] for (uint i = gi; i < NR_STABLE_SAMPLES; i += 256)
    {
        const uint2 cell = uint2(i & 63, i >> 6);
        const uint2 q = (2 * MeterPixel(cell) + 1) * uint2(g.width, g.height) / (128 * NR_METER_STEP);
        bool sky = false;
        if (g.flags & NR_FLAG_STABLE_DEPTH)
        {
            if (g.flags & NR_FLAG_RELATIVE_DEPTH)
            {
                const float z = SurfaceDepthAt(q);
                // The 4096 samples fit two 16-bit counts in one atomic sum.
                // Ignore clears: an all-black sky or a missing depth write must
                // not decide how to distribute the layers on real surfaces.
                if (z > 1e-6 && z < 1.0 - 1e-6)
                    depthVotes += z < 0.1 ? 65536u : z > 0.9 ? 1u : 0u;
            }
            else
                sky = SkyAtPixel(q);
        }
        if (sky)
            ++skyPixels;
        else if (kComparison && (g.flags & NR_FLAG_GAME_LIGHT) && g.nrContrast == 0.0)
            continue;
        if ((g.flags & NR_FLAG_UI_NATIVE) && DisplayCoverage(gUICoverage.Load(int3(q,0))) > 0.001) continue;
        const uint2 m = MeterModelTexel(q);
        const float3 p = gProxy.Load(int3(m, 0)).rgb;
        const float3 o = gModel.Load(int3(m, 0)).rgb;
        if (!all(isfinite(p)) || !all(isfinite(o)))
            continue;
        const float3 inLight = ProxyLinear(p), outLight = ProxyLinear(o);
        const float yp = dot(inLight, kLuma);
        const float yo = dot(outLight, kLuma);
        if (min(yp, yo) < 1.0 / 65536.0)
            continue;
        const float source = log2(yp);
        const float output = log2(yo);
        if (sky)
        {
            ++skyValid;
            skySum += uint2(max(-float2(source, output), 0.0) * 4096.0 + 0.5);
            if ((g.flags & NR_FLAG_NR_SKY) && Max3(inLight) < 0.98)
            {
                AddLightingSample(moments, square, SkyBand(yp), SkyDeltaEV(inLight, outLight, yp, yo));
            }
            // The independently treated sky must never drive compensation on the ground.
            if (!kComparison || (g.flags & (NR_FLAG_STABLE_SCENE | NR_FLAG_GAME_LIGHT)))
                continue;
        }
        if (kComparison && (g.flags & NR_FLAG_GAME_LIGHT))
        {
            if (Max3(inLight) < 0.50 && yp > 0.0002)
                AddLightingSample(surfaces, surfaceSquare, SurfaceBand(source), output - source);
            continue;
        }
        // Keep a flickering lamp out even when it dips just below clipping.
        if (Max3(p) >= 0.85 || Max3(o) >= 0.85)
            continue;
        const uint weight = sky ? 1u : ExposureWeight(q);
        ExposureSample(0, source, weight);
        ExposureSample(128, clamp(output - source, -2.0, 2.0), weight);
        mass += weight;
        ++valid;
    }
    if (depthVotes)
        InterlockedAdd(sDepthHint, depthVotes);
    InterlockedAdd(sCount[0], valid);
    InterlockedAdd(sCount[1], mass);
    InterlockedAdd(sCount[2], skyPixels);
    InterlockedAdd(sCount[3], skyValid);
    InterlockedAdd(sCount[4], skySum.x);
    InterlockedAdd(sCount[5], skySum.y);
    InterlockedAdd(sCount[6], moments.x);
    InterlockedAdd(sCount[7], moments.y);
    InterlockedAdd(sCount[8], moments.z);
    InterlockedAdd(sCount[9], moments.w);
    InterlockedAdd(sCount[10], square);
    if (kComparison)
    {
        InterlockedAdd(sCount[11], surfaces.x);
        InterlockedAdd(sCount[12], surfaces.y);
        InterlockedAdd(sCount[13], surfaces.z);
        InterlockedAdd(sCount[14], surfaces.w);
        InterlockedAdd(sCount[15], surfaceSquare);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0)
        return;
    const float logWhite = (g.flags & NR_FLAG_LINEAR_HDR) ? log2(WhitePoint()) : 0.0;
    SkyHistory(logWhite);
    // nr_dx12 always pairs STABILIZE with STABLE_SCENE.
    if (!kComparison || (g.flags & NR_FLAG_STABLE_SCENE))
    {
        // A thin ridge can still have a useful history when almost the entire view is sky.
        gStats.Store4(NR_REGION_GLOBAL, uint4(0, 0, g.seconds > 0.0 ? 0u : 1u, g.frame));
        gStats.Store4(NR_REGION_DIAG, 0u);
        gStats.Store4(NR_LAYER_DIAG, 0u);
        uint hint = 0;
        if (g.flags & NR_FLAG_RELATIVE_DEPTH)
        {
            const uint high = sDepthHint & 65535u, low = sDepthHint >> 16;
            // Require substantial coverage and a clear majority to change
            // sides. Retain an existing choice with weaker evidence, but
            // never across a gap, reset or a screen full of invalid samples.
            const uint2 last = gStats.Load2(NR_DEPTH_HINT);
            const uint previousHint = (g.seconds > 0.0 && last.y == g.frame - 1) ? last.x : 0;
            if (high >= NR_STABLE_SAMPLES / 4 && high > 3 * low)
                hint = 1;
            else if (low >= NR_STABLE_SAMPLES / 4 && low > 3 * high)
                hint = 2;
            else if (max(high, low) >= NR_STABLE_SAMPLES / 16 &&
                     ((previousHint == 1 && high > low) || (previousHint == 2 && low > high)))
                hint = previousHint;
        }
        gStats.Store4(NR_TONE_FILTER, uint4(asuint(sCameraMotion), hint, g.frame));
    }
    else
        SurfaceHistory();
    if (sCount[0] < 256)
    {
        gStats.Store4(0, uint4(asuint(1.0), 0, 0, 0));
        return;
    }
    const float2 measured = float2(ExposureMiddle(0, float(sCount[1])), ExposureMiddle(128, float(sCount[1])));
    // Changes to input light are evidence for a cut, never an exposure compensation.
    // Applying them globally made an unchanged distant wall pulse with a moving lantern.
    const uint4 h = gStats.Load4(0);
    const float4 previous = asfloat(gStats.Load4(16));
    const bool validHistory = g.seconds > 0.0 && h.w != 0 && h.w == g.frame - 1 && all(isfinite(previous));
    const float delta = validHistory ? measured.x - previous.z : 0.0;
    const float whiteStep = validHistory ? logWhite - previous.w : 0.0;
    const bool cut = abs(delta) >= 1.5 && abs(delta + whiteStep) >= 1.5;
    if (!kComparison || (g.flags & NR_FLAG_STABLE_SCENE))
    {
        gStats.Store4(NR_REGION_GLOBAL, uint4(asuint(whiteStep), asuint(delta),
                      (cut || g.seconds <= 0.0) ? 1u : 0u, g.frame));
        gStats.Store4(0, uint4(asuint(1.0), 0u, 0u, g.frame));
        gStats.Store4(16, asuint(float4(0.0, 0.0, measured.x, logWhite)));
        return;
    }
    // Frame-wide NR-only reference used by the shader comparison harness.
    float trend = measured.y, baseline = measured.y;
    if (validHistory && !cut && isfinite(asfloat(h.z)))
    {
        trend = lerp(measured.y, previous.y, exp(-g.seconds / 0.10));
        baseline = lerp(trend, asfloat(h.z), exp(-g.seconds / 0.50));
    }
    const float gain = exp2(clamp(baseline - measured.y, -1.0, 1.0));
    gStats.Store4(0, uint4(asuint(gain), 0u, asuint(baseline), g.frame));
    gStats.Store4(16, asuint(float4(0.0, trend, measured.x, logWhite)));
}

// Fit the NR change in stops against the ORIGINAL input light. The intercept describes a
// region-wide flash and the slope describes shadows and highlights pulsing in opposite directions.
// Nothing here removes the fitted lighting itself. Only the short-lived error is applied.
// Integer moments are reproducible regardless of the order of the waves. The largest
// possible sum (1024 samples * 16^2 * 4096) is below signed 32-bit capacity.
groupshared int sDepthMoments[NR_DEPTH_LAYERS * 8];
groupshared uint4 sDepthCounts[NR_DEPTH_LAYERS];
static const float4 kRegionA = float4(65536.0, 8192.0, 65536.0, 4096.0);
static const float4 kRegionB = float4(8192.0, 8192.0, 65536.0, 65536.0);

void AddLayer(uint layer, float weight, float4 a, float4 b)
{
    if (weight < 0.0001)
        return;
    const int4 first = int4(round(a * (weight * kRegionA)));
    const int4 second = int4(round(b * (weight * kRegionB)));
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        InterlockedAdd(sDepthMoments[layer * 8 + i], first[i]);
        InterlockedAdd(sDepthMoments[layer * 8 + 4 + i], second[i]);
    }
}

float2 RegionFlow(float2 center, float2 grid)
{
    if (!(g.flags & NR_FLAG_STABLE_MOTION))
        return 0.0;
    // A lamp crossing the centre must not drag the history of an entire wall along with it.
    const float2 dx = float2(0.30 / grid.x, 0.0);
    const float2 dy = float2(0.0, 0.30 / grid.y);
    const float2 mid = StabilityFlow(center);
    const float2 a = MedianFlow(mid, StabilityFlow(center - dx), StabilityFlow(center + dx));
    const float2 b = MedianFlow(mid, StabilityFlow(center - dy), StabilityFlow(center + dy));
    const float2 v = MedianFlow(a, b, sCameraMotion);
    return all(isfinite(v)) ? v : float2(2, 2);
}

// Bilinear reprojection repeatedly flattens a smooth gradient during a pan. Estimate its
// curvature from last frame's measurements, never from the smoothed values. Apply the same
// bounded offset to all three levels so an existing temporal error is not filtered twice.
float2 RegionCurvature(uint2 at, uint layer, uint2 axis, float fraction, uint tag, float2 measured)
{
    if (fraction <= 0.001 || any(at < axis) || any(at + axis >= uint2(g.lightCols, g.lightRows)))
        return 0.0;
    const uint l = RegionHistory(at - axis, layer, g.frame - 1);
    const uint r = RegionHistory(at + axis, layer, g.frame - 1);
    const uint2 expected = uint2(g.frame - 1, tag);
    if (any(gStats.Load2(l) != expected) || any(gStats.Load2(r) != expected))
        return 0.0;
    const float2 second = 2.0 * measured - asfloat(gStats.Load2(l + 64)) - asfloat(gStats.Load2(r + 64));
    return 0.5 * fraction * (1.0 - fraction) * clamp(second, -0.65, 0.65);
}

// All history reads use the opposite bank. Compare input luminance, spread, depth, chroma and
// sample coverage before accepting a previous region. A disocclusion starts on this frame's NR.
uint4 UpdateRegion(uint2 cell, uint layer, float4 a, float4 b)
{
    const uint address = RegionHistory(cell, layer, g.frame);
    const float coverage = a.x / 256.0;
    if (coverage < 0.009)
    {
        gStats.Store4(address, 0u);
        gStats.Store4(RegionOutput(cell, layer), 0u);
        return 0u;
    }
    b /= a.x;
    a /= a.x;
    const float variance = max(a.w - a.y * a.y, 0.0);
    const float spread = sqrt(variance);
    const float slope = clamp((b.x - a.y * a.z) / (variance + 0.010), -0.85, 0.85)
                        * smoothstep(0.006, 0.045, variance);
    const float2 now = float2(a.z, slope);
    const float gainSpread = sqrt(max(b.w - a.z * a.z, 0.0));
    float historicSpread = 0.0;
    const uint2 size = uint2(g.lightCols, g.lightRows);
    const float2 grid = float2(size);
    const float2 center = (float2(cell) + 0.5) / grid;
    const float2 motion = RegionFlow(center, grid);
    const float2 uv = center + motion;
    const uint tag = sDepthHint | (g.flags & (NR_FLAG_STABLE_DEPTH | NR_FLAG_STABLE_MOTION | NR_FLAG_DEPTH_INVERTED | NR_DEPTH_NO_SKY));
    const uint4 global = gStats.Load4(NR_REGION_GLOBAL);
    float mass = 0.0;
    float2 last = 0.0;
    float4 filter = 0.0, path = 0.0;
    const float motionCells = length(motion * grid);
    if (global.z == 0 && global.w == g.frame && g.seconds > 0.0 && g.seconds <= 0.20 &&
        motionCells < 1.5 && all(uv >= 0.0) && all(uv <= 1.0))
    {
        const float2 p = clamp(uv * grid - 0.5, 0.0, grid - 1.0);
        const uint2 origin = uint2(p);
        const float2 f = frac(p);
        [unroll] for (uint j = 0; j < 4; ++j)
        {
            const uint2 d = uint2(j & 1u, j >> 1);
            const float2 w = lerp(1.0 - f, f, float2(d));
            const uint2 neighbor = min(origin + d, size - 1);
            const uint prev = RegionHistory(neighbor, layer, g.frame - 1);
            const uint4 meta = gStats.Load4(prev);
            if (w.x * w.y < 0.0001 || meta.x != g.frame - 1 || meta.y != tag)
                continue;
            const float4 source = asfloat(gStats.Load4(prev + 16));
            const float4 signal = asfloat(gStats.Load4(prev + 32));
            const float4 memory = asfloat(gStats.Load4(prev + 48));
            float4 distance = abs(source - float4(a.y, spread, b.y, b.z));
            // Changes to the game exposure texture shift the proxy even on a fixed surface.
            distance.x = min(distance.x, abs(a.y - source.x + asfloat(global.x)));
            const float4 match = 1.0 - smoothstep(float4(0.10, 0.10, 0.18, 0.06),
                                                float4(0.62, 0.55, 0.95, 0.32), distance);
            const float prior = asfloat(meta.z);
            const float support = smoothstep(0.35, 0.80, min(prior, coverage) / max(prior, coverage));
            const float weight = w.x * w.y * match.x * match.y * match.z * match.w * support;
            mass += weight;
            const float3 oldGain = asfloat(gStats.Load3(prev + 64));
            historicSpread += weight * oldGain.z;
            const float2 measured = oldGain.xy;
            const float2 offset = RegionCurvature(neighbor, layer, uint2(1, 0), f.x, tag, measured) +
                                  RegionCurvature(neighbor, layer, uint2(0, 1), f.y, tag, measured);
            last += weight * (measured + offset);
            filter += weight * (signal + offset.xyxy);
            path += weight * memory;
        }
    }
    float2 fast = now, base = now, travel = 0.0, drift = 0.0, correction = 0.0;
    const bool tracked = mass > 0.18;
    float referenceSpread = gainSpread;
    if (tracked)
    {
        last /= mass;
        filter /= mass;
        path /= mass;
        const float2 step = now - last;
        const float memory = exp(-g.seconds / 0.22);
        travel = path.xy * memory + abs(step);
        drift = path.zw * memory + step;
        // Travel minus net displacement is zero for a monotone ramp, large for repeated
        // reversals. Reject a sharp first impulse, then release a sustained change quickly.
        const float2 scale = float2(1.0, clamp(spread, 0.35, 2.0));
        const float2 reversal = smoothstep(0.015, 0.080, (travel - abs(drift)) * scale);
        fast = lerp(now, filter.xy, exp(-g.seconds / 0.060));
        base = lerp(fast, filter.zw, exp(-g.seconds / 0.38));
        const float2 onset = smoothstep(0.020, 0.11, abs(now - fast) * scale);
        const float confidence = smoothstep(0.18, 0.80, mass) * (1.0 - smoothstep(0.45, 1.50, motionCells));
        correction = (base - now) * max(reversal, onset) * confidence;
        correction *= smoothstep(0.002, 0.010, abs(correction) * scale);
        correction.y *= smoothstep(0.006, 0.045, variance);
        // A lamp can change the regression slope by changing ONLY the independent variable
        // (the input). Require a change in the spread of the actual NR gains as well.
        referenceSpread = lerp(gainSpread, historicSpread / mass, exp(-g.seconds / 0.38));
        const float limit = 2.0 * max(0.0, abs(referenceSpread - gainSpread) - 0.002) / max(0.12, spread);
        correction.y = clamp(correction.y, -limit, limit);
    }
    gStats.Store4(address, uint4(g.frame, tag, asuint(coverage), 0u));
    gStats.Store4(address + 16, asuint(float4(a.y, spread, b.y, b.z)));
    gStats.Store4(address + 32, asuint(float4(fast, base)));
    gStats.Store4(address + 48, asuint(float4(travel, drift)));
    gStats.Store4(address + 64, asuint(float4(now, referenceSpread, 0.0)));
    const float confidence = smoothstep(0.009, 0.065, coverage);
    gStats.Store4(RegionOutput(cell, layer), asuint(float4(correction, a.y, confidence)));
    const float amount = abs(correction.x) + abs(correction.y) * min(spread, 2.0);
    return uint4(1u, tracked ? 1u : 0u, amount >= 0.01 ? 1u : 0u, uint(min(1.0, amount) * 4096.0 + 0.5));
}

void Regions(uint2 cell, uint gi)
{
    if (gi == 0)
    {
        sCameraMotion = asfloat(gStats.Load2(NR_TONE_FILTER));
        sDepthHint = (g.flags & NR_FLAG_RELATIVE_DEPTH) ? gStats.Load(NR_DEPTH_HINT) : 0;
    }
    if (gi < NR_DEPTH_LAYERS * 8)
        sDepthMoments[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    [loop] for (uint i = gi; i < 1024; i += 256)
    {
        const uint2 stratum = uint2(i & 31u, i >> 5);
        const float2 sub = (float2(MeterPixel(stratum)) + 0.5) / (32 * NR_METER_STEP);
        const float2 offset = 2.0 * sub - 1.0;
        const float2 uv = (float2(cell) + 0.5 + offset) / float2(g.lightCols, g.lightRows);
        if (any(uv < 0.0) || any(uv >= 1.0))
            continue;
        const uint2 q = uint2(uv * float2(g.width, g.height));
        float depth = 0.0;
        if (g.flags & NR_FLAG_STABLE_DEPTH)
        {
            const uint2 size = uint2(g.guideWidth, g.guideHeight);
            const uint2 z = min((2 * q + 1) * size / (2 * uint2(g.width, g.height)), size - 1);
            const float d = gFrame.Load(int3(z + uint2(g.depthBaseX, g.depthBaseY), 0)).x;
            if (!isfinite(d) || IsSky(d))
                continue;
            depth = SurfaceLogDepth(d, sDepthHint);
        }
        if ((g.flags & NR_FLAG_UI_NATIVE) && DisplayCoverage(gUICoverage.Load(int3(q,0))) > 0.001) continue;
        const uint2 m = MeterModelTexel(q);
        const float3 p = gProxy.Load(int3(m, 0)).rgb;
        const float3 o = gModel.Load(int3(m, 0)).rgb;
        if (!all(isfinite(p)) || !all(isfinite(o)))
            continue;
        const float3 input = ProxyLinear(p), output = ProxyLinear(o);
        const float yp = dot(input, kLuma), yo = dot(output, kLuma);
        if (min(yp, yo) < 1.0 / 65536.0 || Max3(input) > 0.80 || Max3(output) > 0.92)
            continue;
        const float x = log2(yp);
        const float gain = clamp(log2(yo) - x, -3.0, 3.0);
        const float2 tent = 1.0 - abs(offset);
        const float w = tent.x * tent.y * (float(ExposureWeight(q)) / 8.0) *
                        smoothstep(-16.0, -12.0, x) * (1.0 - smoothstep(0.48, 0.80, Max3(input)));
        const float4 a = float4(1.0, x, gain, x * x);
        const float4 b = float4(x * gain, depth, (input.r - input.b) / Max3(input), gain * gain);
        const float band = DepthLayer(depth);
        const uint lower = uint(band);
        AddLayer(lower, w * (1.0 - frac(band)), a, b);
        if (lower + 1 < NR_DEPTH_LAYERS)
            AddLayer(lower + 1, w * frac(band), a, b);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < NR_DEPTH_LAYERS)
    {
        float4 a, b;
        [unroll] for (uint j = 0; j < 4; ++j)
        {
            a[j] = float(sDepthMoments[gi * 8 + j]) / kRegionA[j];
            b[j] = float(sDepthMoments[gi * 8 + 4 + j]) / kRegionB[j];
        }
        sDepthCounts[gi] = UpdateRegion(cell, gi, a, b);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        uint3 counts = 0;
        uint peak = 0;
        [unroll] for (uint k = 0; k < NR_DEPTH_LAYERS; ++k)
        {
            counts += sDepthCounts[k].xyz;
            peak = max(peak, sDepthCounts[k].w);
        }
        [unroll] for (uint n = 0; n < 3; ++n)
        {
            gStats.InterlockedAdd(NR_REGION_DIAG + n * 4, min(counts[n], 1u));
            gStats.InterlockedAdd(NR_LAYER_DIAG + n * 4, counts[n]);
        }
        gStats.InterlockedMax(NR_REGION_DIAG + 12, peak);
        if (counts.x >= 3)
            gStats.InterlockedAdd(NR_LAYER_DIAG + 12, 1u);
    }
}

// Four trimmed quantiles in log luminance. Integrate over ranks to keep
// bright pinpoints, black borders and isolated sparks from moving the curve.
float4 RangeKnots(uint start, float total)
{
    const float4 a = float4(0.010, 0.45, 0.875, 0.990);
    const float4 b = float4(0.035, 0.55, 0.925, 0.998);
    float4 sum = 0;
    float past = 0;
    [loop] for (uint i = 0; i < NR_HIST_BINS; ++i)
    {
        const float next = past + sHist[start + i];
        const float4 w = max(0.0, min(b * total, next) - max(a * total, past));
        sum += w * (NR_HIST_EV_MIN + (i + 0.5) / NR_HIST_PER_EV);
        past = next;
    }
    return sum / ((b - a) * total);
}

void ResolveRange(uint gi)
{
    for (uint i = gi; i < NR_HIST_BINS * 2; i += 256) sHist[i] = 0;
    if (gi == 0) sCount[0] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint2 grid = uint2(NrRangeCols(g.width), NrRangeRows(g.height));
    const uint count = 2 * grid.x * grid.y;
    uint usable = 0;
    [loop] for (uint j = gi; j < count; j += 256)
    {
        const float2 pair = asfloat(gStats.Load2(NR_STABILITY_BYTES + NR_RANGE_HEADER + j * 8));
        if (!all(isfinite(pair))) continue;
        const uint2 k = uint2(clamp(floor((pair - NR_HIST_EV_MIN) * NR_HIST_PER_EV), 0, NR_HIST_BINS - 1));
        InterlockedAdd(sHist[k.x], 1u);
        InterlockedAdd(sHist[NR_HIST_BINS + k.y], 1u);
        ++usable;
    }
    InterlockedAdd(sCount[0], usable);
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0) return;
    const uint n = sCount[0];
    const uint4 stamp = gStats.Load4(NR_STABILITY_BYTES);
    const uint4 prior = gStats.Load4(NR_RANGE_OFFSET);
    if (n < max(256u, count / 3) || any(stamp.xyz != uint3(g.frame, grid)))
    {
        gStats.Store4(NR_RANGE_OFFSET, 0u);
        return;
    }
    const float4 ref = RangeKnots(0, float(n));
    const float4 nr = RangeKnots(NR_HIST_BINS, float(n));
    if (min(nr.w - nr.x, ref.w - ref.x) < 1.0)
    {
        gStats.Store4(NR_RANGE_OFFSET, 0u);
        return;
    }
    // Match ends more strongly than midtones. Never turn a tiny histogram
    // difference into continuously varying exposure on otherwise static frames.
    const float4 delta = ref - nr;
    float4 bias = clamp(delta * smoothstep(0.035, 0.14, abs(delta)) *
                       float4(0.85, 0.18, 0.74, 0.90), -0.95, 0.95);
    // A small emitter must not set the adaptation of the whole image.
    // Use the game's trimmed upper tail, bounded in working-white units.
    const bool hdr = (g.flags & NR_FLAG_LINEAR_HDR) != 0;
    float tail = clamp(exp2(ref.w), hdr ? 1.0 : 0.72, hdr ? 2.0 : 0.82);
    const uint4 scene = gStats.Load4(NR_REGION_GLOBAL);
    if (prior.x == g.frame - 1 && prior.y == g.flags && g.seconds > 0 && g.seconds <= 0.2 &&
        scene.w == g.frame && !scene.z)
    {
        const float4 old = asfloat(gStats.Load4(NR_RANGE_OFFSET + 32));
        const float4 oldKnots = asfloat(gStats.Load4(NR_RANGE_OFFSET + 16));
        if (prior.w == 1u && all(isfinite(old)) && all(abs(old) <= 1.0) && all(abs(nr - oldKnots) < 1.25))
        {
            const float retain = exp(-g.seconds / 0.22);
            bias = lerp(bias, old, retain);
            const float lastTail = asfloat(prior.z);
            if (lastTail >= 0.72 && lastTail <= 2.0) tail = lerp(tail, lastTail, retain);
        }
    }
    // Bounded correction differences preserve ordering even if adjacent
    // percentiles coincide. Smoothstep's maximum derivative is 1.5.
    const float3 limit = max(0, nr.yzw - nr.xyz) * 0.40;
    bias.x = clamp(bias.x, bias.y - limit.x, bias.y + limit.x);
    bias.z = clamp(bias.z, bias.y - limit.y, bias.y + limit.y);
    bias.w = clamp(bias.w, bias.z - limit.z, bias.z + limit.z);
    gStats.Store4(NR_RANGE_OFFSET + 16, asuint(nr));
    gStats.Store4(NR_RANGE_OFFSET + 32, asuint(bias));
    gStats.Store4(NR_RANGE_OFFSET, uint4(g.frame, g.flags, asuint(tail), 1u));
}

// One group, once before encode. Work in scene units so pre-exposure
// changes rescale the curve exactly, without dragging history behind them.
// Only the game's image is metered. Small emitters never set the peak.
void FitInput(uint gi)
{
    for (uint i = gi; i < NR_METER_BINS; i += 256) sMeter[i] = 0;
    if (gi == 0) sCount[0] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint valid = 0;
    [loop] for (uint j = gi; j < NR_STABLE_SAMPLES; j += 256)
    {
        const uint2 cell = uint2(j & 63, j >> 6);
        const uint2 q = (2 * MeterPixel(cell) + 1) * uint2(g.width, g.height) / (128 * NR_METER_STEP);
        const float3 c = gFrame.Load(int3(q + uint2(g.baseX,g.baseY),0)).rgb;
        const float peak = Max3(c);
        if (peak > 0 && all(isfinite(c)))
        {
            const float ev = log2(peak / g.whiteScale);
            const uint bin = uint(clamp(floor((ev - NR_METER_EV_MIN) * NR_METER_PER_EV), 0, NR_METER_BINS - 1));
            InterlockedAdd(sMeter[bin], 1u);
            ++valid;
        }
    }
    InterlockedAdd(sCount[0], valid);
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0) return;

    // Trimmed bands keep a single histogram bin crossing a percentile
    // from changing the full-screen curve abruptly.
    const float n = max(1.0, float(sCount[0]));
    const float3 lo = n * float3(0.40, 0.86, 0.965);
    const float3 hi = n * float3(0.60, 0.94, 0.992);
    float3 sum = 0;
    float past = 0;
    [loop] for (uint k = 0; k < NR_METER_BINS; ++k)
    {
        const float next = past + sMeter[k];
        sum += max(0.0, min(hi, next) - max(lo, past)) * (NR_METER_EV_MIN + (k + 0.5) / NR_METER_PER_EV);
        past = next;
    }
    const float3 levels = sum / (hi - lo);
    const bool enough = sCount[0] >= NR_STABLE_SAMPLES / 8;
    const float raw = (g.flags & NR_FLAG_EXPOSURE) ? gExposure.Load(int3(0,0,0)).x : 0;
    const bool game = raw > 1e-8 && raw < 1e8;
    const float old = gScene[uint2(4,0)];
    const float knee = gScene[uint2(1,0)];
    const float2 previous = float2(gScene[uint2(5,0)], gScene[uint2(6,0)]);
    // The meter carries scene statistics, not reprojected image pixels.
    // A single slow consecutive frame is not a cut. Dropping the reference
    // here let a sky reveal spend all three stops of headroom in one frame.
    // Keep explicit resets, continuity, the content cut and the normal
    // rate-limited update below, even when a frame stalled.
    const bool history = !(g.flags & NR_FLAG_SCENE_RESET) && g.seconds > 0 &&
                         gScene[uint2(7,0)] == float((g.frame-1u) & 0xffffffu) &&
                         abs(old) <= 24.0 && knee >= 0.5 && knee <= 0.95;
    const float2 shift = levels.xy - previous;
    const bool cut = enough && abs(shift.x) > 2.0 && abs(shift.y) > 1.5 && shift.x * shift.y > 0.0;
    const bool follow = history && !cut;
    // Calibrate the fallback's middle grey against the last valid game
    // reference. Losing the texture alone must not move a static scene.
    const float savedKey = gScene[uint2(8,0)];
    float key = follow && abs(savedKey) <= 16.0 ? savedKey : -log2(kSceneKey);
    const float base = game ? -log2(raw) : (enough ? levels.x + key : 0);
    if (game && enough) key = clamp(base - levels.x, -16.0, 16.0);

    // A sustained excess in the prior pre-grade NR bright band can only
    // request a little extra headroom. No integration of output errors,
    // no feedback from the player's grade, rare highlights or the HUD.
    float reserve = 0;
    if (follow && enough)
    {
        const uint4 stamp = gStats.Load4(NR_RANGE_OFFSET);
        if (stamp.x == g.frame-1u && stamp.w == 1u && (stamp.y & NR_FLAG_AUTO_INPUT))
        {
            const float bias = asfloat(gStats.Load(NR_RANGE_OFFSET + 40));
            if (abs(bias) <= 1.0)
                reserve = 0.18 * smoothstep(0.12, 0.55, -bias) * smoothstep(-1.5, -0.2, levels.y - base);
        }
    }
    const float request = max(levels.y + 0.93, min(levels.z, levels.y + 1.5)) + reserve;
    const float room = enough ? clamp(min(request, levels.x + 5.25) - base, 0.0, 3.0) : 0;
    float target = clamp(base + room, -24.0, 24.0);
    float shoulder = enough ? lerp(0.72, 0.58, smoothstep(-0.7, 1.4, levels.z - target)) : 0.70;
    if (follow)
    {
        // A swinging lamp (including a noisy game exposure texture) may
        // change the goal, but cannot flash the next model input.
        const float delta = target - old;
        const float rate = delta > 0 ? 1.10 : 0.70;
        const float dt = min(g.seconds, 0.05);
        target = old + (enough && abs(delta) > 0.055 ?
            clamp(delta * (1.0 - exp(-dt / 0.50)), -rate * dt, rate * dt) : 0);
        shoulder = enough ? lerp(knee, shoulder, 1.0 - exp(-dt / 0.65)) : knee;
    }
    gScene[uint2(0,0)] = exp2(-target) / g.whiteScale;
    gScene[uint2(1,0)] = shoulder;
    gScene[uint2(2,0)] = target - base;
    gScene[uint2(3,0)] = game ? raw : 0;
    gScene[uint2(4,0)] = target;
    gScene[uint2(5,0)] = !enough && history ? previous.x : levels.x;
    gScene[uint2(6,0)] = !enough && history ? previous.y : levels.y;
    gScene[uint2(7,0)] = enough || history ? float(g.frame & 0xffffffu) : -1.0;
    gScene[uint2(8,0)] = key;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (g.mode == NR_STATS_INPUT_FIT)
    {
        FitInput(gi);
        return;
    }
    if (g.mode == NR_STATS_RANGE)
    {
        ResolveRange(gi);
        return;
    }
    if (g.mode == NR_STATS_REGIONS)
    {
        Regions(id.xy >> 4, gi);
        return;
    }
    if (kComparison && g.mode == NR_STATS_LIGHT_FIELD)
    {
        LightField(id.xy >> 4, gi);
        return;
    }
    if (g.mode == NR_STATS_STABILIZE)
    {
        Stabilize(gi);
        return;
    }
    if (g.mode == NR_STATS_METER)
    {
        for (uint i = gi; i < NR_METER_BINS; i += 256)
            sMeter[i] = 0;
        GroupMemoryBarrierWithGroupSync();
        const uint2 q = MeterPixel(id.xy);
        if (q.x < g.width && q.y < g.height)
        {
            const float3 c = LateDecode(gFrame.Load(int3(q + uint2(g.baseX, g.baseY), 0)).rgb);
            const float y = dot(Clean(c), kLuma);
            if (all(isfinite(c)) && y > 0.0)
            {
                const float at = clamp(floor((log2(y) - float(NR_METER_EV_MIN)) * float(NR_METER_PER_EV)), 0.0,
                                       float(NR_METER_BINS - 1));
                InterlockedAdd(sMeter[uint(at)], 1u);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint b = gi; b < NR_METER_BINS; b += 256)
        {
            if (sMeter[b] != 0)
                gStats.InterlockedAdd(b * 4, sMeter[b]);
        }
        return;
    }

    if (g.mode == NR_STATS_RESOLVE)
    {
        // One group: every thread fetches its share of the bins, one thread works the white point out, and the
        // buffer is emptied for the next frame once every bin has been fetched.
        for (uint i = gi; i < NR_METER_BINS; i += 256)
            sMeter[i] = gStats.Load(i * 4);
        GroupMemoryBarrierWithGroupSync();
        for (uint z = gi; z < NR_METER_BINS; z += 256)
            gStats.Store(z * 4, 0u);
        if (gi != 0)
            return;
        float total = 0.0;
        for (uint b = 0; b < NR_METER_BINS; ++b)
            total += float(sMeter[b]);
        const float old = gScene[uint2(0, 0)];
        const bool haveOld = old > 1.0e-30 && old < 1.0e30; // NaN fails both
        float exposure = haveOld ? old : 1.0;
        if (total >= 1.0)
        {
            // The mean of each bin's centre over the part of it that lies in the middle half.
            const float low = kSceneLow * total;
            const float high = kSceneHigh * total;
            float below = 0.0;
            float sum = 0.0;
            for (uint k = 0; k < NR_METER_BINS; ++k)
            {
                const float count = float(sMeter[k]);
                const float inside = min(below + count, high) - max(below, low);
                if (inside > 0.0)
                    sum += inside * (float(NR_METER_EV_MIN) + (float(k) + 0.5) / float(NR_METER_PER_EV));
                below += count;
            }
            const float target = log2(kSceneKey) - sum / (high - low); // log2 of the exposure: key over the middle
            // Held inside the slack: the stored value itself, not exp2 of its log2, so it does not creep frame by frame.
            if (!haveOld || (g.flags & NR_FLAG_SCENE_RESET) != 0)
                exposure = exp2(target);
            else
            {
                const float last = log2(old);
                const float next = Follow(last, target, g.seconds);
                exposure = next == last ? old : exp2(next);
            }
        }
        gScene[uint2(0, 0)] = exposure;
        return;
    }

    if (g.mode == NR_STATS_CLEAR)
    {
        // One group: zeroes the words and stamps the frame number into both ends, which the CPU side compares to
        // tell a finished copy from one still being written.
        for (uint i = gi; i < NR_S_WORDS; i += 256)
            gStats.Store(i * 4, i == NR_S_TAG_FIRST || i == NR_S_TAG_LAST ? g.frame : 0u);
        return;
    }

    for (uint i = gi; i < NR_HIST_BINS * 2; i += 256)
        sHist[i] = 0;
    if (gi < NR_COUNTS)
        sCount[gi] = 0;
    if (kComparison && gi == 0)
        sWaves = 0;
    GroupMemoryBarrierWithGroupSync();

    const bool linearHdr = (g.flags & NR_FLAG_LINEAR_HDR) != 0;
    uint count[NR_COUNTS];
    [unroll] for (uint k = 0; k < NR_COUNTS; ++k)
        count[k] = 0;
    uint largest = 0; // float bits of the largest finite channel

    if (g.mode == NR_STATS_INPUT)
    {
        const float white = linearHdr ? WhitePoint() : 1.0;
        const float s = InputShoulder();
        const float heavyAt = s + kHeavyT * (1.0 - s);
        NR_HIST_LOOP for (uint n = 0; n < 4; ++n)
        {
            const uint2 q = id.xy * 2 + uint2(n & 1, n >> 1);
            if (q.x >= g.width || q.y >= g.height)
                continue;
            ++count[NR_C_PIXELS];
            const float3 c = LateDecode(gFrame.Load(int3(q + uint2(g.baseX, g.baseY), 0)).rgb);
            if (!all(isfinite(c)))
            {
                ++count[NR_C_NONFINITE];
                continue;
            }
            if (any(c < 0.0))
                ++count[NR_C_NEGATIVE];
            const float3 x = Clean(c) / white;
            largest = max(largest, asuint(Max3(Clean(c))));
            const float m = Max3(x);
            if (m <= 0.0)
            {
                ++count[NR_C_BLACK];
                ++count[NR_C_DARK];
                continue;
            }
            const uint bin = HistBin(m, float(NR_HIST_EV_MIN), float(NR_HIST_PER_EV), NR_HIST_BINS, count[NR_C_BELOW],
                                     count[NR_C_ABOVE]);
            if (bin != 0xFFFFFFFF)
                InterlockedAdd(sHist[bin], 1u);
            const float y = dot(x, kLuma);
            if (y > 0.0)
            {
                uint unusedBelow = 0, unusedAbove = 0;
                const uint lumBin = HistBin(y, float(NR_HIST_EV_MIN), float(NR_HIST_PER_EV), NR_HIST_BINS, unusedBelow,
                                            unusedAbove);
                if (lumBin != 0xFFFFFFFF)
                    InterlockedAdd(sHist[NR_HIST_BINS + lumBin], 1u);
            }
            if (linearHdr && m > s)
                ++count[NR_C_SHOULDER];
            if (linearHdr && m > heavyAt)
                ++count[NR_C_HEAVY];
            // 0 once the proxy is stored in 8 bits: its sRGB value below half a step. Below the shoulder the proxy's
            // linear value is m itself, and sRGB is linear (x 12.92) down there.
            if (m < 0.5 / 255.0 / 12.92)
                ++count[NR_C_DARK];
        }
    }
    else if (kComparison && g.mode == NR_STATS_CAST)
    {
        // The white balance's first sums alone (AddGrey), for the composite of a frame without statistics; a frame
        // with them reads the gain pass's, which are the same.
        float global[NR_GLOBALS];
        [unroll] for (uint z = 0; z < NR_GLOBALS; ++z)
            global[z] = 0.0;
        [unroll] for (uint n = 0; n < 4; ++n)
        {
            const uint2 q = id.xy * 2 + uint2(n & 1, n >> 1);
            if (q.x >= g.width || q.y >= g.height)
                continue;
            const float3 pe = gProxy.Load(int3(q, 0)).rgb;
            AddGrey(global, ProxyLinear(pe), ModelLinear(gModel.Load(int3(q, 0)).rgb, pe));
        }
        AddToGroup(global, gi);
    }
    else if (g.mode == NR_STATS_GAIN)
    {
        float global[NR_GLOBALS];
        [unroll] for (uint z = 0; z < NR_GLOBALS; ++z)
            global[z] = 0.0;
        NR_HIST_LOOP for (uint n = 0; n < 4; ++n)
        {
            const uint2 q = id.xy * 2 + uint2(n & 1, n >> 1);
            if (q.x >= g.width || q.y >= g.height)
                continue;
            ++count[NR_C_GAIN_PIXELS];
            const float3 pe = gProxy.Load(int3(q, 0)).rgb;
            const float3 p = ProxyLinear(pe);
            const float3 o = ModelLinear(gModel.Load(int3(q, 0)).rgb, pe);
            const float change = ModelGain(p, o);
            const float gain = change * g.detail;
            if (gain < -g.maxGain)
                ++count[NR_C_GAIN_LOW];
            else if (gain > g.maxGain)
                ++count[NR_C_GAIN_HIGH];
            const float at = clamp(floor((gain - float(NR_GAIN_EV_MIN)) * float(NR_GAIN_PER_EV)), 0.0,
                                   float(NR_GAIN_BINS - 1));
            InterlockedAdd(sHist[uint(at)], 1u);
            const float3 chroma = ModelChroma(p, o);
            if (abs(chroma.r) + abs(chroma.g) + abs(chroma.b) > 0.05)
                ++count[NR_C_COLOUR];
            // Only the old non-Pure output reads the white-balance fit.
            if (!kComparison)
                continue;
            // The brightness by the proxy's luminance, the white balance by greyness; each weight at most 1 and each
            // value held to +-2. NrStatsScale gives every sum room in int32 at this model size.
            const float weight = dot(p, kLuma);
            global[NR_G_WEIGHT] += weight;
            global[NR_G_GAIN] += weight * clamp(change, -2.0, 2.0);
            AddGrey(global, p, o);
            global[NR_G_IN_R] += p.r;
            global[NR_G_IN_G] += p.g;
            global[NR_G_IN_B] += p.b;
        }
        if (kComparison)
            AddToGroup(global, gi);
    }
    else if (kComparison && g.mode == NR_STATS_SPREAD)
    {
        // The fit's second sums (nr.hlsl's CastTint): the greyish pixels' chroma and tint each less its mean, the mean
        // being the sums the gain or cast pass left in this buffer over their greyness, worked out as CastTint does.
        // Around 0 instead, as v0.3.1 summed them, a frame of one saturated colour gave chroma squares of about 10 whose
        // rounding at every wave added up beyond the ridge, and the fit took several EV of white balance off it.
        // A rounded weight no larger than its rounding error cannot locate a mean: skip the spread then, leaving
        // the composite the mean tint and its prior. Otherwise, with N pixels, G groups and S=statsScale, the raw
        // chroma second moments are bounded by 0.3*N*S + 121*G, tint's by 4*N*S + 9*G: |chroma|<10 and |tint|<=2,
        // and each first sum's rounding error is at most G/2. A cross product's absolute sum is at most half their
        // sum. Including this pass's G/2 rounding, 4*N*S + 128*G bounds all stored sums (NrStatsScale).
        float global[NR_GLOBALS];
        [unroll] for (uint z = 0; z < NR_GLOBALS; ++z)
            global[z] = 0.0;
        const float total = float(asint(gStats.Load((NR_S_GLOBAL + NR_G_GREY) * 4)));
        const float groups = float((g.modelWidth + 31) / 32) * float((g.modelHeight + 31) / 32);
        if (total > 0.5 * groups)
        {
            const float2 meanC = float2(float(asint(gStats.Load((NR_S_GLOBAL + NR_G_CHROMA_R) * 4))),
                                        float(asint(gStats.Load((NR_S_GLOBAL + NR_G_CHROMA_B) * 4)))) / total;
            const float2 meanT = float2(float(asint(gStats.Load((NR_S_GLOBAL + NR_G_TINT_R) * 4))),
                                        float(asint(gStats.Load((NR_S_GLOBAL + NR_G_TINT_B) * 4)))) / total;
            [unroll] for (uint n = 0; n < 4; ++n)
            {
                const uint2 q = id.xy * 2 + uint2(n & 1, n >> 1);
                if (q.x >= g.width || q.y >= g.height)
                    continue;
                const float3 pe = gProxy.Load(int3(q, 0)).rgb;
                const float3 p = ProxyLinear(pe);
                const float3 o = ModelLinear(gModel.Load(int3(q, 0)).rgb, pe);
                const float grey = Greyness(p, o);
                if (grey > 0.0)
                {
                    const float2 c = GreyChroma(p) - meanC;
                    const float2 t = Tint(p, o) - meanT;
                    global[NR_G_RR] += grey * c.x * c.x;
                    global[NR_G_RB] += grey * c.x * c.y;
                    global[NR_G_BB] += grey * c.y * c.y;
                    global[NR_G_R_TINT_R] += grey * c.x * t.x;
                    global[NR_G_B_TINT_R] += grey * c.y * t.x;
                    global[NR_G_R_TINT_B] += grey * c.x * t.y;
                    global[NR_G_B_TINT_B] += grey * c.y * t.y;
                }
            }
        }
        AddToGroup(global, gi);
    }

    [unroll] for (uint w = 0; w < NR_COUNTS; ++w)
    {
        if (count[w] != 0)
            InterlockedAdd(sCount[w], count[w]);
    }
    if (largest != 0)
        InterlockedMax(sCount[NR_C_MAX_BITS], largest);
    GroupMemoryBarrierWithGroupSync();

    // Merge: every non-empty bin and count once per group (the cast and spread passes: their sums alone).
    if (!kComparison || (g.mode != NR_STATS_CAST && g.mode != NR_STATS_SPREAD))
    {
        const uint histWords = g.mode == NR_STATS_INPUT ? NR_HIST_BINS * 2 : NR_GAIN_BINS;
        const uint histStart = g.mode == NR_STATS_INPUT ? NR_S_MAX_HIST : NR_S_GAIN_HIST;
        for (uint b = gi; b < histWords; b += 256)
        {
            if (sHist[b] != 0)
                gStats.InterlockedAdd((histStart + b) * 4, sHist[b]);
        }
        if (gi < NR_COUNTS && gi != NR_C_MAX_BITS && sCount[gi] != 0)
            gStats.InterlockedAdd((NR_S_COUNTS + gi) * 4, sCount[gi]);
        if (gi == NR_C_MAX_BITS && sCount[gi] != 0)
            gStats.InterlockedMax((NR_S_COUNTS + gi) * 4, sCount[gi]);
    }
    if (kComparison && g.mode != NR_STATS_INPUT && gi < NR_GLOBALS)
    {
        // The slots in the order of their waves' first threads, not of the waves' arrival, so that the float sum, and
        // its rounding, is the same every run (in arrival order a frame's white balance changed by a step of the
        // fixed point now and then, and the picture by an fp16 step).
        float sum = 0.0;
        int previous = -1;
        for (uint r = 0; r < sWaves; ++r)
        {
            uint next = 0;
            uint smallest = 0xFFFFFFFF;
            for (uint w = 0; w < sWaves; ++w)
            {
                if (int(sWaveKey[w]) > previous && sWaveKey[w] < smallest)
                {
                    smallest = sWaveKey[w];
                    next = w;
                }
            }
            sum += sWave[gi * kMaxWaves + next];
            previous = int(smallest);
        }
        const int fixed = int(round(sum * g.statsScale));
        if (fixed != 0)
            gStats.InterlockedAdd((NR_S_GLOBAL + gi) * 4, uint(fixed));
    }

    // The values the counts are relative to, once per dispatch.
    if (g.mode == NR_STATS_INPUT && all(id.xy == 0))
    {
        const float exposure = InputExposure();
        if (g.flags & NR_FLAG_AUTO_INPUT)
            gStats.Store2(NR_S_INPUT_FIT * 4, asuint(float2(gExposure.Load(int3(2,0,0)).x, InputShoulder())));
        gStats.Store((NR_S_COUNTS + NR_C_EXPOSURE) * 4, asuint(exposure));
        gStats.Store((NR_S_COUNTS + NR_C_WHITE) * 4, asuint(linearHdr ? WhitePoint() : 1.0));
    }
}
