#pragma once
#include "late_sl.h"
#include <sl.h>

// Only a typed texture submitted for the same numbered frame can participate.
// A clear or malformed record for the same role cancels the in-flight pair.
inline void ObserveUIBatch(const sl::ResourceTag* tags,uint32_t count,void* list,unsigned frame,unsigned view)
{
    if(!tags || count>128 || !count || !list)return;
    for(unsigned i=0;i<count;++i)
    {
        const auto& t=tags[i];
        if(t.structType!=sl::ResourceTag::s_structType||t.structVersion!=1)
        {
            NrUITag({list,nullptr,frame,view,0,0,0,0,true});
            return;
        }
        if(t.type!=sl::kBufferTypeHUDLessColor && t.type!=sl::kBufferTypeUIAlpha &&
           t.type!=sl::kBufferTypeUIColorAndAlpha && t.type!=sl::kBufferTypeBidirectionalDistortionField)continue;
        const auto* r=t.resource;
        const bool valid=r && r->structVersion==1 && r->structType==sl::Resource::s_structType &&
            r->type==sl::ResourceType::eTex2d && r->native && !r->next && !t.next &&
            t.lifecycle==sl::eValidUntilPresent && !t.extent.left && !t.extent.top;
        if(!r||!r->native)
        {
            // Some integrations clear the optional channel they do not use.
            // A clear must still cancel data already submitted for that role.
            if(t.type!=sl::kBufferTypeBidirectionalDistortionField)
                NrUITag({list,nullptr,frame,view,unsigned(t.type),0,0,0,false});
            continue;
        }
        NrUITag({list,valid?static_cast<ID3D12Resource*>(r->native):nullptr,frame,view,unsigned(t.type),
                 valid?r->state:0u,t.extent.width,t.extent.height,!valid||t.type==sl::kBufferTypeBidirectionalDistortionField});
    }
}

// Parse only public v1 tags. Silence is preferable to guessing an array stride.
// Multiple viewports, secondary views and nested calls never inherit a parent's key.
inline void InlineGuides(BorrowedSL& out,const sl::BaseStructure** inputs,uint32_t count)
{
    // The caller owns these until slEvaluateFeature returns. Never look up
    // unnumbered, asynchronous, differently typed or writable game views.
    if(!inputs || count>128)return;
    bool seen[69]{};
    for(unsigned i=0;i<count;++i)
    {
        const auto* input=inputs[i];
        if(!input || input->structType!=sl::ResourceTag::s_structType || input->structVersion!=1)continue;
        const auto& t=*static_cast<const sl::ResourceTag*>(input);
        if(t.type>=69)continue;
        if(seen[t.type]) {out.tag[t.type]={};continue;}
        seen[t.type]=true;
        const auto* r=t.resource;
        if(!r || r->structType!=sl::Resource::s_structType || r->structVersion!=1 || r->next || t.next ||
           r->type!=sl::ResourceType::eTex2d || !r->native || r->view || r->memory ||
           (t.lifecycle!=sl::eValidUntilEvaluate && t.lifecycle!=sl::eValidUntilPresent) ||
           !(r->state&D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
           (r->state&~unsigned(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|
                   D3D12_RESOURCE_STATE_COPY_SOURCE|D3D12_RESOURCE_STATE_DEPTH_READ)))continue;
        out.tag[t.type]={static_cast<ID3D12Resource*>(r->native),t.extent.left,t.extent.top,t.extent.width,t.extent.height};
    }
}
inline LateScope ScopeFor(sl::Feature feature, const sl::FrameToken& frame, const sl::BaseStructure** inputs,
                          uint32_t count, sl::CommandBuffer* cmd)
{
    if ((feature != sl::kFeatureDLSS && feature != sl::kFeatureDLSS_RR) || !cmd || !inputs || count > 128)
        return {};
    LateScope key{};
    for (unsigned i = 0; i < count; ++i)
        if (inputs[i] && inputs[i]->structType == sl::ViewportHandle::s_structType && inputs[i]->structVersion == 1)
        {
            if (key.valid)
                return {};
            key = {cmd, uint32_t(frame), uint32_t(*static_cast<const sl::ViewportHandle*>(inputs[i])), true};
        }
    return key;
}

inline bool DirectSample(const sl::ResourceTag* tags, uint32_t count, SlInputSample& sample)
{
    if (!tags || !count || count > 128) return false;
    sample.count = count;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto& t = tags[i];
        if (t.structVersion != 1 || t.structType != sl::ResourceTag::s_structType) return false;
        const auto* r = t.resource;
        if (!r || !r->native) continue;
        const bool zero=!r->structVersion && r->structType==sl::StructType{};
        const bool typed=r->structVersion==1 && r->structType==sl::Resource::s_structType;
        if ((!zero && !typed) || r->next || r->memory || r->view || r->type!=sl::ResourceType::eTex2d || t.next ||
            t.lifecycle!=sl::eOnlyValidNow || r->state==~0u || t.extent.left || t.extent.top) return false;
        switch(t.type)
        {
        case sl::kBufferTypeDepth:
            if (sample.depth) return false;
            sample.depth=reinterpret_cast<uintptr_t>(r->native);
            sample.ds={r->state,t.extent.width,t.extent.height};
            break;
        case sl::kBufferTypeMotionVectors:
            if (sample.motion) return false;
            sample.motion=reinterpret_cast<uintptr_t>(r->native);
            sample.mv={r->state,t.extent.width,t.extent.height};
            break;
        case sl::kBufferTypeHUDLessColor:
        case sl::kBufferTypeBackbuffer:
            if (sample.hud || sample.back) return false;
            if (t.type==sl::kBufferTypeHUDLessColor) sample.hud=r->native;
            else sample.back=r->native;
            sample.state=r->state;
            sample.width=t.extent.width;
            sample.height=t.extent.height;
            break;
        default:
            return false;
        }
    }
    return (sample.hud && count==3 && sample.motion && sample.depth) || (sample.back && count<=2 && !sample.motion && !sample.depth);
}

inline bool InspectHudless(const sl::ResourceTag* tags, uint32_t count, LateTag& info)
{
    if (!tags || !count || count > 128)
        return false;
    const sl::ResourceTag* hud = nullptr;
    void* back = nullptr;
    bool fieldSeen = false;
    for (unsigned i = 0; i < count; ++i)
    {
        const auto& t = tags[i];
        if (t.structVersion != 1 || !(t.structType == sl::ResourceTag::s_structType))
            return false;
        auto* r = t.resource;
        if (t.type == sl::kBufferTypeBidirectionalDistortionField)
        {
            info.ambiguous |= fieldSeen;
            fieldSeen = true;
            if (!r) continue; // optional channel cleared
            if (r->structVersion != 1 || r->structType != sl::Resource::s_structType)
            {
                info.ambiguous = true;
                continue;
            }
            if (!r->native) continue;
            info.distorted = true;
            // Only signed UV offsets with no PrecisionInfo / custom view or subrect.
            if (r->type == sl::ResourceType::eTex2d && !r->next && !r->memory && !r->view &&
                !t.next && !t.extent.left && !t.extent.top &&
                (t.lifecycle == sl::eOnlyValidNow || t.lifecycle == sl::eValidUntilPresent))
            {
                info.field = static_cast<ID3D12Resource*>(r->native);
                info.fieldState = r->state;
                info.fieldWidth = t.extent.width;
                info.fieldHeight = t.extent.height;
            }
            continue;
        }
        if (!r || r->structVersion != 1 || !(r->structType == sl::Resource::s_structType) ||
            !r->native || r->type != sl::ResourceType::eTex2d)
            continue;
        if (t.type == sl::kBufferTypeHUDLessColor)
        {
            info.ambiguous |= hud != nullptr || t.next != nullptr || r->next != nullptr;
            hud = &t;
        }
        if (t.type == sl::kBufferTypeBackbuffer)
        {
            info.ambiguous |= back != nullptr;
            back = r->native;
        }
        info.ui |= t.type == sl::kBufferTypeUIColorAndAlpha || t.type == sl::kBufferTypeUIAlpha;
    }
    if (!hud)
        return false;
    info.color = static_cast<ID3D12Resource*>(hud->resource->native);
    info.state = hud->resource->state;
    info.volatileNow = hud->lifecycle == sl::eOnlyValidNow;
    info.backbuffer = back == info.color;
    info.ambiguous |= back && !info.backbuffer;
    info.x = hud->extent.left;
    info.y = hud->extent.top;
    info.width = hud->extent.width;
    info.height = hud->extent.height;
    return true;
}
