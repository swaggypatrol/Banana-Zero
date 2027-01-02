#ifndef BANANA_ZERO_NR_HIGHLIGHTS_HLSLI
#define BANANA_ZERO_NR_HIGHLIGHTS_HLSLI

// Both backends supply linear Rec.709 light, its reference white, Max3 and
// kLuma. Never measure a PQ code or use the model's peak to set the fade.
// The result belongs only to the final composite, never to either meter.
float3 NrRestoreLoss(float3 source, float3 light, float weight)
{
    // Some channels can brighten even as the pixel loses luminance. Only
    // spend the net deficit, and only on components that actually dimmed.
    const float3 delta = source - light;
    const float3 missing = max(delta, 0.0);
    const float loss = max(dot(delta, kLuma), 0.0);
    const float share = saturate(loss / max(dot(missing, kLuma), 1e-20));
    // For relative loss d, repay d^2/(d+e). Its slope at zero is zero,
    // and the unrecovered loss is monotone and below e at full weight.
    // Keep that transition below half an FP16 step near white.
    const float knee = max(dot(source, kLuma) * (1.0 / 4096.0), 1e-20);
    return light + missing * (weight * share * (loss / (loss + knee)));
}

float3 NrSceneEmission(float3 source, float3 light, float white)
{
    // Above white an FP16 code on the proxy can represent a large range
    // of radiances. Smoothly reduce trust in the inverse there. A steady
    // source is still a steady reference when the model changes bins.
    const float peak = Max3(source);
    [branch] if (peak > white)
        return NrRestoreLoss(source, light, smoothstep(white, 2.0 * white, peak));
    return light;
}

// Tone mapping has already happened. Preserve display radiance on bright
// primaries as well as on neutral whites. Keep tiny NR contrast changes and
// fade the protection in over the proxy shoulder. The Vulkan presentation
// path also supplies its existing midtone protection.
float3 NrDisplayEmission(float3 source, float3 light, float white, float mid, float surface)
{
    const float highlight = surface * smoothstep(0.70 * white, white, Max3(source));
    // A smooth union, so a saturated lamp crossing the neutral threshold
    // does not get two repayments or a kink where the two ramps cross.
    return NrRestoreLoss(source, light, lerp(mid, 1.0, highlight));
}

#endif
