#pragma once

// D3D12 multi-list variant. Learn only from the *same barrier call* as a
// HUD-less texture becoming a copy source. The second colour attachment must
// be returning from copy source to render target. This is only a candidate.
// It must still match both the live SL tag and several image comparisons.
#include <d3d12.h>
#include <cstdint>
#include "list_state.h"

namespace LatePair
{
struct Camera
{
    uint32_t frame{}, view{}, version{};
    float scaleX{}, scaleY{};
    int inverted{}, reset{}, jittered{}, included{}, threeD{}, ortho{}, dilated{};
    bool present{};
    float jitterX{},jitterY{},invalidMV{},clip[16]{},inverse[16]{};
};
inline SRWLOCK cameraLock = SRWLOCK_INIT;
inline Camera cameras[64]{};
inline unsigned Slot(unsigned frame, unsigned view) { return (frame + 13u*view) % 64u; }
inline void Store(const Camera& c)
{
    if (!TryAcquireSRWLockExclusive(&cameraLock)) return;
    cameras[Slot(c.frame,c.view)]=c;
    ReleaseSRWLockExclusive(&cameraLock);
}
inline Camera Find(unsigned frame, unsigned view)
{
    if (!TryAcquireSRWLockShared(&cameraLock)) return {};
    const auto c=cameras[Slot(frame,view)];
    ReleaseSRWLockShared(&cameraLock);
    return c.frame==frame && c.view==view ? c : Camera{};
}

struct Hint
{
    unsigned serial{}, width{}, height{};
};
struct Candidate
{
    ID3D12GraphicsCommandList* list{};
    uint64_t epoch{};
    uintptr_t id{};
    ID3D12Resource* attachment{};
    unsigned serial{};
    void Drop()
    {
        auto* r=attachment;
        *this={};
        if (r) r->Release();
    }
};
struct Borrowed
{
    ID3D12Resource* image{};
    Borrowed()=default;
    Borrowed(const Borrowed&)=delete;
    Borrowed& operator=(const Borrowed&)=delete;
    ~Borrowed() { if (image) image->Release(); }
};
inline thread_local Candidate pending{};
inline thread_local Hint interest{};
inline void Stop(ID3D12GraphicsCommandList* list)
{
    if (pending.list==list) pending.Drop();
}
inline void Begin(unsigned serial=0, unsigned width=0, unsigned height=0)
{
    if (pending.attachment) pending.Drop();
    interest={serial,width,height};
}
inline bool Take(Borrowed& out, void* cmd, void* hud,uint64_t epoch,unsigned serial)
{
    const bool good=epoch && serial && pending.epoch==epoch && pending.list==cmd &&
        pending.id==reinterpret_cast<uintptr_t>(hud) && pending.serial==serial && pending.attachment;
    if (good)
    {
        out.image=pending.attachment;
        pending.attachment=nullptr;
    }
    pending.Drop();
    return good;
}
inline bool Matching(const D3D12_RESOURCE_DESC& d, const Hint& h)
{
    return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width==h.width && d.Height==h.height &&
        d.SampleDesc.Count==1 && d.MipLevels==1 && d.DepthOrArraySize==1 &&
        (d.Format==DXGI_FORMAT_R10G10B10A2_UNORM || d.Format==DXGI_FORMAT_R16G16B16A16_FLOAT ||
         d.Format==DXGI_FORMAT_R8G8B8A8_UNORM || d.Format==DXGI_FORMAT_B8G8R8A8_UNORM);
}
// A new barrier in the same recording cancels any pending pair. A single
// temporary reference is held until SL uses it, another barrier, Close or
// Reset. Never keep a game image for the next frame. No GPU work here.
inline void Observe(ID3D12GraphicsCommandList* list,UINT count,const D3D12_RESOURCE_BARRIER* bs)
{
    Stop(list);
    if (!interest.serial || count<2 || !bs || count>256) return;
    ID3D12Resource* hud{};
    ID3D12Resource* attachment{};
    DXGI_FORMAT fmt=DXGI_FORMAT_UNKNOWN;
    for (unsigned j=0;j<count;++j)
    {
        const auto& b=bs[j];
        if (b.Type==D3D12_RESOURCE_BARRIER_TYPE_ALIASING) return;
        if (b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        const auto& t=b.Transition;
        auto* r=t.pResource;
        if (!r || r==hud || r==attachment) return;
        const bool toSource=t.StateBefore==D3D12_RESOURCE_STATE_COPY_DEST && t.StateAfter==D3D12_RESOURCE_STATE_COPY_SOURCE;
        const bool toRender=t.StateBefore==D3D12_RESOURCE_STATE_COPY_SOURCE && t.StateAfter==D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (!toSource && !toRender) continue;
        const auto d=r->GetDesc();
        if (!Matching(d,interest)) continue;
        if (b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_NONE ||
            (t.Subresource!=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && t.Subresource!=0) ||
            (fmt!=DXGI_FORMAT_UNKNOWN && fmt!=d.Format)) return;
        fmt=d.Format;
        if (toSource)
        {
            if (hud || d.Flags!=(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET|D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return;
            hud=r;
        }
        else
        {
            if (attachment || d.Flags!=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) return;
            attachment=r;
        }
    }
    if (!hud || !attachment || hud==attachment) return;
    const auto epoch=ListStateEpochIfTracked(list);
    if (!epoch) return;
    attachment->AddRef();
    pending={list,epoch,reinterpret_cast<uintptr_t>(hud),attachment,interest.serial};
}
}
