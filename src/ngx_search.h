#pragma once

#include <windows.h>
#include <cwchar>
#include "nvsdk_ngx_defs.h"

// One synchronous Init call. The original list and strings belong to the host.
struct NgxSearch
{
    static constexpr unsigned capacity = 64;
    const wchar_t* paths[capacity + 2];
    NVSDK_NGX_FeatureCommonInfo info{};

    static size_t Trimmed(const wchar_t* s)
    {
        size_t n = wcslen(s);
        while (n > 3 && (s[n - 1] == L'\\' || s[n - 1] == L'/')) --n;
        return n;
    }

    void Append(unsigned& count, const wchar_t* folder)
    {
        if (!folder || !*folder) return;
        const size_t n = Trimmed(folder);
        for (unsigned i = 0; i < count; ++i)
            if (paths[i] && Trimmed(paths[i]) == n &&
                CompareStringOrdinal(paths[i], int(n), folder, int(n), TRUE) == CSTR_EQUAL)
                return;
        paths[count++] = folder;
    }

    const NVSDK_NGX_FeatureCommonInfo* Extend(const NVSDK_NGX_FeatureCommonInfo* original,
                                             unsigned version, const wchar_t* caller, const wchar_t* local)
    {
        if (version < 0x12 || version > NVSDK_NGX_Version_API) return original;
        const auto list = original ? original->PathListInfo : NVSDK_NGX_PathListInfo{};
        if (list.Length > capacity || (list.Length && !list.Path)) return original;
        unsigned count = list.Length;
        for (unsigned i = 0; i < count; ++i) paths[i] = list.Path[i];
        // The driver derives an implicit directory from Init's caller. Keep that
        // module ahead of our fallback even when the call goes through dxgi.
        Append(count, caller);
        Append(count, local);
        if (count == list.Length) return original;
        info = {};
        info.PathListInfo = { paths, count };
        if (original && version >= 0x13) info.InternalData = original->InternalData;
        if (original && version >= 0x14) info.LoggingInfo = original->LoggingInfo;
        return &info;
    }
};
