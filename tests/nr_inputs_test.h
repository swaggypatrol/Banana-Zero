#pragma once

// Feed the production reader typed, signed, untyped and incomplete NGX data.
// These are opaque tokens. No ID3D12Resource methods or real graphics API calls.
#include "nr_ngx_inputs.h"
#include "material_inputs.h"
#include "adaptive_inputs.h"

#include <limits>
#include <map>
#include <string>
#include <variant>

namespace NrInputTest
{
struct Params
{
    using Value = std::variant<int, unsigned, float, ID3D12Resource*, void*>;
    std::map<std::string, Value> values;
    template <typename T> NVSDK_NGX_Result Get(const char* key, T* out) const
    {
        const auto it = values.find(key);
        if (it != values.end())
        {
            if (const auto* v = std::get_if<T>(&it->second))
            {
                *out = *v;
                return NVSDK_NGX_Result_Success;
            }
        }
        return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
    }
};

inline D3D12_RESOURCE_DESC Image(DXGI_FORMAT format, unsigned w, unsigned h)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = format;
    return d;
}

inline void Run(auto check)
{
    using namespace NrNgx;
    auto color = Image(DXGI_FORMAT_R16G16B16A16_FLOAT, 3840, 2160);
    color.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto depth = Image(DXGI_FORMAT_R32G8X24_TYPELESS, 2560, 1440);
    auto motion = Image(DXGI_FORMAT_R32G32_FLOAT, 2560, 1440);
    auto exposure = Image(DXGI_FORMAT_R32_FLOAT, 1, 1);
    auto displayZ = Image(DXGI_FORMAT_R32_FLOAT, 3840, 2160);
    const auto describe = [](ID3D12Resource* r) { return *reinterpret_cast<const D3D12_RESOURCE_DESC*>(r); };
    const auto typed = [](D3D12_RESOURCE_DESC& d) { return reinterpret_cast<ID3D12Resource*>(&d); };
    const int hdr = NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    const int inv = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    const int low = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    const int rr = NVSDK_NGX_Feature_RayReconstruction;
    const int sr = NVSDK_NGX_Feature_SuperSampling;
    const char* flagsKey = NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags;
    const char* depthKey = NVSDK_NGX_Parameter_Depth;
    const char* mvKey = NVSDK_NGX_Parameter_MotionVectors;
    const char* scaleX = NVSDK_NGX_Parameter_MV_Scale_X;
    const char* scaleY = NVSDK_NGX_Parameter_MV_Scale_Y;
    const char* pre = NVSDK_NGX_Parameter_DLSS_Pre_Exposure;
    const char* exp = NVSDK_NGX_Parameter_ExposureTexture;
    const char* out = NVSDK_NGX_Parameter_Output;
    Params p;
    auto& v = p.values;
    v[out] = typed(color);
    v[depthKey] = typed(depth);
    v[mvKey] = static_cast<void*>(&motion);
    v[scaleX] = 2560.0f;
    v[scaleY] = -1440.0f;
    v[exp] = typed(exposure);
    v[pre] = 1.0f;
    v[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width] = 2560u;
    v[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height] = 1440;
    const auto base = v;
    const NrSource normal { unsigned(rr), 1, 3840, 2160, 2560, 1440, hdr | low | inv, 1 };
    NrSource s = normal;
    Frame f = {};
    const auto& i = f.inputs;
    const auto read = [&] { return Read(&p, s, f, describe); };
    const auto ok = [&] { return read() == NrBlock::None; };
    check(ok() && f.width == 3840 && f.guideWidth == 2560 && f.renderSubrectGiven && i.Sky() && i.inverted &&
              i.CanDilate() && i.texture && !i.Inferred() && f.mvScaleY == -1440 && f.hdr &&
              i.White(WhiteSource::Auto) == WhiteSource::Exposure,
          "inputs: RR hardware depth, scaled motion and exposure keep the original path");
    {
        Params mp;
        NrSource guideSource=normal;
        auto guides=[&]() {return NrMaterial::Read(&mp,guideSource,f,describe);};
        auto al=Image(DXGI_FORMAT_R11G11B10_FLOAT,2600,1450);
        auto specal=Image(DXGI_FORMAT_R8G8B8A8_UNORM,2560,1440);
        auto normals=Image(DXGI_FORMAT_R16G16B16A16_FLOAT,2560,1440);
        auto r=Image(DXGI_FORMAT_R8_UNORM,2560,1440);
        auto hit=Image(DXGI_FORMAT_R16_FLOAT,2560,1440);
        auto& props=mp.values;
        props["DLSSD.SpecularHitDistance"]=typed(hit);
        check(guides().bits==0,"material: hit distance alone cannot identify a material");
        props["DLSS.Input.DiffuseAlbedo"]=typed(al);
        props["DLSS.Input.DiffuseAlbedo.Subrect.Base.X"]=40;
        props["DLSS.Input.DiffuseAlbedo.Subrect.Base.Y"]=10u;
        check(guides().bits==(NR_MAT_DIFFUSE|NR_MAT_HIT) && guides().diffuse.x==40 &&
              guides().diffuse.y==10,"material: per-guide origin and partial input");
        props["DLSS.Input.SpecularAlbedo"]=static_cast<void*>(&specal);
        props[NVSDK_NGX_Parameter_GBuffer_Normals]=typed(normals);
        check((guides().bits&NR_MAT_PRIMARY)==7,"material: missing packing flag never implies roughness");
        guideSource.roughnessMode=1;
        check(guides().bits==(NR_MAT_PRIMARY|NR_MAT_PACKED|NR_MAT_HIT),"material: packed normal alpha");
        guideSource.roughnessMode=0;
        props[NVSDK_NGX_Parameter_GBuffer_Roughness]=typed(r);
        check(guides().bits==(NR_MAT_PRIMARY|NR_MAT_HIT) && guides().roughness.resource==typed(r),
              "material: separate roughness and untyped specular");
        props["DLSS.Input.DiffuseAlbedo.Subrect.Base.X"]=-1;
        specal.SampleDesc.Count=4;
        check((guides().bits&NR_MAT_PRIMARY)==12,"material: negative offsets and MSAA drop independently");
        specal.SampleDesc.Count=1; specal.Flags=D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        r.Format=DXGI_FORMAT_R16_TYPELESS;
        normals.Width=2559;
        check(guides().bits==0,"material: incompatible, undersized or ambiguous guides fail closed");
        props["DLSS.Input.DiffuseAlbedo"]=typed(color);
        props["DLSS.Input.DiffuseAlbedo.Subrect.Base.X"]=0;
        check(guides().bits==0,"material: output cannot alias a material");
        normals.Width=2560; normals.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        check(guides().bits==(NR_MAT_NORMALS|NR_MAT_UNSIGNED|NR_MAT_HIT),"material: unorm normal decode");
        guideSource.feature=sr;
        check(guides().bits==0,"material: never reuse RR guides on SR");
        guideSource=normal;mp.values.clear();
        check(guides().bits==0,"material: no carryover to next evaluation");
        BorrowedSL tags{};
        auto adapt=[&](){return Adaptive::Read(&mp,guideSource,f,guides(),&tags,describe);};
        auto fx=Image(DXGI_FORMAT_R16_FLOAT,2560,1440);
        auto sc=Image(DXGI_FORMAT_R16G16B16A16_FLOAT,2560,1440);
        auto tr=Image(DXGI_FORMAT_R16G16B16A16_FLOAT,2600,1450);
        props["Color"]=typed(sc);
        check(!adapt().bits&&adapt().has(3),"adaptive: colour alone cannot enable the mask");
        props["DLSSD.ColorBeforeTransparency"]=typed(tr);
        props["DLSSD.ColorBeforeTransparency.Subrect.Base.X"]=40;
        props["DLSSD.ColorBeforeTransparency.Subrect.Base.Y"]=10u;
        props["DLSSD.ResponsivityMask"]=typed(fx);
        check(adapt().fx==6&&(adapt().bits&NR_MAT_EFFECT)&&adapt().v[40].x==40,"adaptive: partial effect-only / viewport");
        props["DLSSD.ColorBeforeTransparency.Subrect.Base.Y"]=11;
        check(adapt().fx==2&&!adapt().has(40),"adaptive: reject oversized rect independently");
        props["DLSSD.ColorBeforeTransparency.Subrect.Base.Y"]=-1;
        props["DLSSD.ResponsivityMask"]=typed(color);
        check(!adapt().bits,"adaptive: negative origin and output alias");
        props["DLSSD.ResponsivityMask"]=typed(fx);
        props["DLSS.DisocclusionMask"]=typed(fx);
        guideSource.feature=sr;
        check(adapt().fx==1&&!adapt().bits,"adaptive: no stale RR values for SR");
        props["IsParticleMask"]=typed(fx);
        check(adapt().fx==9&&adapt().bits==NR_MAT_EFFECT,"adaptive: SR effect input");
        tags.tag[12]={typed(tr),40,10,2560,1440};
        check(adapt().inlineCount==1&&adapt().has(12),"adaptive: inline SL emission matches this subrect");
        tags.tag[12].w=2559;
        check(!adapt().has(12),"adaptive: reject inconsistent viewport");
        tags.tag[12]={};props.clear();guideSource=normal;
        props["DLSSD.SpecularRayDirectionHitDistance"]=typed(sc);
        check((adapt().bits&NR_MAT_HIT)&&!(adapt().bits&NR_MAT_PRIMARY),"adaptive: packed ray distance alone has no material authority");
        props["DLSSD.SpecularRayDirectionHitDistance"]=typed(fx);
        check(!adapt().has(43),"adaptive: never assume scalar has four channels");
        LatePair::Camera cam{};
        cam.present=true;cam.inverted=1;
        check(!Adaptive::ValidCamera(cam,f),"adaptive: zero matrix rejected");
        for(int j=0;j<16;j+=5)cam.inverse[j]=cam.clip[j]=1;
        check(Adaptive::ValidCamera(cam,f),"adaptive: inverse verified");
        cam.inverse[7]=.9f;
        check(!Adaptive::ValidCamera(cam,f),"adaptive: mismatched inverse rejected");
        Adaptive::Continuity a{},b{};
        a.stored=b.stored=true;a.numbered=b.numbered=true;
        b.ticket=b.record=1;b.frame=1;b.tick=10;
        check(Adaptive::Continuous(a,b,false)&&!Adaptive::Continuous(a,b,true),"adaptive: reset invalidates reuse");
        b.view=5;check(!Adaptive::Continuous(a,b,false),"adaptive: no cross-viewport history");
        b.view=0;b.frame=2;check(!Adaptive::Continuous(a,b,false),"adaptive: numbered gap");
        b.frame=1;b.tick=250;check(!Adaptive::Continuous(a,b,false),"adaptive: stale clock");
        b.tick=10;b.key=7;check(!Adaptive::Continuous(a,b,false),"adaptive: guide changes reset history");
    }
    check(Read(static_cast<const Params*>(nullptr), s, f, describe) == NrBlock::Params && !i.texture,
          "inputs: no parameters clears the previous inputs");
    v[flagsKey] = 0u;
    check(ok() && f.hdr && f.depthInverted && i.flags == NrFlags::Creation, "inputs: creation flags have priority");
    s.createFlags = -1;
    check(ok() && !f.hdr && !f.depthInverted && i.Sky() && i.flags == NrFlags::Evaluation &&
              i.range == NrRange::Flag && i.inferredMotion,
          "inputs: unsigned explicit zero is not a missing flag, extent recovers render motion");
    v.erase(flagsKey);
    check(ok() && f.hdr && i.range == NrRange::ExposureHint && i.inferredMotion && i.depth == NrDepth::Relative &&
              !i.Sky() && i.motion == NrMotion::Scaled,
          "inputs: absent flags infer HDR from corroborating evidence and keep relative depth");
    float matrix[16] = {1,0,0,0, 0,1,0,0, 0,0,0,1, 0,0,0.1f,0};
    v["ViewToClipMatrix"] = static_cast<void*>(matrix);
    check(ok() && i.Sky() && i.projection && i.inverted, "inputs: infinite reversed RR perspective");
    matrix[10] = -1.001f;
    matrix[11] = -1;
    matrix[14] = -0.2f;
    check(ok() && i.Sky() && i.projection && !i.inverted, "inputs: finite forward right-handed RR perspective");
    matrix[10] = 0.5f;
    check(ok() && !i.Sky() && !i.projection, "inputs: ambiguous projection cannot enable a sky mask");
    matrix[10] = std::numeric_limits<float>::quiet_NaN();
    check(ok() && !i.Sky(), "inputs: nonfinite projection is ignored");
    matrix[10] = 0;
    matrix[15] = 1;
    check(ok() && !i.Sky(), "inputs: orthographic projection has no perspective far limit");
    v.erase("ViewToClipMatrix");
    v.erase(exp);
    check(ok() && !f.hdr && i.range == NrRange::AssumedMapped && !i.GameWhite(),
          "inputs: FP16 and neutral pre-exposure cannot prove linear HDR");
    v[NVSDK_NGX_Parameter_DLSS_Exposure_Scale] = 1.0f;
    check(ok() && !f.hdr, "inputs: a unit exposure scale is neutral");
    v[NVSDK_NGX_Parameter_DLSS_Exposure_Scale] = 0.125f;
    check(ok() && f.hdr && i.range == NrRange::ExposureHint && !i.GameWhite() &&
              i.White(WhiteSource::Auto) == WhiteSource::Scene,
          "inputs: exposure scale confirms floating-point input without becoming a white point");
    color.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    check(ok() && !f.hdr, "inputs: scale alone cannot turn display colour into linear light");
    color.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    v[NVSDK_NGX_Parameter_DLSS_Exposure_Scale] = std::numeric_limits<float>::quiet_NaN();
    check(ok() && !f.hdr, "inputs: invalid exposure scale is ignored");
    v.erase(NVSDK_NGX_Parameter_DLSS_Exposure_Scale);
    v[pre] = 2.0f;
    check(ok() && f.hdr && i.White(WhiteSource::Exposure) == WhiteSource::Exposure &&
              i.White(WhiteSource::Auto) == WhiteSource::Scene,
          "inputs: non-unit pre-exposure is a hint, Auto still meters without a texture");
    v[pre] = -0.1f;
    check(ok() && !f.hdr && !f.havePreExposure && !i.GameWhite(), "inputs: negative pre-exposure rejected");
    v[pre] = std::numeric_limits<float>::infinity();
    check(ok() && !f.hdr && !f.havePreExposure, "inputs: nonfinite pre-exposure rejected");
    v = base;
    s = normal;
    exposure.Width = 16;
    check(ok() && i.badTexture && !i.texture && i.White(WhiteSource::Exposure) == WhiteSource::Scene,
          "inputs: unexpected exposure extent falls back to scene");
    exposure.Width = 1;
    exposure.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    check(ok() && i.badTexture && f.exposureView == DXGI_FORMAT_UNKNOWN, "inputs: never bind a denied exposure SRV");
    f.inputs.meterFailed = true;
    check(i.White(WhiteSource::Auto) == WhiteSource::Manual && i.White(WhiteSource::Scene) == WhiteSource::Manual,
          "inputs: no scene or game white uses manual EV");
    exposure.Flags = D3D12_RESOURCE_FLAG_NONE;
    check(ok() && i.texture && !i.badTexture, "inputs: exposure resumes next frame");
    f.inputs.meterFailed = true;
    check(i.White(WhiteSource::Scene) == WhiteSource::Exposure && i.White(WhiteSource::Manual) == WhiteSource::Manual,
          "inputs: failed scene meter uses game exposure, never overrides manual");

    depth.Format = DXGI_FORMAT_R32_FLOAT;
    s.depthType = -1;
    v["DLSS.Use.HW.Depth"] = 0u;
    check(ok() && i.depth == NrDepth::Linear && !i.Sky() && !i.Mask() && !i.CanDilate(),
          "inputs: RR linear depth keeps layers without guessing a far endpoint");
    s.depthType = 1;
    check(ok() && i.Sky(), "inputs: RR depth encoding at creation wins over evaluation");
    s.feature = sr;
    s.depthType = -1;
    check(ok() && i.Sky(), "inputs: SR ignores unrelated RR depth metadata");
    depth.Format = DXGI_FORMAT_D32_FLOAT;
    check(ok() && i.depth == NrDepth::None && !i.CanDilate() && i.motion == NrMotion::Scaled,
          "inputs: no device cast support disables typed depth for Adaptive or sky controls");
    for (auto format : { DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                         DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D16_UNORM })
    {
        depth.Format = format;
        const unsigned bit = DepthBit(format);
        check(bit && Read(&p, s, f, describe, bit) == NrBlock::None && i.Sky() && i.depth == NrDepth::Hardware,
              "inputs: the supported depth plane is available");
        check(Read(&p, s, f, describe, 15u ^ bit) == NrBlock::None && i.depth == NrDepth::None,
              "inputs: an unrelated supported depth plane cannot authorize the current format");
        depth.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        check(Read(&p, s, f, describe, bit) == NrBlock::None && i.depth == NrDepth::None,
              "inputs: DENY_SHADER_RESOURCE takes precedence over typed casting");
        depth.Flags = D3D12_RESOURCE_FLAG_NONE;
    }
    depth.Format = DXGI_FORMAT_R32_FLOAT;
    depth.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    check(ok() && i.depth == NrDepth::None && !i.Mask(), "inputs: denied depth disables all extra depth reads");
    depth.Flags = D3D12_RESOURCE_FLAG_NONE;
    v.erase(depthKey);
    v[NVSDK_NGX_Parameter_DepthHighRes] = typed(displayZ);
    check(read() == NrBlock::Depth, "inputs: SR never borrows RR-specific guides");
    s = normal;
    check(ok() && i.highResDepth && f.guideWidth == 3840 && f.motionWidth == 2560 &&
              f.motionHeight == 1440 && f.depthBaseX == 0, "inputs: RR display depth preserves render-sized motion");
    v.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
    v.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
    s.renderWidth = s.renderHeight = 0;
    check(ok() && i.renderWidth == 2560 && i.renderHeight == 1440 && i.inferredRender &&
              f.guideWidth == 3840 && i.motion == NrMotion::Scaled,
          "inputs: declared low-res motion recovers render extent independently of RR display depth");
    s = normal;
    displayZ.Height = 2159;
    check(read() == NrBlock::Depth, "inputs: reject mismatched backup depth");
    displayZ.Height = 2160;
    v.erase(NVSDK_NGX_Parameter_DepthHighRes);
    check(read() == NrBlock::Depth, "inputs: no depth leaves DLSS untouched");
    v = base;
    v.erase(mvKey);
    check(read() == NrBlock::Motion, "inputs: no motion leaves DLSS untouched");
    v = base;
    v.erase(out);
    check(read() == NrBlock::Output, "inputs: no output leaves DLSS untouched");
    v = base;
    v.erase(scaleY);
    check(ok() && i.motion == NrMotion::NoScale && !i.CanDilate() && i.Sky(),
          "inputs: motion scale missing on one axis, depth-only tracking");
    v[scaleY] = 0.0f;
    check(ok() && i.motion == NrMotion::BadScale && f.mvScaleY == 0.0f, "inputs: zero scale never reprojects");
    v[scaleY] = std::numeric_limits<float>::quiet_NaN();
    check(ok() && i.motion == NrMotion::BadScale && std::isfinite(f.mvScaleY),
          "inputs: nonfinite motion scale cannot reach model");
    v = base;
    motion.Format = DXGI_FORMAT_R16G16_SNORM;
    check(ok() && i.CanDilate() && f.mvScaleY < 0, "inputs: signed normalized vectors with explicit scales");
    motion.Format = DXGI_FORMAT_R16G16_UNORM;
    check(ok() && i.motion == NrMotion::Unreadable && !i.CanDilate(), "inputs: no invented unsigned vector bias");
    motion.Format = DXGI_FORMAT_R16G16_FLOAT;
    motion.Width = 2496;
    check(ok() && i.motion == NrMotion::UncertainSize && f.motionWidth == 2496, "inputs: clipped motion cannot track");
    motion.Width = 2560;
    s.createFlags = -1;
    motion.Width = 4096;
    motion.Height = 2304;
    check(ok() && i.motion == NrMotion::UncertainSize, "inputs: padded motion ambiguous without metadata");
    motion.Width = 3840;
    motion.Height = 2160;
    check(ok() && !f.lowResMotion && f.motionWidth == 3840 && i.motion == NrMotion::Scaled && i.inferredMotion,
          "inputs: display-size motion inferred");
    check(i.renderScale && i.StepX(f.mvScaleX) == 1.0f && i.StepY(f.mvScaleY) == -1.0f &&
              f.mvScaleX == 2560 && f.mvScaleY == -1440,
          "inputs: motion scale in render pixels on a display-size guide does not shrink reprojection");
    v[scaleX] = 3840.0f;
    v[scaleY] = -2160.0f;
    check(ok() && !i.renderScale && i.StepX(f.mvScaleX) == 1.0f && i.StepY(f.mvScaleY) == -1.0f,
          "inputs: explicit display scale is preserved");
    v[scaleX] = 2560.0f;
    check(ok() && !i.renderScale && i.StepY(f.mvScaleY) == -1.0f,
          "inputs: a single matching axis never changes the scale convention");
    v[scaleX] = 1280.0f;
    v[scaleY] = -720.0f;
    check(ok() && i.renderScale && i.StepX(f.mvScaleX) == 0.5f && i.StepY(f.mvScaleY) == -0.5f,
          "inputs: signed half-render scales preserve normalized units");
    v = base;
    motion.Width = 2560;
    motion.Height = 1440;
    s.outWidth = s.outHeight = s.renderWidth = s.renderHeight = 0;
    v.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
    v.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
    check(ok() && i.inferredOutput && i.inferredRender && f.guideWidth == 2560 && f.width == 3840,
          "inputs: infer pairs of dimensions from the available texture extent");
    v[NVSDK_NGX_Parameter_OutWidth] = 3840u;
    v[NVSDK_NGX_Parameter_OutHeight] = 2160;
    check(ok() && !i.inferredOutput && f.width == 3840, "inputs: evaluation dimensions before texture extents");
    s = normal;
    v = base;
    v[NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X] = 12u;
    check(read() == NrBlock::Layout, "inputs: declared render rectangle cannot overrun depth");
    depth.Width += 12;
    check(ok() && f.depthBaseX == 12 && f.guideWidth == 2560, "inputs: nonzero depth subrect");
    depth.Width -= 12;
    v = base;
    v[NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X] = -1;
    check(read() == NrBlock::Layout, "inputs: negative signed offset cannot write at the origin");
    v = base;
    v[NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y] = 0xffffffffu;
    check(read() == NrBlock::Layout, "inputs: oversized unsigned depth offset is rejected");
    v = base;
    v[NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y] = 1440u;
    check(read() == NrBlock::Layout, "inputs: reject motion offset outside the texture");
    v = base;
    color.Flags = D3D12_RESOURCE_FLAG_NONE;
    check(read() == NrBlock::Writable, "inputs: skip non-writable output");
    color.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    color.Format = DXGI_FORMAT_R16_FLOAT;
    check(read() == NrBlock::Format, "inputs: skip unknown colour format");
    color.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    color.SampleDesc.Count = 2;
    check(read() == NrBlock::Layout, "inputs: reject multisampling");
    color.SampleDesc.Count = 1;
    v[out] = static_cast<void*>(&color);
    v["DLSSD.Output"] = v[out];
    v.erase(out);
    check(ok() && i.Sky() && i.CanDilate() && i.texture && !i.Inferred(),
          "inputs: full recovery through untyped RR output alias");
}
} // namespace NrInputTest
