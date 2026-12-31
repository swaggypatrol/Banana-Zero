#pragma once
// Shared by the real-model probe and the live NR evaluation. All input
// textures here are sampler-readable, not raw HDR10 or game-owned UI.
#include <d3d12.h>
#include "nvsdk_ngx.h"

struct NativeUIInputs
{
    ID3D12Resource* back{};
    ID3D12Resource* alpha{};
    ID3D12Resource* ui{};
    unsigned width{},height{};
    bool enabled{};
};
inline void ModelSetUI(NVSDK_NGX_Parameter* p,const NativeUIInputs& s)
{
    // The same parameter block is reused. Never inherit pointers, subrects
    // or the enable bit from an older evaluation.
    p->Set("DLSSNR.UICorrection",unsigned(s.enabled));
#define BZ_BIND_INPUT(name,texture) \
    p->Set("DLSSNR." name,texture); \
    p->Set("DLSSNR." name "SubrectBaseX",0u); \
    p->Set("DLSSNR." name "SubrectBaseY",0u); \
    p->Set("DLSSNR." name "SubrectWidth",texture?s.width:0u); \
    p->Set("DLSSNR." name "SubrectHeight",texture?s.height:0u)
    BZ_BIND_INPUT("Backbuffer",s.back);
    BZ_BIND_INPUT("UIAlpha",s.alpha);
    BZ_BIND_INPUT("UI",s.ui);
#undef BZ_BIND_INPUT
}
