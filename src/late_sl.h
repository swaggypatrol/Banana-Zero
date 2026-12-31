#pragma once

// Small value-only boundary. Tag pointers are borrowed only for the duration of the
// synchronous Streamline call. Never keep a token, a tag or a pointer to a game image.
#include <d3d12.h>
#include <cstdint>
#include <atomic>
#include <dxgi1_4.h>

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
inline bool KnownPresentationImage(ID3D12Resource* image)
{
    UINT bytes=sizeof(UINT);
    UINT mark{};
    return SUCCEEDED(image->GetPrivateData(kPresentationImage,&bytes,&mark)) && bytes==sizeof(mark) && mark==1u;
}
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
            const UINT mark=1;
            if (!KnownPresentationImage(image))
                fresh=SUCCEEDED(image->SetPrivateData(kPresentationImage,sizeof(mark),&mark));
            image->Release();
        }
        chain3->Release();
    }
    busy=false;
    return fresh;
}
