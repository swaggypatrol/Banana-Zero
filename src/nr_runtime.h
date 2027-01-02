#pragma once

#include <windows.h>
#include "nvsdk_ngx.h"
#include "model_config.h"

// Optional data published by NR on its own NGX parameter block. Missing values
// are different from a negative answer. Never retain a callback or an NGX block.
inline NrRuntime ReadNrCaps(const NVSDK_NGX_Parameter* p)
{
    NrRuntime r;
    if (!p) return r;
    const auto read = [&](const char* key, unsigned* output) {
        if (p->Get(key, output) == NVSDK_NGX_Result_Success) return true;
        int v{};
        if (p->Get(key, &v) != NVSDK_NGX_Result_Success) return false;
        *output = unsigned(v);
        return true;
    };
    const auto number = [&](const char* key, unsigned upper) {
        unsigned value{};
        return read(key, &value) && value <= upper ? int(value) : -1;
    };
    r.available = number("DLSSNR.Available", 1);
    r.update = number("DLSSNR.NeedsUpdatedDriver", 1);
    r.major = number("DLSSNR.MinDriverVersionMajor", 99999);
    r.minor = number("DLSSNR.MinDriverVersionMinor", 99999);
    r.initKnown = read("DLSSNR.FeatureInitResult", &r.init);
    return r;
}

// Discover the owner without executing a callback. A capability can contain
// a core trampoline, a data pointer or no callback at all.
inline HMODULE NrStatsOwner(const NVSDK_NGX_Parameter* p, void*& address)
{
    address = nullptr;
    if (!p || p->Get("DLSSNRGetStatsCallback", &address) != NVSDK_NGX_Result_Success || !address)
        return nullptr;
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(address, &region, sizeof(region)) ||
        region.State != MEM_COMMIT || region.Type != MEM_IMAGE ||
        (region.Protect != PAGE_EXECUTE_READ && region.Protect != PAGE_EXECUTE))
        return nullptr;
    return static_cast<HMODULE>(region.AllocationBase);
}

inline bool NrModelIdentity(const wchar_t* name, const ModelCapabilities& caps, bool fromCallback)
{
    if (!name || !*name) return false;
    if (_wcsicmp(name, L"nvngx_dlssnr.dll") == 0) return true;
    // A versioned DLL needs evidence beyond the version number alone.
    return fromCallback && (caps.weightsHt || caps.weightsCcSmall);
}

// A fresh capability must never alias an active block. The previous one
// remains owned until its replacement has succeeded.
inline bool NrFreshCaps(NVSDK_NGX_Parameter* candidate, NVSDK_NGX_Parameter* previous,
                        NVSDK_NGX_Parameter* create, NVSDK_NGX_Parameter* evaluate)
{
    return candidate && candidate != previous && candidate != create && candidate != evaluate;
}

// Only on an owned block populated by a known model. Validate the origin of
// the callback, independently from the overloaded NGX value type.
inline NrRuntime ReadNrStats(NVSDK_NGX_Parameter* p, HMODULE owner)
{
    NrRuntime r = ReadNrCaps(p);
    void* address{};
    if (!owner || NrStatsOwner(p, address) != owner) return r;
    using Callback = NVSDK_NGX_Result (__cdecl*)(NVSDK_NGX_Parameter*);
    r.stats = unsigned(reinterpret_cast<Callback>(address)(p));
    r.statsKnown = true;
    if (r.stats != NVSDK_NGX_Result_Success) return r;
    r.bytesKnown = p->Get(NVSDK_NGX_Parameter_SizeInBytes, &r.bytes) == NVSDK_NGX_Result_Success;
    unsigned v{};
    if (p->Get(NVSDK_NGX_Parameter_OptLevel, &v) == NVSDK_NGX_Result_Success && v <= 0x7fffffff) r.opt = int(v);
    if (p->Get(NVSDK_NGX_Parameter_IsDevSnippetBranch, &v) == NVSDK_NGX_Result_Success && v <= 1) r.dev = int(v);
    return r;
}

struct NrDistortion
{
    ID3D12Resource* image{};
    unsigned x{}, y{}, width{}, height{};
};

inline void BindNrDistortion(NVSDK_NGX_Parameter* p, NrDistortion d = {})
{
    if (!d.image || !d.width || !d.height) d = {};
    p->Set("DLSSNR.BidirectionalDistortionField", d.image);
    p->Set("DLSSNR.BidirectionalDistortionFieldSubrectBaseX", d.x);
    p->Set("DLSSNR.BidirectionalDistortionFieldSubrectBaseY", d.y);
    p->Set("DLSSNR.BidirectionalDistortionFieldSubrectWidth", d.width);
    p->Set("DLSSNR.BidirectionalDistortionFieldSubrectHeight", d.height);
}
