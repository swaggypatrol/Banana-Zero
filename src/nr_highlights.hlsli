#ifndef BANANA_ZERO_NR_HIGHLIGHTS_HLSLI
#define BANANA_ZERO_NR_HIGHLIGHTS_HLSLI

// Read immutable model images only. In DX12 the scene is overwritten in
// place, so a spatial filter of its neighbours would race the composite.
// Tap.w is the model change in log code luminance. The transfer is nearly
// affine in log light near white and has no inverse-shoulder singularity.
float NrCodeGain(float3 a, float3 b)
{
    // A saturated component is not a measurement of local contrast.
    // Estimate the ratio from the remaining components. Fade to the
    // neutral estimate when none carry a reliable signal.
    a = saturate(a);
    b = saturate(b);
    float3 w = kLuma * (1.0 - smoothstep(.96,1.0,b));
    w += kLuma * (1.0 - smoothstep(.002,.012,dot(a,w)));
    return log2(max(.001,dot(b,w)) / max(.001,dot(a,w)));
}

float4 NrLightTap(int2 pixel);

// Remove the local DC change in the compressed domain, before any range
// curve, regional exposure, colour grade or UI. Sample around the pixel,
// never around a tile centre. Near taps capture fine relief. The diagonal
// ring keeps a wider surface texture without crossing unrelated edges.
float NrLightDetail(float2 p, float3 proxyCode, float3 modelCode, bool scaled)
{
    float centre = NrCodeGain(proxyCode, modelCode);
    float sum = 0, mass = 0, square = 0;
    float2 moment = 0;
    float magnitude = 0, nearSupport = 1.0;
    int2 origin = int2(floor(p + .5));
    [loop] for (int i = 0; i < (scaled ? 9 : 8); ++i)
    {
        int2 offset = i < 4 ? int2(i < 2 ? 1 : 0, i < 2 ? 0 : 1) * ((i & 1) ? 1 : -1)
                            : int2((i & 1) ? 2 : -2, (i & 2) ? 2 : -2);
        float spatial = 1;
        if (scaled)
        {
            // A continuous footprint in model pixels. The weight and
            // its slope reach zero exactly when a texel leaves the filter.
            offset = int2(i%3, i/3) - 1;
            float2 k = 1.0 - smoothstep(.5,1.5,abs(origin + offset - p));
            spatial = k.x * k.y;
        }
        float4 tap = NrLightTap(origin + offset);
        float3 edge = tap.rgb - proxyCode;
        float d = centre - tap.w;
        // Reject cross-edge samples and large discontinuities on either
        // side. A changing clipped patch must not acquire a bright rim.
        float w = saturate(1.0 - 22.0 * dot(edge,edge) - 30.0 * d*d);
        w *= w * spatial;
        sum += w * d;
        float2 v = origin + offset - p;
        moment += (w * d * rsqrt(max(.25,dot(v,v)))) * v;
        magnitude += w * abs(d);
        square += w * d*d;
        mass += w;
        if (!scaled && i==3)
        {
            // An impulse on a flat patch can sit two texels from a real
            // edge. Require texture on the immediate ring independently.
            float r = rcp(max(1.0,mass));
            float var = max(0.0,square*r - sum*sum*r*r);
            float bias = dot(moment,moment) / max(1e-12,magnitude*magnitude);
            nearSupport = smoothstep(1.0,2.5,mass)*smoothstep(1e-8,8e-7,var)
                        * (1.0-smoothstep(.25,.65,bias));
        }
    }
    float inv = rcp(max(1.0, mass));
    float mean = sum * inv;
    // Variance without the centre. A single bright texel surrounded by
    // constant neighbours has no structure, even if its own gain is huge.
    float variance = max(0.0, square * inv - mean*mean);
    float support = smoothstep(1.0, 3.8, mass) * smoothstep(1e-7, 4e-6, variance);
    // ln(2) times the sRGB slope in the upper band. Softly bound both
    // signs of the AC signal. Equal gain anywhere in the footprint cancels.
    // A one-sided step or an isolated hot neighbour gives a directional
    // response. A ridge or a trough has support on both sides. Suppress
    // the former continuously, including at fractional budget coordinates.
    float imbalance = dot(moment,moment) / max(1e-12,magnitude*magnitude);
    support *= nearSupport * (1.0 - smoothstep(.12,.44,imbalance));
    float detail = 1.75 * sum * inv;
    return support * detail * rsqrt(1.0 + 100.0 * detail*detail);
}

// The *game* sets the transition and the reference radiance. A bright
// model error must never turn protection on and off. The same curve works
// above two whites, including signed display colours and missing depth.
float NrLightWeight(float peak, float white, bool matched)
{
    return matched ? smoothstep(.60 * white, white, peak)
                   : smoothstep(white, 2.0 * white, peak);
}

float3 NrLightMix(float3 source, float3 rendered, float2 band, float white, bool matched)
{
    float peak = Max3(source);
    if (peak <= .28 * white) return rendered;
    // Keep the signal on its original hue ray. Avoid overflow near the
    // format limit without making a new clip edge on ordinary light.
    float headroom = 1.0 - smoothstep(.83 * kMaxOutput, kMaxOutput, peak);
    // Narrow-spectrum emitters can have a saturated component and very
    // little measurable luma. A colour error then looks like large relief.
    // Taper confidence in linear light without changing the emitter hue.
    float support = smoothstep(.16, .55, dot(source,kLuma) / peak);
    float3 anchor = source * (1.0 + band.y * headroom * lerp(.2, 1.0, support));
    if (band.x >= 1.0) return anchor;
    // Never feed an exploding inverse into the transition, even if the
    // global histogram isn't available. Leave small deviations untouched.
    float top = Max3(rendered);
    // Display path with fitting disabled. The existing shoulder now
    // transitions into the same signed relief instead of a bypass.
    if (!matched)
        return lerp(rendered * min(1.0, 2.0*white/max(top,1e-20)), anchor, band.x);
    float knee = max(peak * 1.15, .74 * white);
    float excess = max(top - knee, 0.0);
    float roll = knee + excess * (.18 * knee / (.18 * knee + excess));
    float guard = smoothstep(.28 * white, .60 * white, peak);
    rendered *= lerp(1.0, min(1.0, roll / max(top, 1e-20)), guard);
    return lerp(rendered, anchor, band.x);
}
#endif
