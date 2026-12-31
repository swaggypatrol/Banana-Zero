#pragma once
#include <dxgi1_4.h>
#include <atomic>
inline std::atomic<unsigned> displayRevision{};

// Accepted transfer belongs to this swap chain, not the monitor or process.
inline constexpr GUID kDisplaySpace =
    {0xa911d304,0x74f6,0x436b,{0x9e,0xfd,0xc1,0x47,0x45,0x18,0x33,0xd2}};
inline unsigned DisplayTransfer(DXGI_FORMAT fmt, bool declared, DXGI_COLOR_SPACE_TYPE space)
{
    if (fmt==DXGI_FORMAT_R10G10B10A2_UNORM)
        return declared && space==DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 1u : 0u;
    if (fmt==DXGI_FORMAT_R16G16B16A16_FLOAT)
        return !declared || space==DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? 2u : 0u;
    if (fmt==DXGI_FORMAT_R8G8B8A8_UNORM || fmt==DXGI_FORMAT_B8G8R8A8_UNORM)
        return !declared || space==DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? 3u : 0u;
    return 0;
}
