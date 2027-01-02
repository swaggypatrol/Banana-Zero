#pragma once

#include <windows.h>
#include <cwchar>
#include <new>
#include "nvsdk_ngx_defs.h"

// Build a candidate without touching the host's strings. Only a changed
// candidate needs an immutable snapshot for the lifetime of the device.
struct NgxSearch
{
    static constexpr unsigned capacity = 64;
    static constexpr bool Supported(unsigned v) { return v >= 0x12 && v <= 0x15 && v <= NVSDK_NGX_Version_API; }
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
        if (!Supported(version)) return original;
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

// Init_Ext and Init_ProjectID may be called repeatedly or on different
// devices. Never replace strings while an earlier caller could still use
// them. Logging callbacks and InternalData remain opaque host-owned values.
struct NgxPathStore
{
    struct Entry
    {
        NgxSearch search;
        wchar_t* strings{};
        const void* device{};
        Entry* next{};
        bool deferred{};
        ~Entry() { delete[] strings; }
    };
    Entry* first{};
    SRWLOCK lock = SRWLOCK_INIT;

    static Entry* Copy(const NgxSearch& candidate, const void* device)
    {
        const auto list = candidate.info.PathListInfo;
        size_t count = 0;
        for (unsigned i = 0; i < list.Length; ++i)
            if (list.Path[i]) count += wcslen(list.Path[i]) + 1;
        auto* item = new (std::nothrow) Entry;
        if (!item) return nullptr;
        auto* dst = item->strings = new (std::nothrow) wchar_t[count];
        if (!dst) { delete item; return nullptr; }
        item->device = device;
        item->search.info = candidate.info;
        item->search.info.PathListInfo.Path = item->search.paths;
        for (unsigned i = 0; i < list.Length; ++i)
        {
            const auto* src = list.Path[i];
            item->search.paths[i] = src ? dst : nullptr;
            if (!src) continue;
            const auto n = wcslen(src) + 1;
            wmemcpy(dst, src, n);
            dst += n;
        }
        return item;
    }

    void Commit(Entry* entry, bool success)
    {
        if (!entry) return;
        if (!success) { delete entry; return; }
        AcquireSRWLockExclusive(&lock);
        entry->next = first;
        first = entry;
        ReleaseSRWLockExclusive(&lock);
    }

    // The SDK keeps its shared state on nonzero output. Keep the strings
    // too, without assuming a count per Init. The final call may come from
    // a different device. A new Init on a reused pointer gets its own entry.
    void Close(const void* device, bool pending = false)
    {
        for (Entry** link = &first; *link;)
        {
            auto* item = *link;
            if (device && pending)
            {
                if (item->device == device) item->deferred = true;
                link = &item->next;
                continue;
            }
            if (device && item->device != device && !item->deferred) { link = &item->next; continue; }
            *link = item->next;
            delete item;
        }
    }
};
