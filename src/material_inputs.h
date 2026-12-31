#pragma once
// Validate each RR guide independently on the evaluation which owns it. All
// pointers live only until this dispatch is recorded. No cross-frame tag cache.
#include "nr_ngx_inputs.h"
#include "nr_shared.h"

namespace NrMaterial {
struct Guide {
    ID3D12Resource* resource{};
    DXGI_FORMAT view{};
    unsigned x{}, y{};
};
struct Inputs {
    Guide diffuse, specular, normals, roughness, hit, sss;
    unsigned bits{};
};

inline bool UNorm(DXGI_FORMAT t)
{
    return t==DXGI_FORMAT_R8G8B8A8_UNORM || t==DXGI_FORMAT_B8G8R8A8_UNORM ||
           t==DXGI_FORMAT_R16G16B16A16_UNORM || t==DXGI_FORMAT_R10G10B10A2_UNORM;
}
inline bool Color(DXGI_FORMAT t)
{
    return UNorm(t) || t==DXGI_FORMAT_R11G11B10_FLOAT ||
           t==DXGI_FORMAT_R16G16B16A16_FLOAT || t==DXGI_FORMAT_R32G32B32A32_FLOAT ||
           t==DXGI_FORMAT_R8G8B8A8_SNORM || t==DXGI_FORMAT_R16G16B16A16_SNORM ||
           t==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || t==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}
inline bool Scalar(DXGI_FORMAT t)
{
    return t==DXGI_FORMAT_R16_FLOAT || t==DXGI_FORMAT_R32_FLOAT || t==DXGI_FORMAT_R16_UNORM ||
           t==DXGI_FORMAT_R8_UNORM || t==DXGI_FORMAT_R16G16_FLOAT || t==DXGI_FORMAT_R32G32_FLOAT;
}
inline Inputs Read(const auto* p, const NrSource& src, const Frame& f, auto desc)
{
    Inputs m{};
    if(src.feature!=NVSDK_NGX_Feature_RayReconstruction || !p ||
       !NrNgx::ValidSize(f.inputs.renderWidth,f.inputs.renderHeight)) return m;
    const auto guide=[&](const char* key,const char* x,const char* y,unsigned bit,Guide& out) {
        auto* r=NrNgx::Resource(p,key);
        if (!r || r==f.output || r==f.depth || r==f.motion || r==f.exposure) return;
        const auto d=desc(r);
        if (!NrNgx::Readable(d)) return;
        const auto fmt=NrNgx::TypedFormat(d.Format);
        const bool single=bit==NR_MAT_ROUGHNESS || bit==NR_MAT_HIT || bit==NR_MAT_SSS;
        // R16_TYPELESS has two viable scalar interpretations. Do not guess.
        if (d.Format==DXGI_FORMAT_R16_TYPELESS || !(Color(fmt) || (single && Scalar(fmt)))) return;
        if (bit==NR_MAT_NORMALS && (fmt==DXGI_FORMAT_R11G11B10_FLOAT ||
            fmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) return;
        if (bit==NR_MAT_HIT && fmt!=DXGI_FORMAT_R16_FLOAT && fmt!=DXGI_FORMAT_R32_FLOAT) return;
        if (bit==NR_MAT_SSS && !Scalar(fmt)) return;
        const unsigned bx=NrNgx::Offset(p,x),by=NrNgx::Offset(p,y);
        if (bx>=d.Width || by>=d.Height || f.inputs.renderWidth>d.Width-bx || f.inputs.renderHeight>d.Height-by) return;
        if (!f.renderSubrectGiven && (d.Width-bx!=f.inputs.renderWidth || d.Height-by!=f.inputs.renderHeight)) return;
        out={r,fmt,bx,by};
        m.bits|=bit;
    };
    guide("DLSS.Input.DiffuseAlbedo","DLSS.Input.DiffuseAlbedo.Subrect.Base.X","DLSS.Input.DiffuseAlbedo.Subrect.Base.Y",NR_MAT_DIFFUSE,m.diffuse);
    guide("DLSS.Input.SpecularAlbedo","DLSS.Input.SpecularAlbedo.Subrect.Base.X","DLSS.Input.SpecularAlbedo.Subrect.Base.Y",NR_MAT_SPECULAR,m.specular);
    guide(NVSDK_NGX_Parameter_GBuffer_Normals,"DLSS.Input.Normals.Subrect.Base.X","DLSS.Input.Normals.Subrect.Base.Y",NR_MAT_NORMALS,m.normals);
    if (UNorm(m.normals.view)) m.bits|=NR_MAT_UNSIGNED;
    const int mode=src.roughnessMode>=0 ? src.roughnessMode : NrNgx::Option(p,"DLSS.Roughness.Mode");
    // Unknown packing is never permission to read alpha as roughness.
    if (mode==1 && m.normals.resource) m.bits|=NR_MAT_ROUGHNESS | NR_MAT_PACKED;
    else if (mode<=0)
        guide(NVSDK_NGX_Parameter_GBuffer_Roughness,"DLSS.Input.Roughness.Subrect.Base.X","DLSS.Input.Roughness.Subrect.Base.Y",NR_MAT_ROUGHNESS,m.roughness);
    if (m.roughness.resource && m.roughness.resource==m.normals.resource) {
        m.roughness={}; m.bits&=~NR_MAT_ROUGHNESS;
    }
    if (m.bits & NR_MAT_PRIMARY) {
        guide("DLSSD.SpecularHitDistance","DLSSD.SpecularHitDistance.Subrect.Base.X","DLSSD.SpecularHitDistance.Subrect.Base.Y",NR_MAT_HIT,m.hit);
        guide("DLSSD.ScreenSpaceSubsurfaceScatteringGuide","DLSSD.ScreenSpaceSubsurfaceScatteringGuide.Subrect.Base.X","DLSSD.ScreenSpaceSubsurfaceScatteringGuide.Subrect.Base.Y",NR_MAT_SSS,m.sss);
    }
    return m;
}
} // namespace NrMaterial
