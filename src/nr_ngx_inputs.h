#pragma once

// The public NGX parameters are the boundary. Streamline translates DLSS SR/RR
// tags and common constants here. No game-side structures or per-title profiles.
// Parameter and descriptor access are generic so the exact path can run on fixtures.
#include <cmath>
#include <cstring>

#include "nr_dx12.h"
#include "nr_frame.h"
#include "nvsdk_ngx.h"

namespace NrNgx
{
inline int Option(const auto* p, const char* key)
{
    int s = -1;
    if (p->Get(key, &s) == NVSDK_NGX_Result_Success && s >= 0)
        return s;
    unsigned u = 0;
    if (p->Get(key, &u) == NVSDK_NGX_Result_Success && u <= 0x7fffffffu)
        return int(u);
    return -1;
}

inline unsigned Unsigned(const auto* p, const char* key)
{
    unsigned u = 0;
    if (p->Get(key, &u) == NVSDK_NGX_Result_Success && u <= 0x7fffffffu)
        return u;
    int s = 0;
    return p->Get(key, &s) == NVSDK_NGX_Result_Success && s >= 0 ? unsigned(s) : 0u;
}

// Absent base offsets mean origin. A present but invalid offset must fail the
// extent check, never redirect a read or write into another viewport at (0,0).
inline unsigned Offset(const auto* p, const char* key)
{
    unsigned u = 0;
    if (p->Get(key, &u) == NVSDK_NGX_Result_Success)
        return u;
    int s = 0;
    return p->Get(key, &s) == NVSDK_NGX_Result_Success ? unsigned(s) : 0u;
}

// RR extension from nvsdk_ngx_defs_dlssd.h. The local SR SDK predates it.
inline int DepthType(const auto* p)
{
    const int type = Option(p, "DLSS.Use.HW.Depth");
    return type == 0 || type == 1 ? type : -1;
}

inline ID3D12Resource* Resource(const auto* p, const char* key, const char* alternative = nullptr)
{
    ID3D12Resource* r = nullptr;
    if (p->Get(key, &r) == NVSDK_NGX_Result_Success && r)
        return r;
    r = nullptr;
    if (alternative && p->Get(alternative, &r) == NVSDK_NGX_Result_Success && r)
        return r;
    void* v = nullptr;
    if (p->Get(key, &v) == NVSDK_NGX_Result_Success && v)
        return static_cast<ID3D12Resource*>(v);
    v = nullptr;
    if (alternative && p->Get(alternative, &v) == NVSDK_NGX_Result_Success && v)
        return static_cast<ID3D12Resource*>(v);
    return nullptr;
}

// Only read the evaluation's declared RR matrix, and only when the flags
// were omitted. Copy immediately, on the calling thread, never retain the pointer.
inline bool ProjectionDirection(const void* address, bool& reversed)
{
    if (!address)
        return false;
    float m[16];
    __try
    {
        std::memcpy(m, address, sizeof m);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return false;
    }
    for (float v : m)
        if (!std::isfinite(v))
            return false;
    // Row-major perspective, either handedness. z_ndc at infinity is m22/m23.
    // Reject orthographic, oblique, transposed and ambiguous projections.
    if (std::fabs(m[0]) < 1e-5f || std::fabs(m[5]) < 1e-5f || std::fabs(m[14]) < 1e-7f ||
        std::fabs(std::fabs(m[11]) - 1.0f) > 1e-4f || std::fabs(m[15]) > 1e-6f ||
        std::fabs(m[2]) + std::fabs(m[6]) + std::fabs(m[3]) + std::fabs(m[7]) > 1e-5f)
        return false;
    const float farZ = m[10] / m[11];
    if (farZ >= -0.05f && farZ <= 0.00001f && m[14] > 0.0f)
        reversed = true;
    else if (farZ >= 0.99999f && farZ <= 1.05f && m[14] < 0.0f)
        reversed = false;
    else
        return false;
    return true;
}

inline bool SingleImage(const D3D12_RESOURCE_DESC& d)
{
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1 &&
           d.SampleDesc.Count == 1 && d.Width > 0 && d.Height > 0 && d.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           d.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}
inline bool Readable(const D3D12_RESOURCE_DESC& d)
{
    return SingleImage(d) && !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
}

inline DXGI_FORMAT TypedFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return format;
    }
}

// The format for our own views of the game's Output. sRGB has no UAV form, so both views use the plain format and
// the bits go round unchanged.
inline DXGI_FORMAT ViewFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM: return format;
    default: break;
    }
    const DXGI_FORMAT typed = TypedFormat(format);
    return typed != format ? ViewFormat(typed) : DXGI_FORMAT_UNKNOWN;
}

// The format we read the game's exposure texture with (its first channel as a float); UNKNOWN when it has none.
inline DXGI_FORMAT ExposureFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: return format;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The format our passes read the game's depth with: its depth plane alone, as one channel, so that a depth-stencil
// texture reads as the depth it holds. UNKNOWN: a format we do not know; DilateMotion and the sky then do nothing.
// A fully typed depth/stencil resource needs device support for relaxed format
// casting and a readable SRV of *that* depth plane. Never assume this from a title.
inline unsigned DepthBit(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_D32_FLOAT: return 1u;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 2u;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return 4u;
    case DXGI_FORMAT_D16_UNORM: return 8u;
    default: return 0;
    }
}

inline DXGI_FORMAT DepthView(DXGI_FORMAT format, unsigned supported = 0)
{
    if (DepthBit(format) & ~supported)
        return DXGI_FORMAT_UNKNOWN;
    switch (format)
    {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The format our passes read the game's motion vectors with, and the one the dilated ones are stored in, so that they
// are the same numbers. UNKNOWN: a format we do not know; DilateMotion then does nothing.
inline DXGI_FORMAT MotionView(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM: return format;
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS: return TypedFormat(format);
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

inline bool ValidSize(unsigned w, unsigned h)
{
    return w && h && w <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && h <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

inline bool FloatingOutput(DXGI_FORMAT f)
{
    const auto fmt = ViewFormat(f);
    return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           fmt == DXGI_FORMAT_R11G11B10_FLOAT;
}

inline void ReadLight(const auto* p, const auto& describe, int flags, Frame& f)
{
    NrInputs& i = f.inputs;
    float pre = 0.0f;
    f.havePreExposure = p->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &pre) == NVSDK_NGX_Result_Success &&
                        std::isfinite(pre) && pre > 1e-20f && pre < 1e20f;
    f.preExposure = f.havePreExposure ? pre : 1.0f;
    i.preExposure = f.havePreExposure && std::fabs(f.preExposure - 1.0f) > 1e-6f;
    f.exposure = Resource(p, NVSDK_NGX_Parameter_ExposureTexture, "DLSSD.ExposureTexture");
    if (f.exposure)
    {
        f.exposureDesc = describe(f.exposure);
        if (Readable(f.exposureDesc) && f.exposure != f.output && f.exposureDesc.Width == 1 &&
            f.exposureDesc.Height == 1)
            f.exposureView = ExposureFormat(f.exposureDesc.Format);
        i.texture = f.exposureView != DXGI_FORMAT_UNKNOWN;
        i.badTexture = !i.texture;
    }
    if (flags >= 0)
    {
        f.hdr = (flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
        i.range = NrRange::Flag;
    }
    else
    {
        // FP16 alone can also hold tone-mapped colour. A neutral 1.0 is common
        // even in SDR. Never infer scene linear light from the display's HDR mode.
        // A non-unit DLSS exposure scale corroborates floating-point light.
        // It is not a measured exposure texture and cannot replace one.
        float scale = 1.0f;
        const bool scaled = p->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &scale) == NVSDK_NGX_Result_Success &&
                            std::isfinite(scale) && scale > 1e-20f && scale < 1e20f && std::fabs(scale - 1.0f) > 1e-6f;
        f.hdr = FloatingOutput(f.outputDesc.Format) && (i.texture || i.preExposure || scaled);
        i.range = f.hdr ? NrRange::ExposureHint : NrRange::AssumedMapped;
    }
}

inline void ReadDepth(const auto* p, const NrSource& s, int flags, Frame& f, unsigned supported)
{
    NrInputs& i = f.inputs;
    const bool rr = s.feature == NVSDK_NGX_Feature_RayReconstruction;
    const int type = rr && s.depthType < 0 ? DepthType(p) : s.depthType;
    const auto fmt = f.depthDesc.Format;
    const bool linear = type == 0 && !i.highResDepth &&
                        (fmt == DXGI_FORMAT_R32_FLOAT || fmt == DXGI_FORMAT_R32_TYPELESS || fmt == DXGI_FORMAT_R16_FLOAT);
    // Hardware depth has a direction. Linear view-space depth has no guaranteed
    // clear sentinel. Unknown direction still permits orientation-free layers.
    f.depthInverted = flags >= 0 && (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    if (!linear && flags < 0 && rr)
    {
        void* matrix = nullptr;
        if (p->Get("ViewToClipMatrix", &matrix) == NVSDK_NGX_Result_Success)
            i.projection = ProjectionDirection(matrix, f.depthInverted);
    }
    i.inverted = f.depthInverted;
    if (!Readable(f.depthDesc) || DepthView(fmt, supported) == DXGI_FORMAT_UNKNOWN)
        i.depth = NrDepth::None;
    else if (linear)
        i.depth = NrDepth::Linear;
    else if ((flags >= 0 || i.projection) && !(i.highResDepth && type != 1))
        i.depth = NrDepth::Hardware;
    else
        i.depth = NrDepth::Relative;
}

inline void ReadMotion(const auto* p, int flags, unsigned width, unsigned height, Frame& f)
{
    auto& i = f.inputs;
    const bool fitsOut = width >= f.width && height >= f.height;
    const bool sameSize = i.renderWidth == f.width && i.renderHeight == f.height;
    const bool exactRender = width == i.renderWidth && height == i.renderHeight;
    const bool exactOut = width == f.width && height == f.height;
    // An exact texture extent can disambiguate a missing flag. Never stretch
    // an arbitrary, clipped or padded surface to follow the screen's motion.
    bool uncertain = false;
    if (flags >= 0)
        f.lowResMotion = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    else
    {
        f.lowResMotion = !sameSize && (exactRender || !fitsOut);
        i.inferredMotion = true;
        uncertain = !sameSize && !exactRender && !exactOut;
    }
    if (!f.lowResMotion && !fitsOut && exactRender)
    {
        f.lowResMotion = true;
        i.inferredMotion = true;
    }
    const unsigned w = f.lowResMotion ? i.renderWidth : f.width;
    const unsigned h = f.lowResMotion ? i.renderHeight : f.height;
    f.motionWidth = i.motionWidth = w < width ? w : width;
    f.motionHeight = i.motionHeight = h < height ? h : height;
    i.lowResMotion = f.lowResMotion;
    i.jittered = flags >= 0 && (flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;

    float x = 0.0f, y = 0.0f;
    const bool haveX = p->Get(NVSDK_NGX_Parameter_MV_Scale_X, &x) == NVSDK_NGX_Result_Success;
    const bool haveY = p->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &y) == NVSDK_NGX_Result_Success;
    const auto valid = [](float v) { return std::isfinite(v) && std::fabs(v) <= 1.0e6f; };
    // Keep the native pixel convention for the NR model on missing data.
    // A guessed scale or a single valid axis is insufficient for reprojection.
    f.mvScaleX = haveX && valid(x) ? x : 1.0f;
    f.mvScaleY = haveY && valid(y) ? y : 1.0f;
    if (!Readable(f.motionDesc) || MotionView(f.motionDesc.Format) == DXGI_FORMAT_UNKNOWN)
        i.motion = NrMotion::Unreadable;
    else if (!haveX || !haveY)
        i.motion = NrMotion::NoScale;
    else if (!valid(x) || !valid(y) || x == 0.0f || y == 0.0f)
        i.motion = NrMotion::BadScale;
    else if (uncertain || w > width || h > height)
        i.motion = NrMotion::UncertainSize;
    else
    {
        i.motion = NrMotion::Scaled;
        // Streamline can pass display-sized vectors with a scale expressed
        // in render pixels. Only change the denominator when both axes point
        // to that convention. Keep signed scales and native NR inputs intact.
        const auto matches = [&](unsigned widthPixels, unsigned heightPixels) {
            const float ax = std::fabs(x), ay = std::fabs(y);
            return (ax == float(widthPixels) && ay == float(heightPixels)) ||
                   (2 * ax == float(widthPixels) && 2 * ay == float(heightPixels));
        };
        i.renderScale = !f.lowResMotion && !sameSize && matches(i.renderWidth, i.renderHeight) &&
                        !matches(f.motionWidth, f.motionHeight);
    }
}

// Describe is the only boundary with the graphics driver. Tests supply real
// D3D12_RESOURCE_DESC values without constructing a device or submitting work.
inline NrBlock Read(const auto* p, const NrSource& s, Frame& f, const auto& describe, unsigned supported = 0)
{
    f = {};
    if (!p)
        return NrBlock::Params;
    NrInputs& i = f.inputs;
    f.output = Resource(p, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    if (!f.output)
        return NrBlock::Output;
    f.outputDesc = describe(f.output);
    if (!SingleImage(f.outputDesc))
        return NrBlock::Layout;
    if (ViewFormat(f.outputDesc.Format) == DXGI_FORMAT_UNKNOWN)
        return NrBlock::Format;
    if (!Readable(f.outputDesc) || !(f.outputDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return NrBlock::Writable;
    f.baseX = Offset(p, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);
    f.baseY = Offset(p, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
    if (f.baseX >= f.outputDesc.Width || f.baseY >= f.outputDesc.Height)
        return NrBlock::Layout;
    const unsigned outW = unsigned(f.outputDesc.Width) - f.baseX, outH = f.outputDesc.Height - f.baseY;
    f.width = s.outWidth;
    f.height = s.outHeight;
    if (!ValidSize(f.width, f.height))
    {
        f.width = Unsigned(p, NVSDK_NGX_Parameter_OutWidth);
        f.height = Unsigned(p, NVSDK_NGX_Parameter_OutHeight);
        if (!ValidSize(f.width, f.height))
        {
            i.inferredOutput = true;
            f.width = outW;
            f.height = outH;
        }
    }
    if (f.width > outW || f.height > outH || f.width < 2 || f.height < 2)
        return NrBlock::Layout;

    const int flags = s.createFlags >= 0 ? s.createFlags : Option(p, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags);
    i.flags = s.createFlags >= 0 ? NrFlags::Creation : flags >= 0 ? NrFlags::Evaluation : NrFlags::Absent;
    ReadLight(p, describe, flags, f);
    f.depth = Resource(p, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    if (!f.depth && s.feature == NVSDK_NGX_Feature_RayReconstruction)
    {
        // RR's optional display-resolution depth is usable only with an
        // unambiguous full output extent. Do not reuse primary depth offsets.
        f.depth = Resource(p, NVSDK_NGX_Parameter_DepthHighRes);
        i.highResDepth = f.depth != nullptr;
    }
    if (!f.depth)
        return NrBlock::Depth;
    f.depthDesc = describe(f.depth);
    if (!SingleImage(f.depthDesc) || f.depth == f.output)
        return NrBlock::Layout;
    if (i.highResDepth)
    {
        if (f.depthDesc.Width != f.width || f.depthDesc.Height != f.height ||
            !Readable(f.depthDesc) || DepthView(f.depthDesc.Format, supported) == DXGI_FORMAT_UNKNOWN)
            return NrBlock::Depth;
    }
    else
    {
        f.depthBaseX = Offset(p, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
        f.depthBaseY = Offset(p, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
    }
    if (f.depthBaseX >= f.depthDesc.Width || f.depthBaseY >= f.depthDesc.Height)
        return NrBlock::Layout;
    const unsigned dw = unsigned(f.depthDesc.Width) - f.depthBaseX, dh = f.depthDesc.Height - f.depthBaseY;
    i.renderWidth = Unsigned(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
    i.renderHeight = Unsigned(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
    f.renderSubrectGiven = ValidSize(i.renderWidth, i.renderHeight);
    if (!f.renderSubrectGiven)
    {
        i.renderWidth = s.renderWidth;
        i.renderHeight = s.renderHeight;
        if (!ValidSize(i.renderWidth, i.renderHeight))
        {
            i.renderWidth = dw;
            i.renderHeight = dh;
            i.inferredRender = true;
        }
    }
    if (!i.highResDepth && (i.renderWidth > dw || i.renderHeight > dh))
    {
        if (f.renderSubrectGiven)
            return NrBlock::Layout;
        i.renderWidth = dw;
        i.renderHeight = dh;
        i.inferredRender = true;
    }
    f.guideWidth = i.depthWidth = i.highResDepth ? dw : i.renderWidth;
    f.guideHeight = i.depthHeight = i.highResDepth ? dh : i.renderHeight;
    ReadDepth(p, s, flags, f, supported);

    f.motion = Resource(p, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");
    if (!f.motion)
        return NrBlock::Motion;
    f.motionDesc = describe(f.motion);
    if (!SingleImage(f.motionDesc) || f.motion == f.output || f.motion == f.depth)
        return NrBlock::Layout;
    f.motionBaseX = Offset(p, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
    f.motionBaseY = Offset(p, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
    if (f.motionBaseX >= f.motionDesc.Width || f.motionBaseY >= f.motionDesc.Height)
        return NrBlock::Layout;
    const unsigned mw = unsigned(f.motionDesc.Width) - f.motionBaseX, mh = f.motionDesc.Height - f.motionBaseY;
    if (i.highResDepth && i.inferredRender && flags >= 0 &&
        (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) && mw <= f.width && mh <= f.height)
    {
        // With only display Z, a declared low-resolution motion rectangle
        // gives the missing render extent without shrinking the depth image.
        i.renderWidth = mw;
        i.renderHeight = mh;
    }
    ReadMotion(p, flags, mw, mh, f);
    f.reset = Unsigned(p, NVSDK_NGX_Parameter_Reset);
    return NrBlock::None;
}
} // namespace NrNgx
