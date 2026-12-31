// SL bidirectional distortion, in signed UV offsets. Map only the guidance
// buffers. The post-tone scene is already in lens space and never resampled.
// See Streamline ProgrammingGuideDLSS_G, Bidirectional Distortion Field.
#include "nr_shared.h"
ConstantBuffer<NrConstants> g : register(b0);
Texture2D<float> depth : register(t0);
Texture2D<float2> motion : register(t1);
Texture2D<float4> field : register(t2);
Texture2D<float4> previous : register(t3);
Texture2D<float4> material : register(t4);
RWTexture2D<float> alignedDepth : register(u0);
RWTexture2D<float4> alignedMask : register(u1);
RWTexture2D<float2> alignedMotion : register(u2);

// A bilinear fetch with replicated borders. The shared root signature has no sampler.
float4 Lens(Texture2D<float4> image, float2 uv)
{
    int2 edge = int2(g.width, g.height) - 1;
    float2 p = clamp(uv * float2(g.width, g.height) - 0.5, 0.0, float2(edge));
    int2 a = int2(p), b = min(a + 1, edge);
    float2 t = frac(p);
    return lerp(lerp(image[a], image[int2(b.x, a.y)], t.x),
                lerp(image[int2(a.x, b.y)], image[b], t.x), t.y);
}

bool Inside(float2 uv)
{
    return all(uv >= 0.0) && all(uv < 1.0);
}

// Invalid, out-of-bounds or non-invertible samples keep the original guides.
// Never use a non-finite coordinate as a texture address, including under -O3.
bool Map(Texture2D<float4> image, float2 p, bool inverse, out float2 delta)
{
    float4 offsets = Lens(image, p);
    delta = inverse ? offsets.zw : offsets.xy;
    if (any((asuint(delta) & 0x7fffffff) >= 0x7f800000) || any(abs(delta) > 0.5) || !Inside(p + delta))
        return false;
    float4 back = Lens(image, p + delta);
    float2 residual = delta + (inverse ? back.xy : back.zw);
    return all((asuint(residual) & 0x7fffffff) < 0x7f800000) &&
           all(abs(residual) * float2(g.width, g.height) <= 1.5);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint2 i = id.xy;
    uint2 zSize = uint2(g.guideWidth, g.guideHeight);
    uint2 vSize = uint2(g.outWidth, g.outHeight);
    float2 dz = 0.0;
    bool mapped = false;
    if (all(i < zSize))
    {
        float2 p = (i + 0.5) / zSize;
        mapped = Map(field, p, false, dz);
        // Nearest for both guides, so an occluder doesn't bleed into its background.
        uint2 j = mapped ? min(uint2((p + dz) * zSize), zSize - 1) : i;
        alignedDepth[i] = depth[j + uint2(g.depthBaseX, g.depthBaseY)];
        if (g.flags != 0) alignedMask[i] = material[j];
    }
    if (all(i < vSize))
    {
        float2 p = (i + 0.5) / vSize;
        if (any(vSize != zSize)) mapped = Map(field, p, false, dz);
        if (!mapped) dz = 0.0;
        uint2 j = min(uint2((p + dz) * vSize), vSize - 1);
        float2 v = motion[j + uint2(g.motionBaseX, g.motionBaseY)];
        if (any((asuint(v) & 0x7fffffff) >= 0x7f800000)) v = 0.0;
        // p -> undistorted now -> undistorted previous -> distorted previous.
        // Preserve the game's MV units/sign. A static zero field is bit-identical.
        float2 step = float2(g.stepX, g.stepY);
        float2 u = p + dz + v * step;
        float2 back;
        if (mapped && Inside(u))
        {
            if (Map(previous, u, true, back)) v += (dz + back) / step;
        }
        alignedMotion[i] = v;
    }
}
