// Test-only caller for nrhost. From an x64 developer prompt at the repo root:
// cl /nologo /O2 /LD /MT /EHsc /std:c++17 /Isdk tests\ngx_caller.cpp /Fe:ngx_caller.dll
// Place this DLL with nvngx_dlss.dll in --snippets, separate from nrhost.exe, dxgi.dll and nvngx_dlssnr.dll.
// Use BZ_TEST_NGX_CALLER=<absolute path to ngx_caller.dll>, optionally BZ_TEST_NGX_PROJECT=1.
#include <windows.h>
#include <d3d12.h>
#include <cstdio>
#include "nvsdk_ngx.h"

extern "C" __declspec(dllexport) NVSDK_NGX_Result __cdecl BzTestNgxInit(
    unsigned long long app, const wchar_t* data, ID3D12Device* device, int version,
    const NVSDK_NGX_FeatureCommonInfo* info)
{
    const HMODULE core = GetModuleHandleW(L"_nvngx.dll");
    if (!core) return NVSDK_NGX_Result_Fail;
    wchar_t setting[2]{};
    const bool project = GetEnvironmentVariableW(L"BZ_TEST_NGX_PROJECT", setting, 2) == 1 && setting[0] == L'1';
    const char* entry = project ? "NVSDK_NGX_D3D12_Init_ProjectID" : "NVSDK_NGX_D3D12_Init_Ext";
    std::printf("NGX caller dispatch: %s\n", entry);
    const auto init = reinterpret_cast<void*>(GetProcAddress(core, entry));
    if (!init) return NVSDK_NGX_Result_Fail;

    // Keep this DLL on the call stack even under /O2. A tail call would make nrhost the caller again.
    using ProjectInit = NVSDK_NGX_Result(__cdecl*)(const char*, int, const char*, const wchar_t*,
                                                    ID3D12Device*, int, const NVSDK_NGX_FeatureCommonInfo*);
    volatile NVSDK_NGX_Result result = project
        ? reinterpret_cast<ProjectInit>(init)("49e438f7-b369-48fa-a35c-3da14f146c58", NVSDK_NGX_ENGINE_TYPE_UNREAL,
                                               "5.4", data, device, version, info)
        : reinterpret_cast<decltype(&BzTestNgxInit)>(init)(app, data, device, version, info);
    return result;
}
