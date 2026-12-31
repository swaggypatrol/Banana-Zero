#pragma once
// Index a texture by the Streamline BufferType. Only whitelisted resources
// in this evaluation are ever bound. Address 0xffffffff means absent.
#define AD_COUNT 72
#define AD_SRVS 73
#define AD_DESCRIPTORS (AD_SRVS + 3)
#define AD_ALIGNMENT 512
#define AD_HW 1u
#define AD_REVERSE 2u
#define AD_LINEAR 4u
#define AD_PACKED 8u
#define AD_UNSIGNED 16u
#define AD_TABLE 32u
#define AD_STORE 64u
#define AD_REUSE 128u
#define AD_CAMERA 256u
#define AD_CAMERA_ONLY 512u
#define AD_INVALID_MV 1024u
#define AD_SCENE 2048u
#define AD_PROBE 4096u
#define AD_LAYER_ALPHA 8192u
#define AD_SL_SCALE 16384u
#define AD_SIGNALS 32768u
#define AD_ONLY_FX 65536u
#define AD_CAMERA_ADD 131072u
#define AD_HALF_B 262144u
#define AD_DOUBLE_B 524288u
#define AD_CC_TABLE 1048576u
#define AD_TAP_W 48u
#define AD_TAP_H 27u
#ifdef __cplusplus
struct alignas(16) AdaptiveCB {
    unsigned base[AD_COUNT];
    float clip[16];
    unsigned width,height,rw,rh;
    unsigned mw,mh,flags,reserved;
    float mvX,mvY,jx,jy;
    float prevJx,prevJy,skyTone,skyStructure;
    float temporal,preExposure,invalidMV,evScale;
    float detailWeight,lightWeight,fxWeight,manualWeight;
};
static_assert(sizeof(AdaptiveCB)==448 && sizeof(AdaptiveCB)<=AD_ALIGNMENT);
#else
struct AdaptiveCB {
    uint4 base[AD_COUNT/4];
    row_major float4x4 clip;
    uint width,height,rw,rh;
    uint mw,mh,flags,reserved;
    float mvX,mvY,jx,jy;
    float prevJx,prevJy,skyTone,skyStructure;
    float temporal,preExposure,invalidMV,evScale;
    float detailWeight,lightWeight,fxWeight,manualWeight;
};
#endif
