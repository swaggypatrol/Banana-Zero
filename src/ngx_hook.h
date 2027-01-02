#pragma once

// Interception of the game's DLSS calls on the driver's NGX core, _nvngx.dll: CreateFeature, EvaluateFeature and
// ReleaseFeature (D3D12), plus Shutdown and Shutdown1, and optional Init entries for local NR discovery
// (ngx_hook.cpp says how). The calls are counted and logged, and every successful SR/RR evaluation is handed to the
// Neural Rendering pass (nr_dx12.h) with the game's own command list and parameters; nothing about the calls
// themselves changes.

#include <windows.h>
#include "nvsdk_ngx.h"
#include "ngx_lifetime.h"

// From DllMain, once the exports are forwarded: watch for the core to load and patch it the moment it does, or now if
// it is already loaded. Pins this DLL in the process, since the core's export table then leads into it. False if the
// load notification could not be registered; the game then runs without interception.
bool NgxHookStart(HMODULE plugin);

// From DllMain when the process ends normally: the totals per feature.
void NgxHookStop();

// The core whose export table leads here, for its own exports (AllocateParameters, GetCapabilityParameters); nullptr
// while none is patched.
HMODULE NgxCoreModule();

// The game's initialized core owns device state and model discovery. Calls through
// these entries go directly to NGX, outside game feature tracking and native NR detection.
struct NgxOriginals
{
    decltype(&NVSDK_NGX_D3D12_CreateFeature) create{};
    decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate{};
    decltype(&NVSDK_NGX_D3D12_ReleaseFeature) release{};
};
bool NgxGetOriginals(HMODULE core, NgxOriginals& api);

// Only observe exceptions leaving an NGX call on this thread. Never install
// process-wide handlers, swallow the fault or change the game's recovery.
int NgxFault(const char* operation, const EXCEPTION_POINTERS* fault);
template<bool owned, class F>
NVSDK_NGX_Result NgxInvoke(const char* operation, const F& fn)
{
    __try { return NgxLife::Driver<owned>(fn); }
    __except (NgxFault(operation, GetExceptionInformation())) { return NVSDK_NGX_Result_Fail; }
}
