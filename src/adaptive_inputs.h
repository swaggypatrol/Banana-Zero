#pragma once
#include "adaptive_shared.h"
#include "material_inputs.h"
#include "late_pair.h"
#include "late_sl.h"
#include <cmath>

namespace Adaptive {
using NrMaterial::Guide;
struct Inputs {
    Guide v[AD_COUNT]{};
    unsigned bits{},fx{},flags{},inlineCount{};
    bool has(unsigned i) const {return v[i].resource!=nullptr;}
};
enum Kind { Colour, Scalar, Motion, Vector, Normal, Four, PackedRay, Distance, Opacity };
inline bool Accept(DXGI_FORMAT format,Kind kind)
{
    if(format==DXGI_FORMAT_R16_TYPELESS)return false;
    auto fmt=NrNgx::TypedFormat(format);
    const bool four=fmt==DXGI_FORMAT_R16G16B16A16_FLOAT || fmt==DXGI_FORMAT_R32G32B32A32_FLOAT;
    switch(kind) {
    case Motion:return NrNgx::MotionView(format)!=DXGI_FORMAT_UNKNOWN;
    case Normal:return four || NrMaterial::UNorm(fmt) || fmt==DXGI_FORMAT_R8G8B8A8_SNORM || fmt==DXGI_FORMAT_R16G16B16A16_SNORM;
    case Scalar:return NrMaterial::Scalar(fmt);
    case Opacity:return NrMaterial::Scalar(fmt)||NrMaterial::Color(fmt);
    case Distance:return fmt==DXGI_FORMAT_R32_FLOAT || fmt==DXGI_FORMAT_R16_FLOAT;
    case Four:return four || NrMaterial::UNorm(fmt);
    case Vector:case PackedRay:return four;
    default:return NrMaterial::Color(fmt);
    }
}
// Every resource is borrowed from *this* NGX call, or the synchronous outer
// SL call with matching command list. No lookup by bare pointer or tag age.
inline Inputs Read(const auto* p,const NrSource& src,const Frame& f,const NrMaterial::Inputs& m,
                   const BorrowedSL* sl,auto desc)
{
    Inputs a{};
    auto& v=a.v;
    if(!p || !NrNgx::ValidSize(f.inputs.renderWidth,f.inputs.renderHeight))return a;
    const bool rr=src.feature==NVSDK_NGX_Feature_RayReconstruction;
    const unsigned w=f.inputs.renderWidth,h=f.inputs.renderHeight;
    a.bits=m.bits;
    v[7]=m.diffuse;v[8]=m.specular;v[5]=m.normals;v[6]=m.roughness;v[42]=m.hit;v[58]=m.sss;
    auto take=[&](unsigned id,Kind k,ID3D12Resource* r,unsigned x,unsigned y,bool explicitRect) {
        if(!r || r==f.output || r==f.depth || r==f.motion || r==f.exposure)return false;
        const auto d=desc(r);
        if(!NrNgx::Readable(d) || !Accept(d.Format,k) || x>=d.Width || y>=d.Height ||
           w>d.Width-x || h>d.Height-y || (!explicitRect && (w!=d.Width-x || h!=d.Height-y)))return false;
        v[id]={r,NrNgx::TypedFormat(d.Format),x,y};return true;
    };
    auto bind=[&](unsigned id,Kind k,const char* name=nullptr,const char* x=nullptr,const char* y=nullptr){
        if(a.has(id))return;
        auto* r=name?NrNgx::Resource(p,name):nullptr;
        if(r && take(id,k,r,x?NrNgx::Offset(p,x):0,y?NrNgx::Offset(p,y):0,x && f.renderSubrectGiven))return;
        if(!sl || id>=69)return;
        auto& tag=sl->tag[id];
        if((tag.w || tag.h) && (tag.w!=w || tag.h!=h))return;
        if(take(id,k,tag.texture,tag.x,tag.y,tag.w==w && tag.h==h))++a.inlineCount;
    };
    // SR is allowed to consume genuine hints too, but it never probes a
    // private RR parameter block for G-buffer data.
    bind(3,Colour,NVSDK_NGX_Parameter_Color,NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
                   NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
    if(!a.has(3) && rr)bind(3,Colour,"DLSSD.Color","DLSS.Input.Color.Subrect.Base.X","DLSS.Input.Color.Subrect.Base.Y");
    bind(7,Colour); bind(8,Colour);
    if(!a.has(5) && !a.has(6)) {
        bind(14,Normal);
        if(a.has(14)) {v[5]=v[14];v[14]={};a.bits|=NR_MAT_PACKED|NR_MAT_ROUGHNESS;}
    }
    bind(5,Normal);
    if(!(a.bits&NR_MAT_PACKED))bind(6,Scalar);
    if(a.has(5))a.bits|=NR_MAT_NORMALS|(NrMaterial::UNorm(v[5].view)?NR_MAT_UNSIGNED:0u);
    if(a.has(6) && v[6].resource!=v[5].resource)a.bits|=NR_MAT_ROUGHNESS;
    else v[6]={};
    if(a.has(7))a.bits|=NR_MAT_DIFFUSE;
    if(a.has(8))a.bits|=NR_MAT_SPECULAR;
    if(a.bits&NR_MAT_PACKED)a.flags|=AD_PACKED;
    if(a.bits&NR_MAT_UNSIGNED)a.flags|=AD_UNSIGNED;

    bind(10,Motion,NVSDK_NGX_Parameter_GBuffer_SpecularMvec);
    bind(11,Scalar,NVSDK_NGX_Parameter_DLSS_DisocclusionMask,NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_X,
                   NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_Y);
    bind(12,Colour);
    bind(21,Scalar);bind(22,Scalar);bind(24,Scalar);bind(25,Scalar);
    bind(26,Scalar,NVSDK_NGX_Parameter_IsParticleMask);
    bind(27,Scalar,NVSDK_NGX_Parameter_TransparencyMask);
    bind(28,Scalar,NVSDK_NGX_Parameter_AnimatedTextureMask);
    bind(29,Scalar,NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
        NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y);
    bind(30,Distance,NVSDK_NGX_Parameter_RayTracingHitDistance);
    bind(31,Motion,NVSDK_NGX_Parameter_MotionVectorsReflection);
    bind(32,Vector,rr?NVSDK_NGX_Parameter_Position_ViewSpace:nullptr);
    bind(33,Scalar);bind(35,Colour);bind(36,Scalar);bind(37,Scalar);
    bind(51,Colour,"DLSS.TransparencyLayer","DLSS.TransparencyLayer.Subrect.Base.X","DLSS.TransparencyLayer.Subrect.Base.Y");
    bind(52,Opacity,"DLSS.TransparencyLayerOpacity","DLSS.TransparencyLayerOpacity.Subrect.Base.X","DLSS.TransparencyLayerOpacity.Subrect.Base.Y");
    if(a.has(51)&&Accept(v[51].view,Four))a.flags|=AD_LAYER_ALPHA;
    // The RR plugin sets these texture parameters, including null clears,
    // on each invocation. Bases are optional and apply to that guide alone.
#define BZ_RR(ID,K,KEY) bind(ID,K,rr?"DLSSD." KEY:nullptr,"DLSSD." KEY ".Subrect.Base.X","DLSSD." KEY ".Subrect.Base.Y")
    BZ_RR(38,Colour,"ReflectedAlbedo");
    BZ_RR(39,Colour,"ColorBeforeParticles"); BZ_RR(40,Colour,"ColorBeforeTransparency");
    BZ_RR(41,Colour,"ColorBeforeFog"); BZ_RR(42,Distance,"SpecularHitDistance");
    BZ_RR(43,PackedRay,"SpecularRayDirectionHitDistance");BZ_RR(44,Vector,"SpecularRayDirection");
    BZ_RR(45,Distance,"DiffuseHitDistance"); BZ_RR(46,PackedRay,"DiffuseRayDirectionHitDistance");
    BZ_RR(47,Vector,"DiffuseRayDirection");bind(49,Distance);
    BZ_RR(55,Colour,"ColorAfterParticles"); BZ_RR(56,Colour,"ColorAfterTransparency");
    BZ_RR(57,Colour,"ColorAfterFog"); BZ_RR(58,Scalar,"ScreenSpaceSubsurfaceScatteringGuide");
    BZ_RR(59,Colour,"ColorBeforeScreenSpaceSubsurfaceScattering");BZ_RR(60,Colour,"ColorAfterScreenSpaceSubsurfaceScattering");
    BZ_RR(61,Scalar,"ScreenSpaceRefractionGuide");
    BZ_RR(62,Colour,"ColorBeforeScreenSpaceRefraction"); BZ_RR(63,Colour,"ColorAfterScreenSpaceRefraction");
    BZ_RR(64,Scalar,"DepthOfFieldGuide");
    BZ_RR(65,Colour,"ColorBeforeDepthOfField"); BZ_RR(66,Colour,"ColorAfterDepthOfField");
    BZ_RR(68,Scalar,"ResponsivityMask");
#undef BZ_RR
    if(a.has(42)||a.has(43))a.bits|=NR_MAT_HIT;
    if(a.has(58)||a.has(59))a.bits|=NR_MAT_SSS;
    // Remove a colour alias instead of treating the scene itself as a mask.
    if(a.has(3))for(unsigned id:{5u,6u,7u,8u,12u,14u,35u,38u,39u,40u,41u,51u,59u,62u,65u})
        if(v[id].resource==v[3].resource)v[id]={};
    if(!a.has(7))a.bits&=~NR_MAT_DIFFUSE;
    if(!a.has(8))a.bits&=~NR_MAT_SPECULAR;
    if(!a.has(5)){a.bits&=~(NR_MAT_NORMALS|NR_MAT_UNSIGNED|NR_MAT_PACKED);a.flags&=~(AD_PACKED|AD_UNSIGNED);}
    if(!(a.bits&NR_MAT_PACKED) && !a.has(6))a.bits&=~NR_MAT_ROUGHNESS;
    auto pair=[&](unsigned before,unsigned after){return a.has(before)&&(a.has(after)||a.has(3));};
    if(a.has(11)||a.has(33))a.fx|=1;
    if(a.has(68)||a.has(29)||a.has(36)||a.has(28))a.fx|=2;
    if(a.has(27)||a.has(37)||(a.has(51)&&(a.flags&AD_LAYER_ALPHA))||a.has(52)||pair(35,3)||pair(40,56))a.fx|=4;
    if(a.has(26)||pair(39,55)||pair(41,57))a.fx|=8;
    if(a.has(61)||pair(62,63)||a.has(64)||pair(65,66))a.fx|=16;
    if(a.has(10)||a.has(31)||a.has(38)||a.has(42)||a.has(43)||a.has(25))a.fx|=32;
    if(a.has(12))a.fx|=64;
    if(a.has(58)||pair(59,60))a.fx|=128;
    if((a.fx&0xde) || a.has(25))a.bits|=NR_MAT_EFFECT;
    if(a.has(3))a.flags|=AD_SIGNALS;
    if(!(a.bits&NR_MAT_PRIMARY))a.flags|=AD_ONLY_FX;
    return a;
}
inline bool GoodMotion(float x,float y)
{
    return std::isfinite(x)&&std::isfinite(y)&&fabsf(x)>1e-9f&&fabsf(y)>1e-9f&&fabsf(x)<=8.f&&fabsf(y)<=8.f;
}
inline bool ValidCamera(const LatePair::Camera& cam,const Frame& f)
{
    if(!cam.present || !f.inputs.Sky() || cam.inverted!=int(f.depthInverted) || cam.ortho!=0)return false;
    for(int i=0;i<16;++i)if(!std::isfinite(cam.clip[i]) || !std::isfinite(cam.inverse[i]) ||
        fabsf(cam.clip[i])>1e6f || fabsf(cam.inverse[i])>1e6f)return false;
    // Paired inverse catches default/zero matrices, corrupt or mismatched constants.
    for(int i=0;i<4;++i)for(int j=0;j<4;++j){
        double z=0;
        for(int k=0;k<4;++k)z+=double(cam.clip[4*i+k])*cam.inverse[4*k+j];
        if(std::abs(z-double(i==j))>.025)return false;
    }
    return true;
}
struct Continuity {
    uint64_t ticket{},record{},key{},tick{};
    unsigned id{},view{},frame{};
    bool numbered{},stored{};
    float jx{},jy{};
};
inline bool Continuous(const Continuity& prev,const Continuity& now,bool cut)
{
    return !cut && prev.stored && now.stored && now.id==prev.id && now.ticket==prev.ticket+1 &&
        now.record==prev.record+1 && now.numbered==prev.numbered && (!now.numbered ||
        (now.view==prev.view && now.frame==prev.frame+1u)) && now.key==prev.key && now.tick>=prev.tick &&
        now.tick-prev.tick<200;
}
} // namespace Adaptive
