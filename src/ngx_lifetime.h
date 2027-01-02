#pragma once

#include <windows.h>
#include "nvsdk_ngx.h"

// The host controls its own NGX concurrency. Never introduce overlap between
// our private calls and the host calls we can see. Take the driver lock ONLY
// across the API call, never while waiting on the recorder or the menu.
namespace NgxLife
{
// This is the driver export, NOT the one-argument SDK wrapper declared in
// nvsdk_ngx.h. The Windows x64 SDK passes a second 32-bit output by address
// and checks it before disposing its shared library state. Always forward it.
using CoreShutdown1 = NVSDK_NGX_Result (NVSDK_CONV*)(ID3D12Device*, unsigned*);

inline SRWLOCK sessions = SRWLOCK_INIT, driver = SRWLOCK_INIT;
inline thread_local bool inSession{}, inDriver{};

// A reader covers a whole host operation, including restoration of an FG
// parameter. Closing is a writer. No loader callback takes either lock.
// A synchronous callback cannot wait on its own operation to finish.
template<bool closing = false, class F>
NVSDK_NGX_Result Session(const F& fn)
{
    if (inSession || inDriver)
    {
        if constexpr (closing) return NVSDK_NGX_Result_FAIL_Denied;
        else return fn();
    }
    if constexpr (closing) AcquireSRWLockExclusive(&sessions);
    else AcquireSRWLockShared(&sessions);
    inSession = true;
    __try { return fn(); }
    __finally
    {
        inSession = false;
        if constexpr (closing) ReleaseSRWLockExclusive(&sessions);
        else ReleaseSRWLockShared(&sessions);
    }
}

template<bool owned, class F>
NVSDK_NGX_Result Driver(const F& fn)
{
    if (inDriver)
    {
        if constexpr (owned) return NVSDK_NGX_Result_FAIL_Denied;
        else return fn(); // leave any recursion inside the host alone
    }
    if constexpr (owned) AcquireSRWLockExclusive(&driver);
    else AcquireSRWLockShared(&driver);
    inDriver = true;
    __try { return fn(); }
    __finally
    {
        inDriver = false;
        if constexpr (owned) ReleaseSRWLockExclusive(&driver);
        else ReleaseSRWLockShared(&driver);
    }
}

// Retain a normal reference, not a permanent module pin. The host may drop
// its own reference before all the feature and parameter releases finish.
inline HMODULE Retain(HMODULE expected)
{
    HMODULE found{};
    if (!expected || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                         reinterpret_cast<LPCWSTR>(expected), &found)) return nullptr;
    if (found == expected) return found;
    FreeLibrary(found);
    return nullptr;
}
}
