#pragma once

// Small value-only boundary. Tag pointers are borrowed only for the duration of the
// synchronous Streamline call. Never keep a token, a tag or a pointer to a game image.
#include <d3d12.h>
#include <cstdint>
#include <atomic>
#include "display_signal.h"

// Scope-local references never survive the synchronous evaluation.
struct BorrowedSL {
    struct Entry { ID3D12Resource* texture{}; unsigned x{},y{},w{},h{}; };
    Entry tag[69]{};
};
struct LateScope
{
    void* command{};
    unsigned frame{}, viewport{};
    bool valid{};
};
inline thread_local const BorrowedSL* inlineGuides{};
extern thread_local LateScope currentSL;

struct LateTag
{
    void* command{};
    ID3D12Resource* color{};
    unsigned frame{}, viewport{}, state{}, x{}, y{}, width{}, height{};
    bool numbered{}, volatileNow{}, backbuffer{}, ambiguous{}, distorted{}, ui{};
    ID3D12Resource* field{}; // Only from this batch. Never copied to pending frame state.
    unsigned fieldState{}, fieldWidth{}, fieldHeight{};
};
// Some integrations zero the Resource header. The independent D3D12 evidence,
// metadata and pixel checks for such a pair are mandatory.
struct SlInputSample
{
    void* command{};
    void* hud{};
    void* back{};
    uintptr_t depth{}, motion{};
    struct Guide { unsigned state{}, width{}, height{}; } ds, mv;
    unsigned frame{}, viewport{}, width{}, height{}, state{}, count{};
    bool conflict{};
};
void NrSampleDirect(const SlInputSample& sample);
void NrBeforeHudless(const LateTag& tag);
void NrNativeRendering();
struct UITagSample {
    void* list{};
    ID3D12Resource* image{};
    unsigned frame{},viewport{},role{},state{},width{},height{};
    bool invalid{};
};
void NrUITag(const UITagSample&);
inline std::atomic<ID3D12GraphicsCommandList*> uiEndInterest{};
void NrUIBarrier(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*);
void NrUIClose(ID3D12GraphicsCommandList*);

// Some games omit the optional Backbuffer pointer from SL's tag batch. Remember
// actual DXGI buffer membership on that object, never by an address cache that
// would survive ResizeBuffers. No pixels are read, copied or drawn at Present.
inline constexpr GUID kPresentationImage =
    {0xf31acd09,0xca62,0x48d7,{0xad,0x34,0x11,0x14,0x22,0x83,0x9d,0x09}};
inline std::atomic<bool> watchPresentation{};
inline constexpr GUID kLastDisplay =
    {0x56eeca5a,0x0733,0x4705,{0x8c,0x2b,0xf3,0x9e,0x9d,0x70,0xeb,0x13}};
struct Presentation
{
    ULONGLONG tick{};
    UINT chain{},width{},height{},revision{},transfer{};
    DXGI_FORMAT format{};
    bool declared{};
};
template<typename T> inline UINT PresentationId(T* object)
{
    UINT id{},bytes=sizeof(id);
    return SUCCEEDED(object->GetPrivateData(kPresentationImage,&bytes,&id)) && bytes==sizeof(id) ? id : 0;
}
inline bool KnownPresentationImage(ID3D12Resource* image) {return PresentationId(image)!=0;}
inline bool ObservePresentation(IDXGISwapChain* chain, UINT flags)
{
    if (!watchPresentation.load(std::memory_order_relaxed) || !chain || (flags & DXGI_PRESENT_TEST)) return false;
    static thread_local bool busy{};
    if (busy) return false;
    busy=true;
    bool fresh=false;
    IDXGISwapChain3* chain3{};
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) && chain3)
    {
        ID3D12Resource* image{};
        const UINT index=chain3->GetCurrentBackBufferIndex();
        if (SUCCEEDED(chain3->GetBuffer(index,IID_PPV_ARGS(&image))) && image)
        {
            UINT mark=PresentationId(chain3);
            if (!mark)
            {
                static std::atomic<UINT> unique{};
                mark=++unique;
                if (FAILED(chain3->SetPrivateData(kPresentationImage,sizeof(mark),&mark))) mark=0;
            }
            if (mark && PresentationId(image)!=mark)
                fresh=SUCCEEDED(image->SetPrivateData(kPresentationImage,sizeof(mark),&mark));
            ID3D12Device* device{};
            if (mark && SUCCEEDED(image->GetDevice(IID_PPV_ARGS(&device))) && device)
            {
                const auto d=image->GetDesc();
                DXGI_COLOR_SPACE_TYPE space{};
                UINT bytes=sizeof(space);
                Presentation p{GetTickCount64(),mark,UINT(d.Width),d.Height,displayRevision.load()};
                p.format=d.Format;
                p.declared=SUCCEEDED(chain3->GetPrivateData(kDisplaySpace,&bytes,&space)) && bytes==sizeof(space);
                p.transfer=DisplayTransfer(d.Format,p.declared,space);
                // A wrapper may present a different object on the same device.
                // Do not infer its colour from competing presentation chains.
                Presentation old{};
                bytes=sizeof(old);
                const bool match=SUCCEEDED(device->GetPrivateData(kLastDisplay,&bytes,&old)) && bytes==sizeof(old) &&
                                 old.width==p.width && old.height==p.height && old.format==p.format;
                if (match && old.chain!=mark && p.tick-old.tick<500 && old.transfer!=p.transfer)
                    p.transfer=0;
                // Refresh unchanged evidence at most ten times per second.
                // Format, chain and colour changes take effect immediately.
                if (!match || p.chain!=old.chain || p.revision!=old.revision || p.transfer!=old.transfer ||
                    p.declared!=old.declared || p.tick-old.tick>=100)
                    device->SetPrivateData(kLastDisplay,sizeof(p),&p);
                device->Release();
            }
            image->Release();
        }
        chain3->Release();
    }
    busy=false;
    return fresh;
}
