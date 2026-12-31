// Display-referred RGB only. Work in linear Rec.709, with 1 = 80 cd/m2.
// PQ values MUST be decoded before the primaries change. Never put PQ codes
// or negative scRGB values through the model's sRGB transfer function.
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

float3 LateEncode(float3 light)
{
    if (!(g.flags & NR_FLAG_LATE_PQ))
        return light;
    const float3 rgb = mul(float3x3(0.627404,0.329283,0.043313,
                                     0.069097,0.919540,0.011363,
                                     0.016391,0.088013,0.895596), light);
    const float3 t = pow(saturate(rgb / 125.0), 2610.0 / 16384.0);
    return pow((3424.0/4096.0 + (2413.0/128.0) * t) / (1.0 + (2392.0/128.0) * t), 2523.0/32.0);
}

// For bright lamps, the proxy is too close to clipping to invert reliably.
// Preserve the game's display-referred peaks. Leave colours outside Rec.709
// alone as they fall outside the model gamut. No inversion of the game's tonemap.
float3 LateResult(float3 raw, float3 source, float3 light, float white)
{
    if (!all(isfinite(light)) || !all(isfinite(source)) || all(light == source))
        return raw;
    const float peak = max(Max3(source), 0.0);
    const float outside = max(-min(source.r, min(source.g, source.b)), 0.0);
    const float confidence = (1.0 - smoothstep(1.0, 2.0, peak/white)) *
                             (1.0 - smoothstep(0.0, 0.025, outside / max(peak, 0.00001)));
    if (confidence <= 0.0)
        return raw;
    // Peak-limit only newly created light. Preserve the original peak if higher.
    light *= min(1.0, max(peak, white * 2.0) / max(Max3(light), 1.0e-6));
    return LateEncode(lerp(source, light, confidence));
}
