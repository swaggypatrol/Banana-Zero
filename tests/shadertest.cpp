// shadertest: runs the shipped NR shaders and separate reference builds with legacy modes and nr_fit.hlsl
// on this PC's D3D12 device over synthetic frames, and checks what
// they write against a CPU copy of their formulas. No game, no model, nothing written outside this process.
//
//   build\Release\shadertest.exe
//   build\Release\shadertest.exe --warp-output  (output and colour tests only, CPU software adapter)
//
// For the two Output formats the games use (R16G16B16A16_FLOAT, R11G11B10_FLOAT), and a display-encoded one
// (R8G8B8A8_UNORM), it checks:
//   - the encode: white point (with and without an exposure texture), shoulder, sRGB; a copy for display-encoded input
//   - that a model returning its input, and DetailStrength 0, leave the Output bit for bit as the game made it
//   - the composite for a model that brightens by half a stop, one that brightens by three (the MaxGainEV clamp) and
//     one that pushes the highlights to the top of its range, against the CPU formula, and that pixels outside the
//     frame are left alone
//   - the statistics: counts, histograms, and the frame stamps at both ends
//   - the scene meter: the white point it works out afresh, eased from an older one, and kept when there is nothing
//     to measure, against the CPU from the same histogram and from the sorted pixels themselves
//   - the frame dump: header, closing word, pictures, and the zebra classes in the proxy's alpha
//   - the preview's zebra stripes
//   - ModelScale, the model on a smaller copy of the frame: the encode's area average (nothing written beyond the
//     model's picture), the fit, the composite that brings the change back to the frame's size, a model returning its
//     input and DetailStrength 0 still leaving the Output bit for bit, and a uniform change arriving as that change
// Formats whose typed UAV loads this GPU lacks are skipped, as dxgi.dll skips them. Then, for every depth format
// dxgi.dll reads (typeless and fully typed, drawn as a depth-stencil texture), with the depth inverted and not:
//   - the sky's control mask
//   - the motion vectors dilated by depth, at the render and at the display resolution, inside larger textures
//   - Show sky's stripes in the composite, and every other pixel left as it was
// And, first, the game's compute state dxgi.dll binds again after its pass (src/list_state.cpp), as it learns it
// from this process's own lists on the D3D12 runtime the games use, and from lists given function tables of their
// own on the heap, as Gears of War E-Day's came: more of them than four, one given another table after its Reset,
// and a copy made after the class's table was taken. Everything after runs through those hooks.
// The exit code is the number of failed checks.

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "list_state.h"
#include "nr_fg_lifetime.h"
#include "nr_fit_ref_shader.h"
#include "nr_ref_shader.h"
#include "nr_stats_ref_shader.h"
#include "nr_warp_shader.h"
#include "nr_output.h"
#include "nr_white.h"
#include "nr_shader.h"
#include "nr_shared.h"
#include "nr_stats_shader.h"

// list_state is linked by itself here. No NR session or Streamline tags.
void NrUIBarrier(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*) {}
void NrUIClose(ID3D12GraphicsCommandList*) {}

namespace
{
int g_checks = 0;
int g_failed = 0;

void Check(bool ok, const char* format, ...)
{
    ++g_checks;
    if (!ok)
        ++g_failed;
    std::fputs(ok ? "ok    " : "FAIL  ", stdout);
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void Say(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

[[noreturn]] void Die(const char* what, HRESULT hr)
{
    Say("FAIL  %s: 0x%08lX", what, static_cast<unsigned long>(hr));
    std::exit(100);
}

void Must(HRESULT hr, const char* what)
{
    if (FAILED(hr))
        Die(what, hr);
}

// ---------------------------------------------------------------------------------------------------------------
// Number formats.

float HalfToFloat(uint16_t h)
{
    const uint32_t exponent = (h >> 10) & 0x1F;
    const uint32_t mantissa = h & 0x3FF;
    float value;
    if (exponent == 0)
        value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31)
        value = mantissa == 0 ? INFINITY : NAN;
    else
        value = std::ldexp(float(mantissa | 0x400), int(exponent) - 25);
    return (h & 0x8000) != 0 ? -value : value;
}

// Round to nearest even, as the GPU stores.
uint16_t FloatToHalf(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const uint16_t sign = uint16_t((bits >> 16) & 0x8000);
    const uint32_t magnitude = bits & 0x7FFFFFFF;
    if (magnitude > 0x7F800000)
        return uint16_t(sign | 0x7E00);
    if (magnitude >= 0x477FF000) // 65520 and up round to infinity
        return uint16_t(sign | 0x7C00);
    if (magnitude < 0x38800000) // below the smallest normal half: a multiple of 2^-24
        return uint16_t(sign | uint16_t(std::nearbyint(std::fabs(value) * 16777216.0f)));
    uint32_t half = ((magnitude >> 23) - 112) << 10 | ((magnitude & 0x7FFFFF) >> 13);
    const uint32_t rest = magnitude & 0x1FFF;
    if (rest > 0x1000 || (rest == 0x1000 && (half & 1) != 0))
        ++half; // a carry into the exponent is still right
    return uint16_t(sign | half);
}

// The unsigned small floats of R11G11B10_FLOAT: 5 exponent bits (bias 15), 6 or 5 mantissa bits, no sign.
float SmallToFloat(uint32_t bits, int mantissaBits)
{
    const uint32_t mantissa = bits & ((1u << mantissaBits) - 1);
    const uint32_t exponent = bits >> mantissaBits;
    if (exponent == 0)
        return std::ldexp(float(mantissa), -14 - mantissaBits);
    if (exponent == 31)
        return mantissa == 0 ? INFINITY : NAN;
    return std::ldexp(float(mantissa | (1u << mantissaBits)), int(exponent) - 15 - mantissaBits);
}

uint32_t FloatToSmall(float value, int mantissaBits)
{
    if (std::isnan(value))
        return (31u << mantissaBits) | 1u;
    if (!(value > 0.0f))
        return 0;
    if (std::isinf(value))
        return 31u << mantissaBits;
    int exponent = 0;
    const float fraction = std::frexp(value, &exponent); // value = fraction 2^exponent, fraction in [0.5, 1)
    const int biased = exponent - 1 + 15;
    uint32_t result;
    if (biased <= 0)
        result = uint32_t(std::nearbyint(std::ldexp(value, 14 + mantissaBits)));
    else
        result = (uint32_t(biased) << mantissaBits) +
                 uint32_t(std::nearbyint(std::ldexp(2.0f * fraction - 1.0f, mantissaBits)));
    const uint32_t largest = (30u << mantissaBits) | ((1u << mantissaBits) - 1);
    return result > largest ? largest : result;
}

struct Pixel
{
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
};

struct Format
{
    DXGI_FORMAT dxgi;
    const char* name;
    UINT bytes;  // per pixel
    bool linear; // linear HDR, as the games give it; else display-encoded
};

const Format kHalf = { DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", 8, true };
const Format kSmall = { DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10_FLOAT", 4, true };
const Format kUnorm = { DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", 4, false };

uint8_t ToUnorm8(float v) { return uint8_t(std::nearbyint((std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f)) * 255.0f)); }

void Encode(const Format& f, const Pixel& p, uint8_t* out)
{
    if (f.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        const uint16_t h[4] = { FloatToHalf(p.r), FloatToHalf(p.g), FloatToHalf(p.b), FloatToHalf(p.a) };
        std::memcpy(out, h, 8);
    }
    else if (f.dxgi == DXGI_FORMAT_R11G11B10_FLOAT)
    {
        const uint32_t bits = FloatToSmall(p.r, 6) | FloatToSmall(p.g, 6) << 11 | FloatToSmall(p.b, 5) << 22;
        std::memcpy(out, &bits, 4);
    }
    else
    {
        out[0] = ToUnorm8(p.r);
        out[1] = ToUnorm8(p.g);
        out[2] = ToUnorm8(p.b);
        out[3] = ToUnorm8(p.a);
    }
}

Pixel Decode(const Format& f, const uint8_t* in)
{
    if (f.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        uint16_t h[4];
        std::memcpy(h, in, 8);
        return { HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]), HalfToFloat(h[3]) };
    }
    if (f.dxgi == DXGI_FORMAT_R11G11B10_FLOAT)
    {
        uint32_t bits;
        std::memcpy(&bits, in, 4);
        return { SmallToFloat(bits & 0x7FF, 6), SmallToFloat((bits >> 11) & 0x7FF, 6), SmallToFloat(bits >> 22, 5), 1.0f };
    }
    return { in[0] / 255.0f, in[1] / 255.0f, in[2] / 255.0f, in[3] / 255.0f };
}

Pixel Quantise(const Format& f, const Pixel& p)
{
    uint8_t bytes[8];
    Encode(f, p, bytes);
    return Decode(f, bytes);
}

// Within two steps of the format (the GPU's float maths and ours differ by far less than one), NaN matching NaN.
bool Close(const Format& f, int channel, float got, float want)
{
    if (std::isnan(got) || std::isnan(want))
        return std::isnan(got) && std::isnan(want);
    if (std::isinf(got) || std::isinf(want))
        return got == want;
    float relative, absolute;
    if (f.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT)
        relative = 1.0f / 512.0f, absolute = 1.2e-7f;
    else if (f.dxgi == DXGI_FORMAT_R11G11B10_FLOAT)
        relative = channel == 2 ? 1.0f / 16.0f : 1.0f / 32.0f, absolute = 4.0e-6f;
    else
        relative = 0.0f, absolute = 1.5f / 255.0f;
    return std::fabs(got - want) <= std::max(absolute, relative * std::fabs(want));
}

bool ClosePixel(const Format& f, const Pixel& got, const Pixel& want)
{
    return Close(f, 0, got.r, want.r) && Close(f, 1, got.g, want.g) && Close(f, 2, got.b, want.b);
}

// ---------------------------------------------------------------------------------------------------------------
// The CPU copy of nr_common.hlsli and nr.hlsl. Same operations in the same order, in float.

namespace ref
{
struct F3
{
    float r, g, b;
};
F3 operator+(F3 a, F3 b) { return { a.r + b.r, a.g + b.g, a.b + b.b }; }
F3 operator-(F3 a, F3 b) { return { a.r - b.r, a.g - b.g, a.b - b.b }; }
F3 operator*(F3 a, float s) { return { a.r * s, a.g * s, a.b * s }; }
F3 operator/(F3 a, float s) { return { a.r / s, a.g / s, a.b / s }; }

const F3 kLuma = { 0.2126f, 0.7152f, 0.0722f };
const float kGainFloor = 1.0f / 4096.0f;
const float kChromaFloor = 1.0f / 16384.0f;
const float kMaxU = 1.0f - 1.0f / 4096.0f;
const float kMaxOutput = 65024.0f;
const float kHeavyT = 1.8284271f;
const float kHeavyU = 0.64644661f;

float Dot(F3 a, F3 b) { return a.r * b.r + a.g * b.g + a.b * b.b; }
float Max(float a, float b) { return std::isnan(a) ? b : std::isnan(b) ? a : (a > b ? a : b); } // HLSL max
float Min(float a, float b) { return std::isnan(a) ? b : std::isnan(b) ? a : (a < b ? a : b); }
float Max3(F3 v) { return Max(v.r, Max(v.g, v.b)); }
float Saturate(float v) { return std::isnan(v) ? 0.0f : Min(Max(v, 0.0f), 1.0f); }
F3 Saturate(F3 v) { return { Saturate(v.r), Saturate(v.g), Saturate(v.b) }; }
float Clean1(float v) { return std::isnan(v) ? 0.0f : Min(Max(v, 0.0f), 1.0e30f); }
F3 Clean(F3 c) { return { Clean1(c.r), Clean1(c.g), Clean1(c.b) }; }
float SrgbEncode1(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; }
F3 SrgbEncode(F3 v) { return { SrgbEncode1(v.r), SrgbEncode1(v.g), SrgbEncode1(v.b) }; }
float SrgbDecode1(float e) { return e <= 0.04045f ? e / 12.92f : std::pow((e + 0.055f) / 1.055f, 2.4f); }
F3 SrgbDecode(F3 e) { return { SrgbDecode1(e.r), SrgbDecode1(e.g), SrgbDecode1(e.b) }; }

float WhitePoint(float whiteScale, bool exposureFlag, float exposure)
{
    float white = whiteScale;
    if (exposureFlag && exposure > 1.0e-20f && exposure < 1.0e20f)
        white /= exposure;
    return white > 1.0e-20f && white < 1.0e20f ? white : 1.0f;
}

float Shoulder(float m, float s)
{
    if (m <= s)
        return m;
    const float t = (m - s) / (1.0f - s);
    return s + (1.0f - s) * (t / (1.0f + t));
}

float ShoulderInverse(float y, float s)
{
    if (y <= s)
        return y;
    const float u = Min((y - s) / (1.0f - s), kMaxU);
    return s + (1.0f - s) * (u / (1.0f - u));
}

float InverseScale(float y, float s) { return y > s ? ShoulderInverse(y, s) / Max(y, 1.0e-20f) : 1.0f; }

F3 EncodeLinear(F3 frame, float white, float s)
{
    const F3 x = Clean(frame) / white;
    const float m = Max3(x);
    return m > s ? x * (Shoulder(m, s) / m) : x;
}

F3 ProxyLinear(F3 e) { return SrgbDecode(Saturate(e)); }
F3 ModelLinear(F3 e, F3 pe)
{
    const F3 c = { std::isnan(e.r) ? pe.r : e.r, std::isnan(e.g) ? pe.g : e.g, std::isnan(e.b) ? pe.b : e.b };
    return SrgbDecode({ Min(Max(c.r, 0.0f), 2.0f), Min(Max(c.g, 0.0f), 2.0f), Min(Max(c.b, 0.0f), 2.0f) });
}

struct Knobs
{
    float shoulder = 0.7f, detail = 1.0f, colour = 1.0f, maxGain = 1.0f;
    float peak = 1.0f; // 2^HighlightColour; 1 (HighlightColour 0) puts the display's top at the white point
};

float ModelGain(F3 p, F3 o)
{
    const float yp = Dot(p, kLuma);
    const float yo = Dot(o, kLuma);
    return yo == yp ? 0.0f : std::log2((yo + kGainFloor) / (yp + kGainFloor));
}

F3 ModelChroma(F3 p, F3 o)
{
    const float yp = Dot(p, kLuma);
    const float yo = Dot(o, kLuma);
    return yp > kChromaFloor && yo > kChromaFloor ? o / yo - p / yp : F3 { 0.0f, 0.0f, 0.0f };
}

float Shown(F3 c, float white, float s)
{
    const float m = Max3(Clean(c)) / white;
    return m > s ? Shoulder(m, s) / m : 1.0f;
}

F3 ApplyChange(F3 frame, float change, F3 chroma, float white, bool linear, const Knobs& k)
{
    const float gain = Min(Max(change * k.detail, -k.maxGain), k.maxGain);
    const F3 c = linear ? frame : SrgbDecode(Saturate(frame));
    const F3 scaled = c * std::exp2(gain);
    const F3 positive = { Max(scaled.r, 0.0f), Max(scaled.g, 0.0f), Max(scaled.b, 0.0f) };
    const float at = (linear ? Shown(c, white * k.peak, k.shoulder) : 1.0f) * Dot(positive, kLuma);
    F3 result = scaled + chroma * (k.detail * k.colour * at);
    result = { Min(Max(result.r, Min(scaled.r, 0.0f)), Max(c.r, kMaxOutput)),
               Min(Max(result.g, Min(scaled.g, 0.0f)), Max(c.g, kMaxOutput)),
               Min(Max(result.b, Min(scaled.b, 0.0f)), Max(c.b, kMaxOutput)) };
    return linear ? result : SrgbEncode(Saturate(result));
}

const float kTintFloor = 1.0f / 1024.0f;
float Greyness(F3 p, F3 o, float s)
{
    const float lo = Min(p.r, Min(p.g, p.b));
    const float hi = Max3(p);
    if (!(lo > kTintFloor) || !(Min(o.r, Min(o.g, o.b)) > kTintFloor) || hi >= s)
        return 0.0f;
    const float share = lo / hi;
    return share * share;
}
float TintOf(float oc, float pc, F3 p, F3 o)
{
    return std::clamp(std::log2((oc * p.g) / (pc * o.g)), -2.0f, 2.0f);
}

// CastTint's white balance from the frame-wide sums (in units of 1, or all in statsScale's: the ratios are the same),
// worked out the textbook way, in doubles: the weighted least squares of tint = b + A chroma with the ridge on A, as a
// 3x3 system in the raw moments (put back together from the spread pass's centered ones) solved by Cramer's rule; the
// slope's share of b weighed by NR_GREY_REACH / (NR_GREY_REACH + d^2), d^2 from a 2x2 solve of its own; then times
// grey / (grey + prior). Not CastTint's means and covariances. `rounding` is what CastTint adds to the ridge for the
// sums' rounding: half a fixed-point step per group of the cast pass, over the greyness in fixed point.
void CastTint(const double* sum, double prior, double rounding, double* tintR, double* tintB, bool reach = true)
{
    const double s = sum[NR_G_GREY];
    const double cr = s > 0.0 ? sum[NR_G_CHROMA_R] / s : 0.0, cb = s > 0.0 ? sum[NR_G_CHROMA_B] / s : 0.0;
    const double mr = s > 0.0 ? sum[NR_G_TINT_R] / s : 0.0, mb = s > 0.0 ? sum[NR_G_TINT_B] / s : 0.0;
    if (rounding >= 1.0)
    {
        *tintR = mr * s / (s + prior);
        *tintB = mb * s / (s + prior);
        return;
    }
    const double ridge = (NR_GREY_SPREAD * NR_GREY_SPREAD + rounding) * s;
    const double m[3][3] = { { s, sum[NR_G_CHROMA_R], sum[NR_G_CHROMA_B] },
                             { sum[NR_G_CHROMA_R], sum[NR_G_RR] + s * cr * cr + ridge, sum[NR_G_RB] + s * cr * cb },
                             { sum[NR_G_CHROMA_B], sum[NR_G_RB] + s * cr * cb, sum[NR_G_BB] + s * cb * cb + ridge } };
    // d^2: mean chroma' (Cov + ridge)^-1 mean chroma, Cov from the centered sums.
    const double covRr = sum[NR_G_RR] / s + NR_GREY_SPREAD * NR_GREY_SPREAD + rounding, covRb = sum[NR_G_RB] / s,
                 covBb = sum[NR_G_BB] / s + NR_GREY_SPREAD * NR_GREY_SPREAD + rounding;
    const double det2 = covRr * covBb - covRb * covRb;
    const double xr = det2 > 0.0 ? (cr * covBb - cb * covRb) / det2 : 0.0,
                 xb = det2 > 0.0 ? (cb * covRr - cr * covRb) / det2 : 0.0;
    const double trust = reach ? NR_GREY_REACH / (NR_GREY_REACH + std::max(xr * cr + xb * cb, 0.0)) : 1.0;
    auto det3 = [](const double (&a)[3][3]) {
        return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
               a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    };
    const double d = det3(m);
    auto intercept = [&](double t, double rt, double bt) {
        double a[3][3];
        std::memcpy(a, m, sizeof a);
        a[0][0] = t;
        a[1][0] = rt;
        a[2][0] = bt;
        return d != 0.0 ? det3(a) / d : 0.0;
    };
    const double shrink = s / (s + prior);
    const double fitR = intercept(sum[NR_G_TINT_R], sum[NR_G_R_TINT_R] + s * cr * mr, sum[NR_G_B_TINT_R] + s * cb * mr);
    const double fitB = intercept(sum[NR_G_TINT_B], sum[NR_G_R_TINT_B] + s * cr * mb, sum[NR_G_B_TINT_B] + s * cb * mb);
    *tintR = (mr + trust * (fitR - mr)) * shrink;
    *tintB = (mb + trust * (fitB - mb)) * shrink;
}

// TakeCastOff's colour: the tint (red and blue over green, in EV) divided out of the model's colour at a pixel whose
// light in the model's input is `light`, fading out through the shoulder.
F3 TakeTintOff(F3 chroma, F3 light, float tintR, float tintB, float s)
{
    const float luminance = Dot(light, kLuma);
    if (!(luminance > kChromaFloor))
        return chroma;
    const float room = Min(Max((1.0f - Max3(light)) / (1.0f - s), 0.0f), 1.0f);
    tintR *= room;
    tintB *= room;
    const F3 own = light / luminance;
    const F3 sum = own + chroma;
    const F3 c = { sum.r * std::exp2(-tintR), sum.g, sum.b * std::exp2(-tintB) };
    const float y = Dot(c, kLuma);
    return y > 0.0f ? c / y - own : chroma;
}

F3 Composite(F3 frame, F3 pe, F3 me, float white, bool linear, const Knobs& k)
{
    const F3 p = ProxyLinear(pe);
    const F3 o = ModelLinear(me, pe);
    return ApplyChange(frame, ModelGain(p, o), ModelChroma(p, o), white, linear, k);
}

// ModelScale: the light the model's input holds for a frame value, the guide, the colour change from its red and blue.
F3 ProxyLight(F3 frame, float white, bool linear, float s)
{
    if (!linear)
        return SrgbDecode(Saturate(Clean(frame)));
    const F3 e = EncodeLinear(frame, white, s);
    return { Min(e.r, 1.0f), Min(e.g, 1.0f), Min(e.b, 1.0f) };
}
float Guide(F3 p) { return std::log2(Dot(p, kLuma) + kGainFloor); }
F3 ChromaFromRedBlue(float r, float b) { return { r, -(kLuma.r * r + kLuma.b * b) / kLuma.g, b }; }
const float kFitEps = 0.02f; // nr_fit.hlsl

unsigned ZebraClass(F3 pe, bool linear, float s)
{
    if (!linear)
        return 0;
    const float m = Max3(SrgbDecode(Saturate(pe)));
    if (m > s + kHeavyU * (1.0f - s))
        return 2;
    return m > s ? 1 : 0;
}

} // namespace ref

ref::F3 Rgb(const Pixel& p) { return { p.r, p.g, p.b }; }
Pixel WithAlpha(ref::F3 c, float a) { return { c.r, c.g, c.b, a }; }
bool Finite(const Pixel& p) { return std::isfinite(p.r) && std::isfinite(p.g) && std::isfinite(p.b); }

// ---------------------------------------------------------------------------------------------------------------
// The device, and the same root signature as dxgi.dll's (nr_shared.h): the constants, then t0-t6, u0-u2.

struct Gpu
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t fenceValue = 0;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* nr = nullptr;
    ID3D12PipelineState* stats = nullptr;
    ID3D12PipelineState* nrRef = nullptr;
    ID3D12PipelineState* statsRef = nullptr;
    ID3D12PipelineState* fit = nullptr;
    ID3D12PipelineState* warp = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    UINT increment = 0;
    unsigned nextTable = 0;
    std::vector<ID3D12Resource*> staging; // upload and readback buffers of the list being recorded
};
Gpu g;

constexpr unsigned kTables = 64;
constexpr unsigned kSrvs = 7;           // a table: t0-t6, then u0-u2
constexpr unsigned kSlots = kSrvs + 3;

void Submit()
{
    Must(g.list->Close(), "Close");
    ID3D12CommandList* lists[] = { g.list };
    g.queue->ExecuteCommandLists(1, lists);
    Must(g.queue->Signal(g.fence, ++g.fenceValue), "Signal");
    if (g.fence->GetCompletedValue() < g.fenceValue)
    {
        Must(g.fence->SetEventOnCompletion(g.fenceValue, g.event), "SetEventOnCompletion");
        WaitForSingleObject(g.event, INFINITE);
    }
    const HRESULT removed = g.device->GetDeviceRemovedReason();
    if (FAILED(removed))
        Die("the device was removed", removed);
    Must(g.allocator->Reset(), "allocator Reset");
    Must(g.list->Reset(g.allocator, nullptr), "list Reset");
    for (ID3D12Resource* r : g.staging)
        r->Release();
    g.staging.clear();
    g.nextTable = 0;
}

void Init(bool software)
{
    IDXGIAdapter* adapter = nullptr;
    if (software)
    {
        // No implicit device selection or hardware fallback. Avoid the project's dxgi.dll beside the test.
        const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dxgi)
            Die("system DXGI", HRESULT_FROM_WIN32(GetLastError()));
        const auto factoryFn = std::bit_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
        if (!factoryFn)
            Die("system CreateDXGIFactory1", HRESULT_FROM_WIN32(GetLastError()));
        IDXGIFactory4* factory = nullptr;
        Must(factoryFn(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        Must(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
        factory->Release();
        Say("WARP software adapter, output tests only");
    }
    Must(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g.device)), "D3D12CreateDevice");
    if (adapter)
        adapter->Release();
    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Must(g.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&g.queue)), "CreateCommandQueue");
    Must(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator)),
         "CreateCommandAllocator");
    Must(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator, nullptr, IID_PPV_ARGS(&g.list)),
         "CreateCommandList");
    Must(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)), "CreateFence");
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kSrvs;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kSlots - kSrvs;
    ranges[1].OffsetInDescriptorsFromTableStart = kSrvs;
    D3D12_ROOT_PARAMETER parameters[2] = {};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = NR_CONSTANTS_DWORDS;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 2;
    parameters[1].DescriptorTable.pDescriptorRanges = ranges;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 2;
    desc.pParameters = parameters;
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    Must(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error), "D3D12SerializeRootSignature");
    Must(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)),
         "CreateRootSignature");
    blob->Release();

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline = {};
    pipeline.pRootSignature = g.root;
    pipeline.CS = { nr_cso, sizeof nr_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.nr)), "CreateComputePipelineState(nr)");
    pipeline.CS = { nr_stats_cso, sizeof nr_stats_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.stats)),
         "CreateComputePipelineState(nr_stats)");
    pipeline.CS = { nr_ref_cso, sizeof nr_ref_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.nrRef)), "CreateComputePipelineState(nr_ref)");
    pipeline.CS = { nr_stats_ref_cso, sizeof nr_stats_ref_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.statsRef)), "CreateComputePipelineState(stats_ref)");
    pipeline.CS = { nr_fit_ref_cso, sizeof nr_fit_ref_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.fit)), "CreateComputePipelineState(nr_fit)");
    pipeline.CS = { nr_warp_cso, sizeof nr_warp_cso };
    Must(g.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&g.warp)), "CreateComputePipelineState(nr_warp)");

    D3D12_DESCRIPTOR_HEAP_DESC heap = {};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kTables * kSlots;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Must(g.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&g.heap)), "CreateDescriptorHeap");
    g.increment = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

bool TypedLoad(DXGI_FORMAT format)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {};
    support.Format = format;
    return SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
           (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
}

ID3D12Resource* MakeTexture(DXGI_FORMAT format, UINT width, UINT height, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    // The game's exposure texture is a plain one, as a game's would be. Every other texture here is written by a
    // shader, the scene white point too (R32_FLOAT as well, made in the UAV state).
    const bool plain = format == DXGI_FORMAT_R32_FLOAT && state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    desc.Flags = plain ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* resource = nullptr;
    Must(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)),
         "CreateCommittedResource(texture)");
    return resource;
}

ID3D12Resource* MakeBuffer(UINT64 bytes, D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    const D3D12_RESOURCE_STATES state = type == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                        : type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                           : D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* resource = nullptr;
    Must(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)),
         "CreateCommittedResource(buffer)");
    return resource;
}

// A real cross-queue FG handoff, without requiring DLSS-G. Deliberately
// leave the compute list unsubmitted until the producer has finished.
void TestFGCompletion()
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    constexpr auto queues = D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT | D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE;
    if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
        (options.WriteBufferImmediateSupportFlags & queues) != queues)
    {
        Say("skip  Pre-FG: both queues must support immediate writes");
        return;
    }
    ID3D12GraphicsCommandList2 *producer{}, *consumer{};
    ID3D12CommandQueue* queue{};
    ID3D12CommandAllocator* allocator{};
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    Must(g.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "FG queue");
    Must(g.device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)), "FG allocator");
    Must(g.device->CreateCommandList(0, desc.Type, allocator, nullptr, IID_PPV_ARGS(&consumer)), "FG list");
    Must(g.list->QueryInterface(IID_PPV_ARGS(&producer)), "FG producer");
    auto* marks = MakeBuffer(8, D3D12_HEAP_TYPE_READBACK);
    void* data{};
    Must(marks->Map(0, nullptr, &data), "FG readback");
    auto* words = static_cast<uint32_t*>(data);
    const auto landed = [&](uint64_t writer) { return *static_cast<volatile uint32_t*>(data) == writer; };
    const auto write = [&](ID3D12GraphicsCommandList2* list, unsigned index, unsigned value) {
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p{marks->GetGPUVirtualAddress() + index * 4, value};
        const auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        list->WriteBufferImmediate(1, &p, &mode);
    };
    write(producer, 0, 0);
    write(producer, 1, 1);
    Submit();
    NrFGUse use{42, 2, true, false};
    write(producer, 0, 42);
    write(consumer, 1, 2);
    Must(consumer->Close(), "FG close");
    Check(!use.Returned(words + 1, landed), "Pre-FG: unsubmitted producer retained");
    Submit();
    Check(landed(42) && !use.Returned(words + 1, landed), "Pre-FG: old consumer stamp cannot retire this borrow");
    ID3D12CommandList* lists[]{consumer};
    queue->ExecuteCommandLists(1, lists);
    Must(queue->Signal(g.fence, ++g.fenceValue), "FG completion");
    Must(g.fence->SetEventOnCompletion(g.fenceValue, nullptr), "FG wait");
    use.busy = true;
    Check(!use.Returned(words + 1, landed), "Pre-FG: CPU still owns the parameter");
    use.busy = false;
    Check(!use.Returned(nullptr, landed) && use.Returned(words + 1, landed),
          "Pre-FG: resource retires only after both actual GPU stamps and CPU return");
    marks->Unmap(0, nullptr);
    marks->Release();
    producer->Release();
    consumer->Release();
    allocator->Release();
    queue->Release();
}

void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (before == after)
        return;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    g.list->ResourceBarrier(1, &barrier);
}

void UavBarrier(ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    g.list->ResourceBarrier(1, &barrier);
}

// Writes `data` (rows packed tightly) into a texture that is in `state`, and leaves it there.
void Upload(ID3D12Resource* texture, const std::vector<uint8_t>& data, UINT bytesPerPixel, D3D12_RESOURCE_STATES state)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    g.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    ID3D12Resource* staging = MakeBuffer(total, D3D12_HEAP_TYPE_UPLOAD);
    g.staging.push_back(staging);
    uint8_t* mapped = nullptr;
    Must(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map(upload)");
    const size_t packed = size_t(desc.Width) * bytesPerPixel;
    for (UINT y = 0; y < rows; ++y)
        std::memcpy(mapped + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch, data.data() + y * packed, packed);
    staging->Unmap(0, nullptr);
    Barrier(texture, state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION to = {};
    to.pResource = texture;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = staging;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(texture, D3D12_RESOURCE_STATE_COPY_DEST, state);
}

// Runs everything recorded so far plus a copy of the texture (in `state`, left there), and returns its rows packed.
std::vector<uint8_t> Read(ID3D12Resource* texture, UINT bytesPerPixel, D3D12_RESOURCE_STATES state)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    g.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    ID3D12Resource* staging = MakeBuffer(total, D3D12_HEAP_TYPE_READBACK);
    staging->AddRef(); // kept past Submit, which releases the list's staging buffers
    g.staging.push_back(staging);
    Barrier(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION to = {};
    to.pResource = staging;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    Submit();
    const size_t packed = size_t(desc.Width) * bytesPerPixel;
    std::vector<uint8_t> out(packed * rows);
    uint8_t* mapped = nullptr;
    Must(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map(readback)");
    for (UINT y = 0; y < rows; ++y)
        std::memcpy(out.data() + y * packed, mapped + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch, packed);
    staging->Unmap(0, nullptr);
    staging->Release();
    return out;
}

// The same for a buffer in `state`.
std::vector<uint32_t> ReadBuffer(ID3D12Resource* buffer, UINT64 bytes, D3D12_RESOURCE_STATES state)
{
    ID3D12Resource* staging = MakeBuffer(bytes, D3D12_HEAP_TYPE_READBACK);
    staging->AddRef();
    g.staging.push_back(staging);
    Barrier(buffer, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->CopyBufferRegion(staging, 0, buffer, 0, bytes);
    Barrier(buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    Submit();
    std::vector<uint32_t> out(size_t(bytes / 4));
    void* mapped = nullptr;
    Must(staging->Map(0, nullptr, &mapped), "Map(readback buffer)");
    std::memcpy(out.data(), mapped, out.size() * 4);
    staging->Unmap(0, nullptr);
    staging->Release();
    return out;
}

// Writes `words` into a buffer resting in `state`, and leaves it there, as a pass would have left them.
void UploadBuffer(ID3D12Resource* buffer, const std::vector<uint32_t>& words, D3D12_RESOURCE_STATES state)
{
    const UINT64 bytes = UINT64(words.size()) * 4;
    ID3D12Resource* staging = MakeBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD);
    g.staging.push_back(staging);
    void* mapped = nullptr;
    Must(staging->Map(0, nullptr, &mapped), "Map(upload buffer)");
    std::memcpy(mapped, words.data(), size_t(bytes));
    staging->Unmap(0, nullptr);
    Barrier(buffer, state, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->CopyBufferRegion(buffer, 0, staging, 0, bytes);
    Barrier(buffer, D3D12_RESOURCE_STATE_COPY_DEST, state);
}

struct View
{
    ID3D12Resource* resource = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
};

D3D12_CPU_DESCRIPTOR_HANDLE Cpu(unsigned slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = g.heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(slot) * g.increment;
    return handle;
}

unsigned NextTable()
{
    if (g.nextTable == kTables)
        Die("out of descriptor tables", E_FAIL);
    return g.nextTable++ * kSlots;
}

void WriteSrvs(unsigned table, const View (&srvs)[kSrvs])
{
    for (unsigned i = 0; i < kSrvs; ++i)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = srvs[i].format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g.device->CreateShaderResourceView(srvs[i].resource, &srv, Cpu(table + i));
    }
}

void WriteTextureUav(unsigned slot, View view)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = view.format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(view.resource, nullptr, &uav, Cpu(slot));
}

// A descriptor table of nr.hlsl or nr_stats.hlsl as dxgi.dll lays it out; slots left empty hold null descriptors.
// t4-t6 are the fit's textures, which only the composite with ModelScale reads.
unsigned Table(View t0, View t1, View t2, View t3, View u0, ID3D12Resource* u1 = nullptr, UINT64 u1Bytes = 0,
               View t4 = {}, View t5 = {}, View t6 = {})
{
    const unsigned table = NextTable();
    WriteSrvs(table, { t0, t1, t2, t3, t4, t5, t6 });
    WriteTextureUav(table + kSrvs, u0);
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw = {};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Buffer.NumElements = u1 != nullptr ? UINT(u1Bytes / 4) : 1;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.device->CreateUnorderedAccessView(u1, nullptr, &raw, Cpu(table + kSrvs + 1));
    WriteTextureUav(table + kSrvs + 2, {});
    return table;
}

// The fit's table (nr_fit.hlsl): the model's output and its input, then its three textures through u0-u2.
unsigned FitTable(View model, View proxy, View slope, View value, View raw)
{
    const unsigned table = NextTable();
    WriteSrvs(table, { {}, model, proxy, {}, {}, {}, {} });
    WriteTextureUav(table + kSrvs, slope);
    WriteTextureUav(table + kSrvs + 1, value);
    WriteTextureUav(table + kSrvs + 2, raw);
    return table;
}

void Dispatch(ID3D12PipelineState* pipeline, unsigned table, const NrConstants& c, UINT groupsX, UINT groupsY,
              UINT groupsZ = 1)
{
    ID3D12DescriptorHeap* heaps[] = { g.heap };
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.root);
    // Exercise the actual DLL shaders for current settings. The comparison cases
    // below can also request raw NR, legacy composite or non-regional lighting.
    constexpr unsigned pure = NR_FLAG_PURE | NR_FLAG_PROTECT;
    const bool legacy = (c.flags & pure) != pure || (c.flags & (NR_FLAG_CAST | NR_FLAG_GAME_LIGHT)) ||
                        ((c.flags & NR_FLAG_STABILIZE) && !(c.flags & NR_FLAG_STABLE_SCENE));
    if (pipeline == g.nr && legacy && (c.mode == NR_MODE_COMPOSITE || c.mode == NR_MODE_RANGE_SAMPLE))
        pipeline = g.nrRef;
    if (pipeline == g.stats && (c.mode == NR_STATS_CAST || c.mode == NR_STATS_SPREAD ||
                                c.mode == NR_STATS_LIGHT_FIELD || (legacy && c.mode == NR_STATS_STABILIZE) ||
                                (legacy && c.mode == NR_STATS_GAIN)))
        pipeline = g.statsRef;
    g.list->SetPipelineState(pipeline);
    g.list->SetComputeRoot32BitConstants(0, NR_CONSTANTS_DWORDS, &c, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE handle = g.heap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += UINT64(table) * g.increment;
    g.list->SetComputeRootDescriptorTable(1, handle);
    g.list->Dispatch(groupsX, groupsY, groupsZ);
}

UINT Groups(UINT size, UINT per) { return (size + per - 1) / per; }

// ---------------------------------------------------------------------------------------------------------------
// A synthetic frame: a ramp from 12 EV below the white point to 6 above, in six colours, with a NaN, an infinity,
// negative, zero and tiny values in its first row, inside a larger texture whose border must never change. A
// display-encoded frame is a plain 0..1 ramp in the same colours.

constexpr float kWhite = 2.5f;

struct Scene
{
    const Format* format = nullptr;
    UINT width = 0, height = 0;  // the frame
    UINT baseX = 0, baseY = 0;   // where it lies in the texture
    UINT textureWidth = 0, textureHeight = 0;
    std::vector<uint8_t> bytes;  // the texture as uploaded
    std::vector<Pixel> texture;  // the same, decoded: what the GPU reads
    ID3D12Resource* output = nullptr;   // the game's Output, in the UAV state between steps
    ID3D12Resource* proxy = nullptr;    // RGBA16F, UAV between steps
    ID3D12Resource* model = nullptr;    // RGBA16F, NPSR between steps
    ID3D12Resource* exposure = nullptr; // R32_FLOAT 1x1, NPSR

    const Pixel& Frame(UINT x, UINT y) const { return texture[size_t(y + baseY) * textureWidth + x + baseX]; }
};

Pixel SceneValue(const Format& f, UINT x, UINT y, UINT width)
{
    static const float kHues[6][3] = { { 1.0f, 1.0f, 1.0f },   { 1.0f, 0.62f, 0.31f }, { 0.33f, 1.0f, 0.41f },
                                       { 0.27f, 0.36f, 1.0f }, { 1.0f, 0.06f, 0.03f }, { 0.03f, 0.91f, 1.0f } };
    const float* hue = kHues[(y / 3) % 6];
    if (!f.linear)
    {
        const float v = (float(x) + 0.5f) / float(width);
        return { v * hue[0], v * hue[1], v * hue[2], 0.75f };
    }
    if (y == 0 && x < 6)
    {
        switch (x)
        {
        case 0: return { NAN, 0.5f, 0.5f, 0.75f };
        case 1: return { 0.5f, INFINITY, 0.5f, 0.75f };
        case 2: return { -0.5f, 0.2f, 0.2f, 0.75f };
        case 3: return { 0.0f, 0.0f, 0.0f, 0.75f };
        case 4: return { 1.0e-9f, 0.0f, 0.0f, 0.75f };
        default: return { -0.0f, -0.0f, -0.0f, 0.75f };
        }
    }
    const float ev = -12.0f + 18.0f * (float(x) + 0.37f) / float(width);
    const float v = kWhite * std::exp2(ev);
    return { v * hue[0], v * hue[1], v * hue[2], 0.75f };
}

// A scene whose frame is value(x, y), in a texture `border` wider on each side (and half that above and below).
Scene MakeSceneOf(const Format& f, UINT width, UINT height, UINT border, const std::function<Pixel(UINT, UINT)>& value)
{
    Scene s;
    s.format = &f;
    s.width = width;
    s.height = height;
    s.baseX = border;
    s.baseY = border / 2;
    s.textureWidth = width + 2 * border;
    s.textureHeight = height + border;
    s.bytes.resize(size_t(s.textureWidth) * s.textureHeight * f.bytes);
    s.texture.resize(size_t(s.textureWidth) * s.textureHeight);
    for (UINT y = 0; y < s.textureHeight; ++y)
    {
        for (UINT x = 0; x < s.textureWidth; ++x)
        {
            const bool inside = x >= s.baseX && x < s.baseX + width && y >= s.baseY && y < s.baseY + height;
            const Pixel p = inside ? value(x - s.baseX, y - s.baseY) : Pixel { 0.5f, 0.25f, 0.125f, 0.5f };
            const size_t i = size_t(y) * s.textureWidth + x;
            Encode(f, p, s.bytes.data() + i * f.bytes);
            s.texture[i] = Decode(f, s.bytes.data() + i * f.bytes);
        }
    }
    s.output = MakeTexture(f.dxgi, s.textureWidth, s.textureHeight, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    s.proxy = MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    s.model = MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.exposure = MakeTexture(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return s;
}

Scene MakeScene(const Format& f, UINT width, UINT height, UINT border)
{
    return MakeSceneOf(f, width, height, border, [&f, width](UINT x, UINT y) { return SceneValue(f, x, y, width); });
}

void Drop(Scene& s)
{
    ID3D12Resource* const resources[] = { s.output, s.proxy, s.model, s.exposure };
    for (ID3D12Resource* r : resources)
    {
        if (r != nullptr)
            r->Release();
    }
    s = {};
}

// Reference paths are test fixtures. Production Settings has no output or exposure mode selectors.
enum class OutputMode { Composite, Unrestricted, PureNR, PurePlus };
enum class ExposureStability { Off, NR, Scene, Game };

// The settings of one run of the passes, as nr_dx12.cpp turns the ini keys into constants.
struct Setup
{
    bool linear = true;
    float whiteScale = kWhite;
    bool useExposure = false;
    float exposure = 1.0f;
    ref::Knobs knobs;
    uint32_t frame = 12345;
    UINT modelWidth = 0, modelHeight = 0; // ModelScale: the model's picture; 0 = the frame's size
    float castColour = 0.0f; // 1 - GlobalColour
    NrGrade grade;
    OutputMode outputMode = OutputMode::Composite;
    ExposureStability stability = ExposureStability::Scene;
    float nrContrast = 90.0f;
    bool nrSky = true;
    bool matchRange = false;
    bool localHdr = false;
    UINT splitX = 0;
    UINT transfer = 0;
};

UINT ModelW(const Scene& s, const Setup& u) { return u.modelWidth != 0 ? u.modelWidth : s.width; }
UINT ModelH(const Scene& s, const Setup& u) { return u.modelHeight != 0 ? u.modelHeight : s.height; }
float StatsScale(const Scene& s, const Setup& u) { return NrStatsScale(ModelW(s, u), ModelH(s, u)); }

NrConstants Constants(const Scene& s, const Setup& u, uint32_t mode)
{
    NrConstants c = {};
    c.mode = mode;
    c.width = s.width;
    c.height = s.height;
    c.baseX = s.baseX;
    c.baseY = s.baseY;
    c.frame = u.frame;
    c.whiteScale = u.whiteScale;
    c.shoulder = u.knobs.shoulder;
    Settings settings;
    settings.detailStrength = u.knobs.detail;
    settings.colourStrength = u.knobs.colour;
    settings.maxGainEV = u.knobs.maxGain;
    settings.highlightColour = std::log2(u.knobs.peak);
    settings.globalColour = 1.0f - u.castColour;
    settings.grade = u.grade;
    settings.adaptive = u.stability == ExposureStability::Scene || u.stability == ExposureStability::Game;
    settings.nrSky = u.nrSky;
    NrSetOutput(c, settings);
    // Generate old flags only for the comparison shaders.
    if (u.outputMode != OutputMode::PurePlus)
    {
        c.flags = 0;
        c.lightCols = c.lightRows = 0;
        if (u.outputMode == OutputMode::PureNR)
            c.flags = NR_FLAG_PURE;
        else
        {
            if (u.outputMode == OutputMode::Unrestricted)
                c.flags = NR_FLAG_UNRESTRICTED;
            c.detail = u.knobs.detail;
            c.colour = u.knobs.colour;
            c.castColour = u.castColour;
            NrSetColour(c, u.grade);
        }
    }
    else if (u.stability == ExposureStability::Game && c.detail > 0.0f)
    {
        c.flags |= NR_FLAG_GAME_LIGHT;
        c.nrContrast = u.nrContrast * 0.01f;
    }
    if (u.linear)
        c.flags |= NR_FLAG_LINEAR_HDR | u.transfer;
    if (u.useExposure)
        c.flags |= NR_FLAG_EXPOSURE;
    c.modelWidth = ModelW(s, u);
    c.modelHeight = ModelH(s, u);
    c.statsScale = StatsScale(s, u);
    c.stepX = float(s.width) / float(c.modelWidth);
    c.stepY = float(s.height) / float(c.modelHeight);
    if (c.modelWidth != s.width || c.modelHeight != s.height)
        c.flags |= NR_FLAG_SCALED;
    c.splitX = u.splitX;
    if (u.localHdr) c.reserved |= NR_LOCAL_HDR;
    if (c.castColour > 0.0f)
        c.flags |= NR_FLAG_CAST;
    return c;
}

float WhiteOf(const Setup& u) { return u.linear ? ref::WhitePoint(u.whiteScale, u.useExposure, u.exposure) : 1.0f; }

View OutputView(const Scene& s) { return { s.output, s.format->dxgi }; }
View ExposureView(const Scene& s, const Setup& u) { return u.useExposure ? View { s.exposure, DXGI_FORMAT_R32_FLOAT } : View {}; }

// The game's frame back into the Output, the exposure value into its texture.
void Reset(Scene& s, const Setup& u)
{
    Upload(s.output, s.bytes, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    std::vector<uint8_t> exposure(4);
    std::memcpy(exposure.data(), &u.exposure, 4);
    Upload(s.exposure, exposure, 4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

// Records the encode: Output -> proxy, over the model's picture. The Output is back in UAV and the proxy still in UAV
// afterwards.
void RecordEncode(Scene& s, const Setup& u)
{
    Barrier(s.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const unsigned table = Table(OutputView(s), {}, {}, ExposureView(s, u), { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT });
    Dispatch(g.nr, table, Constants(s, u, NR_MODE_ENCODE), Groups(ModelW(s, u), 8), Groups(ModelH(s, u), 8));
    Barrier(s.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    UavBarrier(s.proxy);
}

std::vector<Pixel> DecodeAll(const Format& f, const std::vector<uint8_t>& bytes)
{
    std::vector<Pixel> out(bytes.size() / f.bytes);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = Decode(f, bytes.data() + i * f.bytes);
    return out;
}

std::vector<uint8_t> Encode(const std::vector<Pixel>& pixels)
{
    std::vector<uint8_t> out(pixels.size() * 8);
    for (size_t i = 0; i < pixels.size(); ++i)
        Encode(kHalf, pixels[i], out.data() + i * 8);
    return out;
}

// Encodes and reads the proxy back (as half floats) and decoded.
std::vector<uint8_t> EncodeAndReadProxy(Scene& s, const Setup& u)
{
    Reset(s, u);
    RecordEncode(s, u);
    return Read(s.proxy, 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

// The CPU encode of frame pixel (x, y).
Pixel ExpectedProxy(const Scene& s, const Setup& u, UINT x, UINT y)
{
    const Pixel& f = s.Frame(x, y);
    if (!u.linear)
        return WithAlpha(ref::Saturate(ref::Clean(Rgb(f))), 1.0f);
    const float white = WhiteOf(u);
    const ref::F3 c = Rgb(f);
    ref::F3 e = ref::EncodeLinear(c, white, u.knobs.shoulder);
    e = { ref::Min(e.r, 1.0f), ref::Min(e.g, 1.0f), ref::Min(e.b, 1.0f) };
    return WithAlpha(ref::SrgbEncode(e), 1.0f);
}

void CheckEncode(Scene& s, const Setup& u, const char* what)
{
    const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    size_t bad = 0;
    UINT firstX = 0, firstY = 0;
    Pixel got, want;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const Pixel p = proxy[size_t(y) * s.width + x];
            const Pixel e = ExpectedProxy(s, u, x, y);
            if (!ClosePixel(kHalf, p, e) || p.a != 1.0f)
            {
                if (bad++ == 0)
                    firstX = x, firstY = y, got = p, want = e;
            }
        }
    }
    if (bad == 0)
        Check(true, "encode, %s, %s: %ux%u pixels as the CPU formula", s.format->name, what, s.width, s.height);
    else
        Check(false, "encode, %s, %s: %zu pixels differ; first (%u,%u) got %g %g %g %g, want %g %g %g", s.format->name,
              what, bad, firstX, firstY, got.r, got.g, got.b, got.a, want.r, want.g, want.b);
}

// A model: the proxy's linear light changed by `change`, clipped to 0..1 and sRGB-encoded again as half floats.
std::vector<Pixel> MakeModel(const std::vector<Pixel>& proxy, const std::function<ref::F3(ref::F3, size_t)>& change)
{
    std::vector<Pixel> model(proxy.size());
    for (size_t i = 0; i < proxy.size(); ++i)
    {
        ref::F3 o = change(ref::ProxyLinear(Rgb(proxy[i])), i);
        o = { std::clamp(o.r, 0.0f, 1.0f), std::clamp(o.g, 0.0f, 1.0f), std::clamp(o.b, 0.0f, 1.0f) };
        model[i] = Quantise(kHalf, WithAlpha(ref::SrgbEncode(o), 1.0f));
    }
    return model;
}

// Runs encode, the given model output, and the composite; returns the Output texture's bytes.
std::vector<uint8_t> RunComposite(Scene& s, const Setup& u, const std::vector<uint8_t>& modelBytes)
{
    Reset(s, u);
    RecordEncode(s, u);
    Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    constexpr UINT64 bytes = NR_STABILITY_BYTES + NR_RANGE_BYTES;
    auto* probes = u.matchRange ? MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT) : nullptr;
    const unsigned table = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT }, { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                 ExposureView(s, u), OutputView(s), probes, bytes);
    auto c = Constants(s, u, NR_MODE_COMPOSITE);
    if (probes)
    {
        auto probe = NrWhite::RangeProbe(c);
        const auto cols = NrRangeCols(c.width), rows = NrRangeRows(c.height);
        Barrier(probes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Dispatch(g.nr, table, probe, Groups(2 * cols, 8), Groups(rows, 8));
        UavBarrier(s.output);
        UavBarrier(probes);
        probe.mode = NR_STATS_RANGE;
        Dispatch(g.stats, table, probe, 1, 1);
        UavBarrier(probes);
        c.reserved |= NR_MATCH_RANGE;
    }
    Dispatch(g.nr, table, c, Groups(s.width, 8), Groups(s.height, 8));
    Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto result = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (probes) probes->Release();
    return result;
}

// What the composite must leave in texture pixel i (x, y in the texture), given the proxy and model the GPU used.
// `exact` is set when the pixel must be the game's own bits.
Pixel ExpectedOutput(const Scene& s, const Setup& u, const std::vector<Pixel>& proxy, const std::vector<Pixel>& model,
                     UINT tx, UINT ty, bool* exact)
{
    const size_t i = size_t(ty) * s.textureWidth + tx;
    *exact = true;
    if (tx < s.baseX || tx >= s.baseX + s.width || ty < s.baseY || ty >= s.baseY + s.height)
        return s.texture[i];
    const UINT x = tx - s.baseX, y = ty - s.baseY;
    Pixel frame = s.texture[i];
    const float white = WhiteOf(u);
    bool written = false;
    Pixel result = frame;
    const Pixel& pe = proxy[size_t(y) * s.width + x];
    const Pixel& me = model[size_t(y) * s.width + x];
    if (u.knobs.detail != 0.0f && Finite(frame) && (me.r != pe.r || me.g != pe.g || me.b != pe.b))
    {
        const ref::F3 r = ref::Composite(Rgb(frame), Rgb(pe), Rgb(me), white, u.linear, u.knobs);
        result = { r.r, r.g, r.b, frame.a };
        written = true;
    }
    *exact = !written;
    return written ? Quantise(*s.format, result) : result;
}

// What the composite must leave in a texture pixel, and whether that is the game's own bits.
using Expected = std::function<Pixel(UINT tx, UINT ty, bool* exact)>;

// Compares a composite's Output with the CPU: untouched pixels bit for bit, the rest within two steps of the format,
// or within `spread` times the pixel's largest channel. ModelScale needs that: there a channel is the sum of terms as
// large as the pixel's largest, which the GPU's float maths and the CPU's can part on by a few millionths of that, and
// where they nearly cancel (a colour change taking a small channel to almost nothing) two steps of what is left are
// less than that.
void CheckOutput(const Scene& s, const std::vector<uint8_t>& output, const Expected& expected, const char* what,
                 float spread = 0.0f)
{
    size_t bad = 0, changed = 0;
    UINT firstX = 0, firstY = 0, worstX = 0, worstY = 0;
    Pixel got, want, worstGot, worstWant;
    float worst = 0.0f; // the largest miss in a channel, over the pixel's largest channel
    for (UINT ty = 0; ty < s.textureHeight; ++ty)
    {
        for (UINT tx = 0; tx < s.textureWidth; ++tx)
        {
            bool exact = false;
            const Pixel e = expected(tx, ty, &exact);
            const size_t i = size_t(ty) * s.textureWidth + tx;
            const Pixel o = Decode(*s.format, output.data() + i * s.format->bytes);
            bool ok;
            if (exact)
                ok = std::memcmp(output.data() + i * s.format->bytes, s.bytes.data() + i * s.format->bytes,
                                 s.format->bytes) == 0;
            else
            {
                ++changed;
                const float slack = spread * std::max({ std::fabs(e.r), std::fabs(e.g), std::fabs(e.b) });
                auto within = [&](int c, float value, float wanted)
                { return Close(*s.format, c, value, wanted) || std::fabs(value - wanted) <= slack; };
                ok = within(0, o.r, e.r) && within(1, o.g, e.g) && within(2, o.b, e.b) &&
                     (s.format->bytes == 4 && s.format->linear ? true : o.a == e.a);
            }
            if (!ok)
            {
                if (bad++ == 0)
                    firstX = tx, firstY = ty, got = o, want = e;
                const float scale = std::max({ std::fabs(e.r), std::fabs(e.g), std::fabs(e.b), 1.0e-30f });
                const float miss =
                    std::max({ std::fabs(o.r - e.r), std::fabs(o.g - e.g), std::fabs(o.b - e.b) }) / scale;
                if (!(miss <= worst)) // NaN counts as the worst
                    worst = miss, worstX = tx, worstY = ty, worstGot = o, worstWant = e;
            }
        }
    }
    if (bad == 0)
        Check(true, "composite, %s, %s: %zu pixels as the CPU formula, the other %zu bit for bit as they were",
              s.format->name, what, changed, size_t(s.textureWidth) * s.textureHeight - changed);
    else
        Check(false,
              "composite, %s, %s: %zu pixels wrong; first (%u,%u) got %g %g %g %g, want %g %g %g %g; worst "
              "(%u,%u), off by %g of its largest channel: got %g %g %g, want %g %g %g",
              s.format->name, what, bad, firstX, firstY, got.r, got.g, got.b, got.a, want.r, want.g, want.b, want.a,
              worstX, worstY, worst, worstGot.r, worstGot.g, worstGot.b, worstWant.r, worstWant.g, worstWant.b);
}

void CheckComposite(const Scene& s, const Setup& u, const std::vector<Pixel>& proxy, const std::vector<Pixel>& model,
                    const std::vector<uint8_t>& output, const char* what)
{
    CheckOutput(
        s, output,
        [&](UINT tx, UINT ty, bool* exact) { return ExpectedOutput(s, u, proxy, model, tx, ty, exact); }, what);
}

// The whole Output bit for bit as the game made it.
void CheckUntouched(const Scene& s, const std::vector<uint8_t>& output, const char* what)
{
    size_t bad = 0, first = 0;
    for (size_t i = 0; i < s.texture.size(); ++i)
    {
        const size_t at = i * s.format->bytes;
        if (std::memcmp(output.data() + at, s.bytes.data() + at, s.format->bytes) != 0 && bad++ == 0)
            first = i;
    }
    if (bad == 0)
        Check(true, "composite, %s, %s: the Output is bit for bit the game's (0 pixels differ)", s.format->name, what);
    else
    {
        const Pixel o = Decode(*s.format, output.data() + first * s.format->bytes);
        const Pixel& e = s.texture[first];
        Check(false,
              "composite, %s, %s: the Output is bit for bit the game's (%zu pixels differ; first (%zu,%zu) got "
              "%g %g %g %g, was %g %g %g %g)",
              s.format->name, what, bad, first % s.textureWidth, first / s.textureWidth, o.r, o.g, o.b, o.a, e.r, e.g,
              e.b, e.a);
    }
}

// The Output over the frame, in the game's units, for brightness ratios.
float Luma(const Pixel& p) { return 0.2126f * p.r + 0.7152f * p.g + 0.0722f * p.b; }

// Over the pixels where the model's change was not clipped and far above the gain floor, Output / frame luminance
// must be 2^ev: a check of the composite that does not lean on the CPU copy of its formula.
void CheckRatio(const Scene& s, const std::vector<Pixel>& proxy, const std::vector<uint8_t>& output, float ev,
                const char* what)
{
    size_t counted = 0, bad = 0;
    double worst = 0.0;
    for (UINT y = 1; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const ref::F3 p = ref::ProxyLinear(Rgb(proxy[size_t(y) * s.width + x]));
            // Both the proxy and the model below the shoulder and well above the floor.
            if (ref::Max3(p) > 0.08f || ref::Dot(p, ref::kLuma) < 0.02f)
                continue;
            const Pixel& f = s.Frame(x, y);
            const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
            const Pixel o = Decode(*s.format, output.data() + i * s.format->bytes);
            const double ratio = std::log2(double(Luma(o)) / double(Luma(f)));
            worst = std::max(worst, std::fabs(ratio - ev));
            ++counted;
            bad += std::fabs(ratio - ev) > (s.format->dxgi == DXGI_FORMAT_R11G11B10_FLOAT ? 0.06 : 0.02);
        }
    }
    Check(counted > 100 && bad == 0, "composite, %s, %s: Output / frame is %+.2f EV over %zu mid-tone pixels (worst "
                                     "off by %.3f EV)",
          s.format->name, what, double(ev), counted, worst);
}

// A model that pushes the brightest pixels to the top of its range (largest channel 1, hue kept), as one trained on
// 8-bit pictures does with a bright sky. They come back brighter by the plain ratio of the model's luminance over the
// proxy's (under 0.2 EV here), never by the MaxGainEV an inverse of the encode taken all the way to 1 would give them.
void CheckClippedWhite(Scene& s, const std::vector<Pixel>& proxy)
{
    Setup u;
    const float heavy = u.knobs.shoulder + ref::kHeavyU * (1.0f - u.knobs.shoulder);
    const std::vector<Pixel> clipped = MakeModel(proxy, [heavy](ref::F3 p, size_t) {
        return ref::Max3(p) > heavy ? p / ref::Max3(p) : p;
    });
    const std::vector<uint8_t> output = RunComposite(s, u, Encode(clipped));
    CheckComposite(s, u, proxy, clipped, output, "model pushes the heavy highlights to 1");
    size_t counted = 0;
    double worst = -100.0;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const ref::F3 p = ref::ProxyLinear(Rgb(proxy[size_t(y) * s.width + x]));
            const Pixel& f = s.Frame(x, y);
            if (ref::Max3(p) <= heavy || !std::isfinite(Luma(f)) || Luma(f) <= 0.0f)
                continue;
            const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
            const Pixel o = Decode(*s.format, output.data() + i * s.format->bytes);
            worst = std::max(worst, std::log2(double(Luma(o)) / double(Luma(f))));
            ++counted;
        }
    }
    Check(counted > 100 && worst < 0.3,
          "composite, %s: highlights the model pushed to 1 come back at most %+.2f EV brighter over %zu pixels "
          "(MaxGainEV 1)",
          s.format->name, worst, counted);
}

// ---------------------------------------------------------------------------------------------------------------
// The statistics (nr_stats.hlsl) against the CPU.

struct CpuStats
{
    uint32_t counts[NR_COUNTS] = {};
    uint32_t maxHist[NR_HIST_BINS] = {};
    uint32_t lumHist[NR_HIST_BINS] = {};
    uint32_t gainHist[NR_GAIN_BINS] = {};
    double global[NR_GLOBALS] = {};
    float largest = 0.0f;
};

int Bin(float value, float lowEv, float perEv, int bins)
{
    const float at = std::floor((std::log2(value) - lowEv) * perEv);
    return at < 0.0f ? -1 : at >= float(bins) ? bins : int(at);
}

CpuStats ExpectedStats(const Scene& s, const Setup& u, const std::vector<Pixel>& proxy, const std::vector<Pixel>& model)
{
    CpuStats c;
    const float white = WhiteOf(u);
    const float sh = u.knobs.shoulder;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            ++c.counts[NR_C_PIXELS];
            const Pixel& f = s.Frame(x, y);
            if (!Finite(f))
            {
                ++c.counts[NR_C_NONFINITE];
                continue;
            }
            if (f.r < 0.0f || f.g < 0.0f || f.b < 0.0f)
                ++c.counts[NR_C_NEGATIVE];
            const ref::F3 x3 = ref::Clean(Rgb(f)) / white;
            c.largest = std::max(c.largest, ref::Max3(ref::Clean(Rgb(f))));
            const float m = ref::Max3(x3);
            if (m <= 0.0f)
            {
                ++c.counts[NR_C_BLACK];
                ++c.counts[NR_C_DARK];
                continue;
            }
            const int bin = Bin(m, float(NR_HIST_EV_MIN), float(NR_HIST_PER_EV), NR_HIST_BINS);
            if (bin < 0)
                ++c.counts[NR_C_BELOW];
            else if (bin >= NR_HIST_BINS)
                ++c.counts[NR_C_ABOVE];
            else
                ++c.maxHist[bin];
            const float l = ref::Dot(x3, ref::kLuma);
            if (l > 0.0f)
            {
                const int lumBin = Bin(l, float(NR_HIST_EV_MIN), float(NR_HIST_PER_EV), NR_HIST_BINS);
                if (lumBin >= 0 && lumBin < NR_HIST_BINS)
                    ++c.lumHist[lumBin];
            }
            if (u.linear && m > sh)
                ++c.counts[NR_C_SHOULDER];
            if (u.linear && m > sh + ref::kHeavyT * (1.0f - sh))
                ++c.counts[NR_C_HEAVY];
            if (m < 0.5f / 255.0f / 12.92f)
                ++c.counts[NR_C_DARK];
        }
    }
    for (size_t i = 0; i < proxy.size(); ++i)
    {
        ++c.counts[NR_C_GAIN_PIXELS];
        const ref::F3 p = ref::ProxyLinear(Rgb(proxy[i]));
        const ref::F3 o = ref::ModelLinear(Rgb(model[i]), Rgb(proxy[i]));
        const float gain = ref::ModelGain(p, o) * u.knobs.detail;
        if (gain < -u.knobs.maxGain)
            ++c.counts[NR_C_GAIN_LOW];
        else if (gain > u.knobs.maxGain)
            ++c.counts[NR_C_GAIN_HIGH];
        const float at = std::clamp(std::floor((gain - float(NR_GAIN_EV_MIN)) * float(NR_GAIN_PER_EV)), 0.0f,
                                    float(NR_GAIN_BINS - 1));
        ++c.gainHist[int(at)];
        const ref::F3 chroma = ref::ModelChroma(p, o);
        if (std::fabs(chroma.r) + std::fabs(chroma.g) + std::fabs(chroma.b) > 0.05f)
            ++c.counts[NR_C_COLOUR];
        const double weight = ref::Dot(p, ref::kLuma);
        c.global[NR_G_WEIGHT] += weight;
        c.global[NR_G_GAIN] += weight * std::clamp(ref::ModelGain(p, o), -2.0f, 2.0f);
        const float grey = ref::Greyness(p, o, u.knobs.shoulder);
        if (grey > 0.0f)
        {
            c.global[NR_G_GREY] += grey;
            c.global[NR_G_TINT_R] += grey * ref::TintOf(o.r, p.r, p, o);
            c.global[NR_G_TINT_B] += grey * ref::TintOf(o.b, p.b, p, o);
            c.global[NR_G_CHROMA_R] += grey * std::log2(double(p.r) / double(p.g));
            c.global[NR_G_CHROMA_B] += grey * std::log2(double(p.b) / double(p.g));
        }
        c.global[NR_G_IN_R] += p.r;
        c.global[NR_G_IN_G] += p.g;
        c.global[NR_G_IN_B] += p.b;
    }
    // The spread pass: the same pixels' chroma and tint around the means of the sums above.
    const double grey = c.global[NR_G_GREY];
    if (grey * StatsScale(s, u) > 0.5 * Groups(ModelW(s, u), 32) * Groups(ModelH(s, u), 32))
    {
        const double mcr = c.global[NR_G_CHROMA_R] / grey, mcb = c.global[NR_G_CHROMA_B] / grey;
        const double mtr = c.global[NR_G_TINT_R] / grey, mtb = c.global[NR_G_TINT_B] / grey;
        for (size_t i = 0; i < proxy.size(); ++i)
        {
            const ref::F3 p = ref::ProxyLinear(Rgb(proxy[i]));
            const ref::F3 o = ref::ModelLinear(Rgb(model[i]), Rgb(proxy[i]));
            const float w = ref::Greyness(p, o, u.knobs.shoulder);
            if (!(w > 0.0f))
                continue;
            const double cr = std::log2(double(p.r) / double(p.g)) - mcr, cb = std::log2(double(p.b) / double(p.g)) - mcb;
            const double tr = ref::TintOf(o.r, p.r, p, o) - mtr, tb = ref::TintOf(o.b, p.b, p, o) - mtb;
            c.global[NR_G_RR] += w * cr * cr;
            c.global[NR_G_RB] += w * cr * cb;
            c.global[NR_G_BB] += w * cb * cb;
            c.global[NR_G_R_TINT_R] += w * cr * tr;
            c.global[NR_G_B_TINT_R] += w * cb * tr;
            c.global[NR_G_R_TINT_B] += w * cr * tb;
            c.global[NR_G_B_TINT_B] += w * cb * tb;
        }
    }
    return c;
}

// Histograms as running totals, allowing `slack` pixels to sit in a neighbouring bin (log2 at a bin's edge).
bool SameHistogram(const uint32_t* got, const uint32_t* want, int bins, uint32_t slack)
{
    int64_t a = 0, b = 0;
    for (int i = 0; i < bins; ++i)
    {
        a += got[i];
        b += want[i];
        if (std::llabs(a - b) > int64_t(slack))
            return false;
    }
    return a == b;
}

bool Near(uint32_t got, uint32_t want, uint32_t slack) { return (got > want ? got - want : want - got) <= slack; }

float Bits(uint32_t bits)
{
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

void CheckStats(Scene& s, const Setup& u, const std::vector<uint8_t>& modelBytes)
{
    const UINT64 bytes = NR_S_WORDS * 4;
    ID3D12Resource* stats = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    Reset(s, u);
    RecordEncode(s, u);
    Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(stats, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(s.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const unsigned input = Table(OutputView(s), {}, {}, ExposureView(s, u), {}, stats, bytes);
    const unsigned gain = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT }, { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                ExposureView(s, u), {}, stats, bytes);
    Dispatch(g.stats, input, Constants(s, u, NR_STATS_CLEAR), 1, 1);
    UavBarrier(stats);
    Dispatch(g.stats, input, Constants(s, u, NR_STATS_INPUT), Groups(s.width, 32), Groups(s.height, 32));
    UavBarrier(stats);
    Dispatch(g.stats, gain, Constants(s, u, NR_STATS_GAIN), Groups(s.width, 32), Groups(s.height, 32));
    if (u.outputMode != OutputMode::PurePlus)
    {
        UavBarrier(stats);
        Dispatch(g.statsRef, gain, Constants(s, u, NR_STATS_SPREAD), Groups(s.width, 32), Groups(s.height, 32));
    }
    Barrier(s.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<uint32_t> w = ReadBuffer(stats, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    stats->Release();

    const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    const std::vector<Pixel> model = DecodeAll(kHalf, modelBytes);
    const CpuStats e = ExpectedStats(s, u, proxy, model);
    const uint32_t* c = w.data() + NR_S_COUNTS;
    Check(w[NR_S_TAG_FIRST] == u.frame && w[NR_S_TAG_LAST] == u.frame,
          "statistics, %s: stamped %u and %u at the two ends (frame %u)", s.format->name, w[NR_S_TAG_FIRST],
          w[NR_S_TAG_LAST], u.frame);
    const bool exactCounts = c[NR_C_PIXELS] == e.counts[NR_C_PIXELS] && c[NR_C_NONFINITE] == e.counts[NR_C_NONFINITE] &&
                             c[NR_C_NEGATIVE] == e.counts[NR_C_NEGATIVE] && c[NR_C_BLACK] == e.counts[NR_C_BLACK] &&
                             c[NR_C_GAIN_PIXELS] == e.counts[NR_C_GAIN_PIXELS];
    Check(exactCounts, "statistics, %s: pixels %u/%u, not finite %u/%u, negative %u/%u, black %u/%u, gain pixels %u/%u",
          s.format->name, c[NR_C_PIXELS], e.counts[NR_C_PIXELS], c[NR_C_NONFINITE], e.counts[NR_C_NONFINITE],
          c[NR_C_NEGATIVE], e.counts[NR_C_NEGATIVE], c[NR_C_BLACK], e.counts[NR_C_BLACK], c[NR_C_GAIN_PIXELS],
          e.counts[NR_C_GAIN_PIXELS]);
    const uint32_t slack = 3;
    const bool nearCounts = Near(c[NR_C_BELOW], e.counts[NR_C_BELOW], slack) &&
                            Near(c[NR_C_ABOVE], e.counts[NR_C_ABOVE], slack) &&
                            Near(c[NR_C_SHOULDER], e.counts[NR_C_SHOULDER], slack) &&
                            Near(c[NR_C_HEAVY], e.counts[NR_C_HEAVY], slack) &&
                            Near(c[NR_C_DARK], e.counts[NR_C_DARK], slack) &&
                            Near(c[NR_C_GAIN_LOW], e.counts[NR_C_GAIN_LOW], slack) &&
                            Near(c[NR_C_GAIN_HIGH], e.counts[NR_C_GAIN_HIGH], slack) &&
                            Near(c[NR_C_COLOUR], e.counts[NR_C_COLOUR], slack);
    Check(nearCounts,
          "statistics, %s: below %u/%u, above %u/%u, shoulder %u/%u, heavy %u/%u, dark %u/%u, gain low %u/%u, high "
          "%u/%u, colour %u/%u",
          s.format->name, c[NR_C_BELOW], e.counts[NR_C_BELOW], c[NR_C_ABOVE], e.counts[NR_C_ABOVE], c[NR_C_SHOULDER],
          e.counts[NR_C_SHOULDER], c[NR_C_HEAVY], e.counts[NR_C_HEAVY], c[NR_C_DARK], e.counts[NR_C_DARK],
          c[NR_C_GAIN_LOW], e.counts[NR_C_GAIN_LOW], c[NR_C_GAIN_HIGH], e.counts[NR_C_GAIN_HIGH], c[NR_C_COLOUR],
          e.counts[NR_C_COLOUR]);
    Check(SameHistogram(w.data() + NR_S_MAX_HIST, e.maxHist, NR_HIST_BINS, slack) &&
              SameHistogram(w.data() + NR_S_LUM_HIST, e.lumHist, NR_HIST_BINS, slack) &&
              SameHistogram(w.data() + NR_S_GAIN_HIST, e.gainHist, NR_GAIN_BINS, slack),
          "statistics, %s: the three histograms", s.format->name);
    if (u.outputMode != OutputMode::PurePlus)
    {
        // The frame-wide sums: within a rounding per group (1/64 each) and the GPU's float sums.
        bool globalRight = true;
        double worst = 0.0;
        for (unsigned i = 0; i < NR_GLOBALS; ++i)
        {
            const double got = double(int32_t(w[NR_S_GLOBAL + i])) / StatsScale(s, u);
            const double error = std::fabs(got - e.global[i]);
            worst = std::max(worst, error);
            globalRight = globalRight && error <= 0.5 + 1.0e-4 * std::fabs(e.global[i]);
        }
        Check(globalRight && e.global[NR_G_WEIGHT] > 1.0,
              "statistics, %s: the frame-wide sums (weight %.2f, gain %.3f, greyness %.2f, tint R %.3f B %.3f), worst "
              "%.3f off",
              s.format->name, e.global[NR_G_WEIGHT], e.global[NR_G_GAIN], e.global[NR_G_GREY], e.global[NR_G_TINT_R],
              e.global[NR_G_TINT_B], worst);
    }
    Check(Bits(c[NR_C_WHITE]) == WhiteOf(u) && Bits(c[NR_C_EXPOSURE]) == (u.useExposure ? u.exposure : 0.0f) &&
              Bits(c[NR_C_MAX_BITS]) == e.largest,
          "statistics, %s: white point %g (want %g), exposure %g, largest value %g (want %g)", s.format->name,
          double(Bits(c[NR_C_WHITE])), double(WhiteOf(u)), double(Bits(c[NR_C_EXPOSURE])),
          double(Bits(c[NR_C_MAX_BITS])), double(e.largest));
}

// The colour light a composite adds to a pixel is at most Strength x Colour x its gain x 2^HighlightColour x the white
// point x its colour change: the light of the display's top at most (nr.hlsl's Shown), never the frame's own. So a red
// light 64 times as bright as the white point gets no more colour from the model than one at the display's top (added
// at the frame's light, it came back 64 times as strong: Forza Horizon 6's purple tail lights).
void CheckColourLight(const Scene& s, const Setup& u, const std::vector<Pixel>& proxy, const std::vector<Pixel>& model,
                      const std::vector<uint8_t>& output, const char* what)
{
    const float white = WhiteOf(u);
    size_t bright = 0, over = 0;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const size_t k = size_t(y) * s.width + x;
            const Pixel& frame = s.Frame(x, y);
            const Pixel& pe = proxy[k];
            const Pixel& me = model[k];
            if (!Finite(frame) || (me.r == pe.r && me.g == pe.g && me.b == pe.b))
                continue;
            const ref::F3 p = ref::ProxyLinear(Rgb(pe));
            const ref::F3 o = ref::ModelLinear(Rgb(me), Rgb(pe));
            const ref::F3 chroma = ref::ModelChroma(p, o);
            const float change = ref::ModelGain(p, o);
            const float scale = std::exp2(std::clamp(change * u.knobs.detail, -u.knobs.maxGain, u.knobs.maxGain));
            const float limit = u.knobs.detail * u.knobs.colour * scale * u.knobs.peak * white * 1.01f;
            const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
            const Pixel out = Decode(*s.format, output.data() + i * s.format->bytes);
            const float got[3] = { out.r, out.g, out.b };
            const float scaled[3] = { frame.r * scale, frame.g * scale, frame.b * scale };
            const float d[3] = { chroma.r, chroma.g, chroma.b };
            bright += ref::Max3(Rgb(frame)) > 8.0f * white;
            // Within the format's steps of the nearest value the bound allows.
            for (int c = 0; c < 3; ++c)
            {
                const float band = limit * std::fabs(d[c]);
                over += !Close(*s.format, c, got[c], std::clamp(got[c], scaled[c] - band, scaled[c] + band));
            }
        }
    }
    Check(bright > 100 && over == 0,
          "composite, %s, %s: the colour light added within Strength x Colour x gain x 2^HighlightColour x the white "
          "point x the colour change, %zu pixels above 8 times the white point among them (%zu channels over)",
          s.format->name, what, bright, over);
}

// ---------------------------------------------------------------------------------------------------------------
// GlobalColour (nr.hlsl's TakeCastOff): the cast pass sums the model's white balance on the greyish pixels, as the
// statistics' frame-wide sums, and the composite of the same frame divides it out of each pixel's colour.

void CheckCast(Scene& s, const Setup& base)
{
    Setup u = base;
    u.castColour = 1.0f; // GlobalColour 0
    // A model that white-balances the whole frame warmer (a gain per channel) and brightens it a little, and brightens
    // every seventh pixel more: a cast and a local change.
    const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    const std::vector<Pixel> model = MakeModel(proxy, [](ref::F3 p, size_t i) {
        const float local = i % 7 == 0 ? 1.3f : 1.0f;
        return ref::F3 { p.r * 1.08f, p.g * 1.02f, p.b * 0.88f } * local;
    });
    const std::vector<uint8_t> modelBytes = Encode(model);

    // The composite after the cast pass (NR_STATS_CAST), or, on a frame with statistics, after the gain pass, whose
    // buffer it reads instead: the same white balance sums, so the same picture.
    const UINT64 bytes = NR_S_WORDS * 4;
    auto composite = [&](unsigned firstPass, std::vector<uint32_t>* words) {
        ID3D12Resource* sums = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(sums, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                     { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT }, ExposureView(s, u), OutputView(s), sums,
                                     bytes);
        Dispatch(g.stats, table, Constants(s, u, NR_STATS_CLEAR), 1, 1);
        UavBarrier(sums);
        Dispatch(g.stats, table, Constants(s, u, firstPass), Groups(s.width, 32), Groups(s.height, 32));
        UavBarrier(sums);
        Dispatch(g.stats, table, Constants(s, u, NR_STATS_SPREAD), Groups(s.width, 32), Groups(s.height, 32));
        UavBarrier(sums);
        Dispatch(g.nr, table, Constants(s, u, NR_MODE_COMPOSITE), Groups(s.width, 8), Groups(s.height, 8));
        Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        std::vector<uint8_t> output = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        *words = ReadBuffer(sums, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        sums->Release();
        return output;
    };
    std::vector<uint32_t> w, statsWords;
    const std::vector<uint8_t> output = composite(NR_STATS_CAST, &w);
    const std::vector<uint8_t> statsOutput = composite(NR_STATS_GAIN, &statsWords);

    // The pass's sums are the statistics' (checked against the CPU there), with no histogram or count beside them, and
    // the white balance they give is the model's.
    const CpuStats e = ExpectedStats(s, u, proxy, model);
    int32_t sum[NR_GLOBALS];
    bool sumsRight = true;
    bool sameAsStats = output == statsOutput;
    for (unsigned i = 0; i < NR_GLOBALS; ++i)
    {
        sum[i] = int32_t(w[NR_S_GLOBAL + i]);
        // The cast pass sums only what the white balance takes; the rest of its words stay 0.
        const bool wanted = i == NR_G_GREY || i == NR_G_TINT_R || i == NR_G_TINT_B || i == NR_G_CHROMA_R ||
                            i == NR_G_CHROMA_B || i >= NR_G_RR;
        const double want = wanted ? e.global[i] : 0.0;
        sumsRight = sumsRight && std::fabs(double(sum[i]) / StatsScale(s, u) - want) <= 0.5 + 1.0e-4 * std::fabs(want);
        sameAsStats = sameAsStats && (!wanted || w[NR_S_GLOBAL + i] == statsWords[NR_S_GLOBAL + i]);
    }
    bool nothingElse = true;
    for (unsigned i = NR_S_TAG_FIRST + 1; i < NR_S_GLOBAL; ++i)
        nothingElse = nothingElse && w[i] == 0;
    const double tintR = double(sum[NR_G_TINT_R]) / double(sum[NR_G_GREY]);
    const double tintB = double(sum[NR_G_TINT_B]) / double(sum[NR_G_GREY]);
    // How much of it TakeCastOff divides out: the fit's intercept (the model's tint is the same on every greyish pixel,
    // so it is the mean), times the grey found against the grey taken for granted as untinted.
    const double prior = NR_GREY_PRIOR * StatsScale(s, u) * double(ModelW(s, u)) * double(ModelH(s, u));
    const double found = double(sum[NR_G_GREY]) / (double(sum[NR_G_GREY]) + prior);
    double sums[NR_GLOBALS];
    for (unsigned i = 0; i < NR_GLOBALS; ++i)
        sums[i] = double(sum[i]);
    double fitR = 0.0, fitB = 0.0;
    const double groups = double(Groups(s.width, 32)) * double(Groups(s.height, 32));
    ref::CastTint(sums, prior, 0.5 * groups / sums[NR_G_GREY], &fitR, &fitB);
    Check(sumsRight && nothingElse && std::fabs(tintR - std::log2(1.08 / 1.02)) < 0.003 &&
              std::fabs(tintB - std::log2(0.88 / 1.02)) < 0.003,
          "cast, %s: the cast pass's sums as the CPU's, and nothing else written; the model's white balance R/G x%.4f "
          "B/G x%.4f (made x%.4f, x%.4f)",
          s.format->name, std::exp2(tintR), std::exp2(tintB), 1.08 / 1.02, 0.88 / 1.02);
    Check(sameAsStats, "cast, %s: a frame with statistics, its composite reading the gain pass's sums, has the same "
          "white balance words and the same picture", s.format->name);

    // Each changed pixel: that much of the white balance divided out of its colour, then the composite as ever.
    const float white = WhiteOf(u);
    // A changed pixel's brightness change in EV and colour change, as the composite takes them; false if unchanged.
    auto changeOf = [&](size_t k, const Pixel& frame, float* change, ref::F3* chroma) {
        const Pixel& pe = proxy[k];
        const Pixel& me = model[k];
        if (!Finite(frame) || (me.r == pe.r && me.g == pe.g && me.b == pe.b))
            return false;
        const ref::F3 p = ref::ProxyLinear(Rgb(pe));
        const ref::F3 o = ref::ModelLinear(Rgb(me), Rgb(pe));
        *change = ref::ModelGain(p, o);
        *chroma = ref::TakeTintOff(ref::ModelChroma(p, o), p, u.castColour * float(fitR), u.castColour * float(fitB),
                                   u.knobs.shoulder);
        return true;
    };
    CheckOutput(
        s, output,
        [&](UINT tx, UINT ty, bool* exact) {
            const size_t i = size_t(ty) * s.textureWidth + tx;
            *exact = true;
            if (tx < s.baseX || tx >= s.baseX + s.width || ty < s.baseY || ty >= s.baseY + s.height)
                return s.texture[i];
            const Pixel& frame = s.texture[i];
            float change;
            ref::F3 chroma;
            if (!changeOf(size_t(ty - s.baseY) * s.width + (tx - s.baseX), frame, &change, &chroma))
                return frame;
            const ref::F3 out = ref::ApplyChange(Rgb(frame), change, chroma, white, u.linear, u.knobs);
            *exact = false;
            return Quantise(*s.format, Pixel { out.r, out.g, out.b, frame.a });
        },
        "GlobalColour 0: the model's white balance divided out of each pixel's colour");

    // The model's change was a white balance and a brightness alone, so every pixel below the shoulder, where the
    // model had room for it, keeps its own colour, greys and saturated ones alike, but for the share of the white
    // balance the prior leaves on: only its brightness changes.
    size_t counted = 0, off = 0;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const Pixel& frame = s.Frame(x, y);
            float change;
            ref::F3 chroma;
            // A channel below zero (the frame's own) goes by the composite's clamps instead.
            if (!changeOf(size_t(y) * s.width + x, frame, &change, &chroma) || ref::Dot(Rgb(frame), ref::kLuma) <= 0.0f ||
                std::min({ frame.r, frame.g, frame.b }) < 0.0f ||
                !(ref::Max3(ref::ProxyLinear(Rgb(proxy[size_t(y) * s.width + x]))) < u.knobs.shoulder))
                continue;
            const float scale = std::exp2(std::clamp(change * u.knobs.detail, -u.knobs.maxGain, u.knobs.maxGain));
            const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
            const Pixel out = Decode(*s.format, output.data() + i * s.format->bytes);
            const float got[3] = { out.r, out.g, out.b };
            const float left[3] = { std::exp2(float((1.0 - found) * tintR)), 1.0f, std::exp2(float((1.0 - found) * tintB)) };
            const ref::F3 tinted = { frame.r * scale * left[0], frame.g * scale, frame.b * scale * left[2] };
            const float keep = ref::Dot(ref::F3 { frame.r, frame.g, frame.b }, ref::kLuma) * scale /
                               ref::Dot(tinted, ref::kLuma);
            const float scaled[3] = { tinted.r * keep, tinted.g * keep, tinted.b * keep };
            ++counted;
            // Within the format's steps of that colour, give or take 0.5% for the white balance's estimate.
            for (int c = 0; c < 3; ++c)
            {
                const float band = 0.005f * std::max({ std::fabs(scaled[0]), std::fabs(scaled[1]), std::fabs(scaled[2]) });
                off += !Close(*s.format, c, got[c], std::clamp(got[c], scaled[c] - band, scaled[c] + band));
            }
        }
    }
    Check(counted > 1000 && off == 0,
          "cast, %s: the white balance divided out of every pixel's colour below the shoulder, saturated ones too: %zu "
          "pixels keep their own colour (%zu channels off)",
          s.format->name, counted, off);
}

// The prior (nr.hlsl's TakeCastOff): a white balance measured on little grey is mostly left alone, one measured on
// plenty taken off whole, share / (share + NR_GREY_PRIOR) of it. The cast pass's sums are written by hand, as it
// leaves them for a picture with that share of grey and a white balance halving B/G, and a model that only brightens
// shows on the greys how much of it the composite took off.
void CheckGreyPrior(Scene& s, const Setup& base)
{
    Setup u = base;
    u.castColour = 1.0f; // GlobalColour 0
    const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    const std::vector<uint8_t> modelBytes = Encode(MakeModel(proxy, [](ref::F3 p, size_t) { return p * 1.1f; }));
    const UINT64 bytes = NR_S_WORDS * 4;
    const double pixels = double(s.width) * double(s.height);
    for (const double share : { 0.001, 0.2 })
    {
        std::vector<uint32_t> words(NR_S_WORDS, 0u);
        const double grey = share * pixels * StatsScale(s, u);
        words[NR_S_GLOBAL + NR_G_GREY] = uint32_t(int32_t(std::lround(grey)));
        words[NR_S_GLOBAL + NR_G_TINT_B] = uint32_t(int32_t(std::lround(-grey))); // -1 EV: B/G halved
        ID3D12Resource* cast = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        UploadBuffer(cast, words, D3D12_RESOURCE_STATE_COMMON);
        Barrier(cast, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                     { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT }, ExposureView(s, u), OutputView(s),
                                     cast, bytes);
        Dispatch(g.nr, table, Constants(s, u, NR_MODE_COMPOSITE), Groups(s.width, 8), Groups(s.height, 8));
        Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const std::vector<uint8_t> output = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cast->Release();

        // On the greys below the shoulder (where nothing of it fades): their B/G over the frame's is 2^(share taken).
        double sum = 0.0;
        size_t counted = 0;
        for (UINT y = 0; y < s.height; ++y)
        {
            for (UINT x = 0; x < s.width; ++x)
            {
                const Pixel& f = s.Frame(x, y);
                const ref::F3 p = ref::ProxyLinear(Rgb(proxy[size_t(y) * s.width + x]));
                if (!Finite(f) || !(f.g > 0.0f) || std::fabs(f.r - f.g) > 0.05f * f.g ||
                    std::fabs(f.b - f.g) > 0.05f * f.g || !(ref::Max3(p) < u.knobs.shoulder) ||
                    ref::Dot(p, ref::kLuma) < 0.01f)
                    continue;
                const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
                const Pixel o = Decode(*s.format, output.data() + i * s.format->bytes);
                if (!(o.g > 0.0f) || !(o.b > 0.0f) || !(f.b > 0.0f))
                    continue;
                sum += std::log2((double(o.b) / double(o.g)) / (double(f.b) / double(f.g)));
                ++counted;
            }
        }
        const double taken = counted != 0 ? sum / double(counted) : 0.0;
        const double want = share / (share + NR_GREY_PRIOR);
        Check(counted > 100 && std::fabs(taken - want) < 0.02,
              "grey prior, %s: a white balance measured on %.1f%% of the picture in greys, %.1f%% of it taken off "
              "(want %.1f%%) over %zu grey pixels",
              s.format->name, 100.0 * share, 100.0 * taken, 100.0 * want, counted);
    }
}

// GlobalColour through the real reduction: the cast pass, the spread pass after it (NR_STATS_SPREAD), then the
// composite, on pictures made for it, 128x64 so that every wave of 32 threads covers 32x4 whole pixels. The model
// brightens by a tenth and tints each pixel by a white balance plus a share (A) of the pixel's own chroma, which is how
// it changes saturation; what the composite took off a pixel is the model's tint there less the tint left in the
// Output. Three pictures:
//   - one saturated colour everywhere, linear (0.05, 0.5, 0.09), greyness 1%: every wave sums the same and rounds the
//     same, so fixed-point errors add up rather than average out. Its mean tint, shrunk, must come off: v0.3.1, whose
//     cast pass summed chroma uncentered, took (-2.9, +15.4) EV off a model's (+0.1, -0.2).
//   - one near-grey colour, desaturated: its mean tint, shrunk, as before the fit.
//   - greys among warm and cool near-greys the model desaturates: off the greys, the white balance (the CPU's fit of the
//     CPU's sums, near the model's own), not the near-greys' mean tint.
//   - the first colour, a redder and a bluer one, all far from grey, the tint changing with chroma among them: nothing
//     grey to find, so near their mean tint. The fit alone would take its slope a long way to grey (about 1 EV here);
//     NR_GREY_REACH lets it count only so far.
void CheckCastScenes(const Format& f)
{
    Setup u;
    u.linear = f.linear;
    if (!f.linear)
        u.whiteScale = 1.0f;
    u.castColour = 1.0f; // GlobalColour 0
    const float white = WhiteOf(u);
    struct Light
    {
        float r, g, b;
    };
    const Light saturated = { 0.05f, 0.5f, 0.09f }, grey = { 0.3f, 0.3f, 0.3f }, warm = { 0.37f, 0.3f, 0.198f },
                cool = { 0.227f, 0.3f, 0.37f }, redder = { 0.06f, 0.5f, 0.09f }, bluer = { 0.05f, 0.5f, 0.11f };
    enum Want
    {
        kMean,   // every pixel: the mean tint, shrunk
        kFitted, // the greys: the white balance the model made, not the mean tint
        kNear,   // every pixel: near the mean tint, where the fit alone would reach far from it
    };
    struct Picture
    {
        const char* name;
        std::vector<Light> stripes; // 16 pixels wide each, in turn
        double balance[2], slope;  // the model's tint: balance + slope x the pixel's own chroma
        Want want;
    };
    // The third kind's tint is (+0.1, -0.2) EV on the first colour and rises by half of any difference in chroma.
    const double c0[2] = { std::log2(0.05 / 0.5), std::log2(0.09 / 0.5) };
    const Picture pictures[] = {
        { "one saturated colour", { saturated }, { 0.1, -0.2 }, 0.0, kMean },
        { "one near-grey colour", { warm }, { 0.05, -0.5 }, -0.3, kMean },
        { "greys, warm and cool near-greys", { grey, warm, warm, warm, cool }, { 0.05, -0.5 }, -0.3, kFitted },
        { "three saturated colours", { saturated, redder, bluer }, { 0.1 - 0.5 * c0[0], -0.2 - 0.5 * c0[1] }, 0.5, kNear },
    };
    // What the Output's own steps allow in a tint measured on it: half-float; R11G11B10's 6- and 5-bit mantissas, half
    // a step of blue and of green 0.023 and 0.011 EV (every pixel of a picture of one colour rounds the same way, so
    // nothing averages out); 8-bit sRGB, half a step of a channel at 0.05 is 0.027 EV.
    const double tolerance = !f.linear ? 0.035 : f.bytes == 4 ? 0.035 : 0.01;
    for (const Picture& pic : pictures)
    {
        auto lightAt = [&](UINT x) { return pic.stripes[(x / 16) % pic.stripes.size()]; };
        Scene s = MakeSceneOf(f, 128, 64, 0, [&](UINT x, UINT) {
            const Light l = lightAt(x);
            if (f.linear)
                return Pixel { l.r * white, l.g * white, l.b * white, 1.0f };
            const ref::F3 e = ref::SrgbEncode(ref::F3 { l.r, l.g, l.b });
            return Pixel { e.r, e.g, e.b, 1.0f };
        });
        const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
        auto chromaOf = [](ref::F3 p) { return std::array<double, 2> { std::log2(double(p.r) / p.g), std::log2(double(p.b) / p.g) }; };
        const std::vector<Pixel> model = MakeModel(proxy, [&](ref::F3 p, size_t) {
            const auto c = chromaOf(p);
            const float tr = float(pic.balance[0] + pic.slope * c[0]), tb = float(pic.balance[1] + pic.slope * c[1]);
            return ref::F3 { p.r * std::exp2(tr), p.g, p.b * std::exp2(tb) } * 1.1f;
        });

        // The cast and spread passes, then the composite.
        const UINT64 bytes = NR_S_WORDS * 4;
        ID3D12Resource* cast = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, Encode(model), 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(cast, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT }, { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                     ExposureView(s, u), OutputView(s), cast, bytes);
        Dispatch(g.stats, table, Constants(s, u, NR_STATS_CLEAR), 1, 1);
        UavBarrier(cast);
        Dispatch(g.stats, table, Constants(s, u, NR_STATS_CAST), Groups(s.width, 32), Groups(s.height, 32));
        UavBarrier(cast);
        Dispatch(g.stats, table, Constants(s, u, NR_STATS_SPREAD), Groups(s.width, 32), Groups(s.height, 32));
        UavBarrier(cast);
        Dispatch(g.nr, table, Constants(s, u, NR_MODE_COMPOSITE), Groups(s.width, 8), Groups(s.height, 8));
        Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const std::vector<uint8_t> output = Read(s.output, f.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cast->Release();

        // What should come off: the CPU's fit of the CPU's sums of the same pictures.
        const CpuStats e = ExpectedStats(s, u, proxy, model);
        double want[2];
        const double rounding = 0.5 * double(Groups(s.width, 32)) * double(Groups(s.height, 32)) /
                                (e.global[NR_G_GREY] * StatsScale(s, u));
        ref::CastTint(e.global, NR_GREY_PRIOR * double(s.width) * double(s.height), rounding, &want[0], &want[1]);
        const double share = e.global[NR_G_GREY] / (double(s.width) * double(s.height));
        const double shrink = share / (share + NR_GREY_PRIOR);
        const double mean[2] = { e.global[NR_G_TINT_R] / e.global[NR_G_GREY] * shrink,
                                 e.global[NR_G_TINT_B] / e.global[NR_G_GREY] * shrink };
        // What came off: on the greys (the third picture) or every pixel, the model's tint less what is left.
        double taken[2] = {};
        size_t counted = 0;
        for (UINT y = 0; y < s.height; ++y)
        {
            for (UINT x = 0; x < s.width; ++x)
            {
                const Light l = lightAt(x);
                if (pic.want == kFitted && !(l.r == grey.r && l.b == grey.b))
                    continue;
                const size_t k = size_t(y) * s.width + x;
                const ref::F3 p = ref::ProxyLinear(Rgb(proxy[k]));
                const ref::F3 o = ref::ModelLinear(Rgb(model[k]), Rgb(proxy[k]));
                auto lin = [&](const Pixel& v) { return f.linear ? Rgb(v) : ref::SrgbDecode(ref::Saturate(Rgb(v))); };
                const ref::F3 fr = lin(s.Frame(x, y));
                const ref::F3 out = lin(Decode(f, output.data() + (size_t(y + s.baseY) * s.textureWidth + x + s.baseX) * f.bytes));
                taken[0] += ref::TintOf(o.r, p.r, p, o) - std::log2((double(out.r) / out.g) / (double(fr.r) / fr.g));
                taken[1] += ref::TintOf(o.b, p.b, p, o) - std::log2((double(out.b) / out.g) / (double(fr.b) / fr.g));
                ++counted;
            }
        }
        taken[0] /= double(std::max<size_t>(counted, 1));
        taken[1] /= double(std::max<size_t>(counted, 1));
        // The want itself: the mean for one colour; for the third picture near the model's white balance, where the mean
        // is not; for the fourth near the mean, where the fit without NR_GREY_REACH is not.
        const double made[2] = { pic.balance[0] * shrink, pic.balance[1] * shrink };
        double alone[2];
        ref::CastTint(e.global, NR_GREY_PRIOR * double(s.width) * double(s.height), rounding, &alone[0], &alone[1], false);
        const double fromMean = std::max(std::fabs(want[0] - mean[0]), std::fabs(want[1] - mean[1]));
        const bool wantRight =
            pic.want == kFitted ? std::fabs(want[0] - made[0]) < 0.03 && std::fabs(want[1] - made[1]) < 0.03 &&
                                      std::fabs(mean[1] - made[1]) > 0.05
            : pic.want == kNear ? fromMean < 0.25 && std::max(std::fabs(alone[0] - mean[0]), std::fabs(alone[1] - mean[1])) > 0.5
                                : fromMean < 0.002;
        Check(counted > 100 && wantRight && std::fabs(taken[0] - want[0]) < tolerance &&
                  std::fabs(taken[1] - want[1]) < tolerance,
              "cast through the passes, %s, %s: R/G %+.4f B/G %+.4f EV taken off %s (want %+.4f %+.4f; the model's white "
              "balance, or for colours far from grey the fit alone, %+.4f %+.4f; the mean tint %+.4f %+.4f; all shrunk) "
              "over %zu pixels",
              f.name, pic.name, taken[0], taken[1], pic.want == kFitted ? "the greys" : "every pixel", want[0], want[1],
              pic.want == kNear ? alone[0] : made[0], pic.want == kNear ? alone[1] : made[1], mean[0], mean[1], counted);
        Drop(s);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// At 8K, a grey picture with +2 EV of model tint overflowed the int32 sum at scale 64. The statistics shader does
// not use DispatchThreadID.z: repeat a 32x32 tile along z to run the actual 8K number of pixels through its wave
// reduction, group rounding and global atomics, with only small textures. Composite one tile using those full-frame
// sums and dimensions. The varied tile is near the maximum of w*chroma^2, with opposite, clipped tints.
void TestLargeCast()
{
    Check(NrStatsScale(3840, 2160) == 64.0f && NrStatsScale(7680, 4320) == 16.0f &&
              NrStatsScale(16384, 16384) == 1.0f,
          "cast range: scale 64 at 4K, 16 at 8K, 1 at Direct3D's largest texture");
    struct Case
    {
        const char* name;
        UINT width, height, repeats;
        bool varied;
    };
    const Case cases[] = { { "8K, +2 EV tint", 7680, 4320, 32400, false },
                           { "8K output, 50% model", 3840, 2160, 8100, false },
                           { "8K, large chroma and tint spread", 7680, 4320, 32400, true } };
    for (const Case& test : cases)
    {
        std::vector<Pixel> proxy(32 * 32), model(32 * 32);
        for (size_t i = 0; i < proxy.size(); ++i)
        {
            if (!test.varied)
            {
                proxy[i] = { 0.5f, 0.5f, 0.5f, 1.0f };
                model[i] = { 1.0f, 0.5f, 1.0f, 1.0f };
            }
            else
            {
                const bool high = (i % 32) >= 16;
                const ref::F3 light = high ? ref::F3 { 0.2f * std::exp(1.0f), 0.2f, 0.2f * std::exp(1.0f) }
                                          : ref::F3 { 0.2f, 0.2f * std::exp(1.0f), 0.2f };
                proxy[i] = Quantise(kHalf, WithAlpha(ref::SrgbEncode(light), 1.0f));
                const ref::F3 p = ref::ProxyLinear(Rgb(proxy[i]));
                const float gain = high ? 4.1f : 1.0f / 4.1f; // past +/-2, so Tint clamps exactly
                model[i] = Quantise(kHalf, WithAlpha(ref::SrgbEncode({ p.r * gain, p.g, p.b * gain }), 1.0f));
            }
        }
        Scene s = MakeSceneOf(kHalf, 32, 32, 0, [&](UINT x, UINT y) {
            return WithAlpha(ref::ProxyLinear(Rgb(proxy[y * 32 + x])), 1.0f);
        });
        Setup u;
        u.whiteScale = 1.0f;
        u.castColour = 1.0f;
        u.modelWidth = test.width;
        u.modelHeight = test.height;
        Reset(s, u);
        Upload(s.proxy, Encode(proxy), 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Upload(s.model, Encode(model), 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const UINT64 bytes = NR_S_WORDS * 4;
        ID3D12Resource* sums = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
        Barrier(sums, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table({}, { s.model, kHalf.dxgi }, { s.proxy, kHalf.dxgi }, {}, OutputView(s), sums, bytes);
        NrConstants c = Constants(s, u, NR_STATS_CLEAR);
        c.flags &= ~NR_FLAG_SCALED; // one representative tile, already at the model's scale
        Dispatch(g.stats, table, c, 1, 1);
        UavBarrier(sums);
        c.mode = NR_STATS_CAST;
        Dispatch(g.stats, table, c, 1, 1, test.repeats);
        UavBarrier(sums);
        c.mode = NR_STATS_SPREAD;
        Dispatch(g.stats, table, c, 1, 1, test.repeats);
        UavBarrier(sums);
        c.mode = NR_MODE_COMPOSITE;
        Dispatch(g.nr, table, c, 4, 4);
        const std::vector<uint8_t> output = Read(s.output, kHalf.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const std::vector<uint32_t> words = ReadBuffer(sums, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        Setup tile = u;
        tile.modelWidth = tile.modelHeight = 0;
        CpuStats expected = ExpectedStats(s, tile, proxy, model);
        for (double& value : expected.global)
            value *= test.repeats;
        bool right = true;
        for (unsigned i = NR_G_GREY; i < NR_GLOBALS; ++i)
        {
            if (i >= NR_G_IN_R && i <= NR_G_IN_B)
                continue;
            const double want = expected.global[i] * c.statsScale;
            const double got = double(int32_t(words[NR_S_GLOBAL + i]));
            right &= std::fabs(got - want) <= 0.6 * test.repeats + 1.0e-4 * std::fabs(want);
        }
        const double grey = expected.global[NR_G_GREY];
        const double prior = NR_GREY_PRIOR * double(test.width) * test.height;
        const double rounding = 0.5 * Groups(test.width, 32) * Groups(test.height, 32) / (grey * c.statsScale);
        double tintR = 0.0, tintB = 0.0;
        ref::CastTint(expected.global, prior, rounding, &tintR, &tintB);
        bool picture = true;
        for (size_t i = 0; i < proxy.size(); ++i)
        {
            const ref::F3 p = ref::ProxyLinear(Rgb(proxy[i])), o = ref::ModelLinear(Rgb(model[i]), Rgb(proxy[i]));
            const ref::F3 chroma = ref::TakeTintOff(ref::ModelChroma(p, o), p, float(tintR), float(tintB), u.knobs.shoulder);
            const ref::F3 want = ref::ApplyChange(Rgb(s.texture[i]), ref::ModelGain(p, o), chroma, 1.0f, true, u.knobs);
            const Pixel got = Decode(kHalf, output.data() + i * kHalf.bytes);
            const float band = 0.003f * std::max({ 0.01f, std::fabs(want.r), std::fabs(want.g), std::fabs(want.b) });
            picture &= Finite(got) && std::fabs(got.r - want.r) < band && std::fabs(got.g - want.g) < band &&
                       std::fabs(got.b - want.b) < band;
        }
        Check(right && picture, "cast range, %s: real reduction sums stay signed, composite agrees with CPU (scale %.0f)",
              test.name, double(c.statsScale));
        sums->Release();
        Drop(s);
    }
}

// First sums whose weight is below their group-rounding error cannot locate a center. Most groups here round their
// weight to zero but their chroma to -2; one less-saturated pixel makes the weight positive. The old spread used that
// displaced center and could overflow on a whole frame of this kind. The guarded pass must leave all seven moments 0.
void TestUnresolvedGrey()
{
    std::vector<Pixel> proxy(128 * 64, Pixel { 0.014f, 0.8f, 0.014f, 1.0f });
    proxy[0] = { 0.2f, 0.5f, 0.2f, 1.0f };
    std::vector<Pixel> model = proxy;
    for (Pixel& p : model)
        p.r = p.b = 2.0f * p.r;
    Scene s = MakeSceneOf(kHalf, 128, 64, 0, [&](UINT x, UINT y) {
        return WithAlpha(ref::ProxyLinear(Rgb(proxy[y * 128 + x])), 1.0f);
    });
    Setup u;
    u.whiteScale = 1.0f;
    u.castColour = 1.0f;
    Reset(s, u);
    Upload(s.proxy, Encode(proxy), 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Upload(s.model, Encode(model), 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const UINT64 bytes = NR_S_WORDS * 4;
    ID3D12Resource* sums = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(sums, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const unsigned table = Table({}, { s.model, kHalf.dxgi }, { s.proxy, kHalf.dxgi }, {}, OutputView(s), sums, bytes);
    Dispatch(g.stats, table, Constants(s, u, NR_STATS_CLEAR), 1, 1);
    UavBarrier(sums);
    Dispatch(g.stats, table, Constants(s, u, NR_STATS_CAST), 4, 2);
    UavBarrier(sums);
    Dispatch(g.stats, table, Constants(s, u, NR_STATS_SPREAD), 4, 2);
    UavBarrier(sums);
    Dispatch(g.nr, table, Constants(s, u, NR_MODE_COMPOSITE), 16, 8);
    const std::vector<uint8_t> output = Read(s.output, kHalf.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<uint32_t> words = ReadBuffer(sums, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const int32_t grey = int32_t(words[NR_S_GLOBAL + NR_G_GREY]);
    bool zero = grey > 0 && grey <= 4;
    for (unsigned i = NR_G_RR; i < NR_GLOBALS; ++i)
        zero &= words[NR_S_GLOBAL + i] == 0;
    bool finite = true;
    for (const Pixel& p : DecodeAll(kHalf, output))
        finite &= Finite(p);
    Check(zero && finite, "cast range: greyness below the rounding error keeps the mean, no spread (raw grey %d)", grey);
    sums->Release();
    Drop(s);
}

// ---------------------------------------------------------------------------------------------------------------
// The scene meter (nr_stats.hlsl's METER and RESOLVE passes).

const float kSceneKey = 0.2f;
const float kSceneLow = 0.25f;
const float kSceneHigh = 0.75f;
const double kSceneBrighterSeconds = 1.0;
const double kSceneDarkerSeconds = 4.0;
const double kSceneSlackEv = 0.25;

// Whether the meter counts a pixel, and the log2 of its luminance if so.
bool Metered(const Pixel& p, float* ev)
{
    const float l = ref::Dot(ref::Clean(Rgb(p)), ref::kLuma);
    if (!Finite(p) || !(l > 0.0f))
        return false;
    *ev = std::log2(l);
    return true;
}

// The histogram the METER pass makes of the frame: of one pixel of every NR_METER_STEP square, the one nr_stats.hlsl's
// MeterPixel picks.
std::vector<uint32_t> MeterBins(const Scene& s)
{
    std::vector<uint32_t> bins(NR_METER_BINS);
    for (uint32_t cy = 0; cy * NR_METER_STEP < s.height; ++cy)
    {
        for (uint32_t cx = 0; cx * NR_METER_STEP < s.width; ++cx)
        {
            uint32_t h = cx * 0x9E3779B1u ^ cy * 0x85EBCA6Bu;
            h ^= h >> 16;
            h *= 0x7FEB352Du;
            h ^= h >> 15;
            const UINT x = cx * NR_METER_STEP + h % NR_METER_STEP;
            const UINT y = cy * NR_METER_STEP + (h >> 8) % NR_METER_STEP;
            float ev = 0.0f;
            if (x >= s.width || y >= s.height || !Metered(s.Frame(x, y), &ev))
                continue;
            const float at = std::floor((ev - float(NR_METER_EV_MIN)) * float(NR_METER_PER_EV));
            ++bins[size_t(std::clamp(at, 0.0f, float(NR_METER_BINS - 1)))];
        }
    }
    return bins;
}

// What the RESOLVE pass aims for, from that histogram: the log2 of the exposure that puts the mean log2 luminance of
// the middle half of the pixels at the key.
double MeterTarget(const std::vector<uint32_t>& bins)
{
    double total = 0.0;
    for (const uint32_t b : bins)
        total += b;
    const double low = double(kSceneLow) * total;
    const double high = double(kSceneHigh) * total;
    double below = 0.0;
    double sum = 0.0;
    for (size_t k = 0; k < bins.size(); ++k)
    {
        const double inside = std::min(below + bins[k], high) - std::max(below, low);
        if (inside > 0.0)
            sum += inside * (NR_METER_EV_MIN + (double(k) + 0.5) / NR_METER_PER_EV);
        below += bins[k];
    }
    return std::log2(double(kSceneKey)) - sum / (high - low);
}

// The same from the sorted pixels themselves, without bins: what the histogram stands for.
double MeterTargetExact(const Scene& s)
{
    std::vector<double> evs;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            float ev = 0.0f;
            if (Metered(s.Frame(x, y), &ev))
                evs.push_back(ev);
        }
    }
    std::sort(evs.begin(), evs.end());
    const size_t from = size_t(double(kSceneLow) * double(evs.size()));
    const size_t to = size_t(double(kSceneHigh) * double(evs.size()));
    double sum = 0.0;
    for (size_t i = from; i < to; ++i)
        sum += evs[i];
    return std::log2(double(kSceneKey)) - sum / double(to - from);
}

void CheckMeter(Scene& s)
{
    const Setup u; // for Reset alone: the meter works in the frame's own units, whatever the white point
    const UINT64 bytes = NR_METER_WORDS * 4;
    ID3D12Resource* meter = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    ID3D12Resource* scene = MakeTexture(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_STATES meterState = D3D12_RESOURCE_STATE_COMMON;
    std::vector<uint32_t> left; // the meter's buffer after the resolve
    // The scene texture holding `old`, the meter over the frame (unless `measure` is false), then the resolve; returns
    // what the resolve stored.
    auto run = [&](bool measure, float old, bool reset, float seconds) {
        Reset(s, u);
        std::vector<uint8_t> value(4);
        std::memcpy(value.data(), &old, 4);
        Upload(scene, value, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Barrier(meter, meterState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        meterState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(s.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const unsigned table = Table(OutputView(s), {}, {}, {}, { scene, DXGI_FORMAT_R32_FLOAT }, meter, bytes);
        if (measure)
            Dispatch(g.stats, table, Constants(s, u, NR_STATS_METER), Groups(s.width, 16 * NR_METER_STEP),
                     Groups(s.height, 16 * NR_METER_STEP));
        UavBarrier(meter);
        NrConstants c = Constants(s, u, NR_STATS_RESOLVE);
        c.seconds = seconds;
        if (reset)
            c.flags |= NR_FLAG_SCENE_RESET;
        Dispatch(g.stats, table, c, 1, 1);
        Barrier(s.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        left = ReadBuffer(meter, bytes, meterState);
        const std::vector<uint8_t> got = Read(scene, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        float stored = 0.0f;
        std::memcpy(&stored, got.data(), 4);
        return stored;
    };
    auto empty = [&] { return std::all_of(left.begin(), left.end(), [](uint32_t w) { return w == 0; }); };

    const double want = MeterTarget(MeterBins(s));
    const double exact = MeterTargetExact(s);
    const double fresh = std::log2(double(run(true, 123.0f, true, 0.0f)));
    Check(std::fabs(fresh - want) < 0.01 && std::fabs(fresh - exact) < 0.0625,
          "scene meter, %s: afresh, exposure 2^%+.3f (the CPU from the same bins 2^%+.3f, from the sorted pixels "
          "2^%+.3f)",
          s.format->name, fresh, want, exact);
    Check(empty(), "scene meter, %s: the histogram is empty again after the resolve", s.format->name);

    // Half a second after an exposure 3 EV higher, the scene having got brighter: the first 0.25 EV not followed, of
    // the rest 1 - e^-0.5 = 39%. After one 3 EV lower, the scene darker: 1 - e^-0.125 = 12% of it.
    const float old = float(std::exp2(want + 3.0));
    const double eased = std::log2(double(run(true, old, false, 0.5f)));
    const double wantEased = want + kSceneSlackEv + (3.0 - kSceneSlackEv) * std::exp(-0.5 / kSceneBrighterSeconds);
    Check(std::fabs(eased - wantEased) < 0.01,
          "scene meter, %s: a brighter scene followed for 0.5 s from 2^%+.3f: 2^%+.3f (want 2^%+.3f)", s.format->name,
          want + 3.0, eased, wantEased);
    const double darker = std::log2(double(run(true, float(std::exp2(want - 3.0)), false, 0.5f)));
    const double wantDarker = want - kSceneSlackEv - (3.0 - kSceneSlackEv) * std::exp(-0.5 / kSceneDarkerSeconds);
    Check(std::fabs(darker - wantDarker) < 0.01,
          "scene meter, %s: a darker scene followed for 0.5 s from 2^%+.3f: 2^%+.3f (want 2^%+.3f)", s.format->name,
          want - 3.0, darker, wantDarker);
    // Within the slack nothing moves, however long, either way; a reset still jumps to the scene.
    const float over = float(std::exp2(want + 0.2));
    const float under = float(std::exp2(want - 0.2));
    const float heldUp = run(true, over, false, 10.0f);
    const float heldDown = run(true, under, false, 10.0f);
    const double jumped = std::log2(double(run(true, over, true, 0.0f)));
    Check(heldUp == over && heldDown == under && std::fabs(jumped - want) < 0.01,
          "scene meter, %s: 0.2 EV either side of the scene's held for 10 s (%g, %g; want %g, %g), a reset jumps to "
          "2^%+.3f",
          s.format->name, double(heldUp), double(heldDown), double(over), double(under), jumped);

    // Nothing to measure (the meter did not run, so the histogram is empty): the last value stays, even on a reset.
    const float kept = run(false, old, true, 0.0f);
    Check(kept == old && empty(), "scene meter, %s: with nothing to measure the last value stays (%g, want %g)",
          s.format->name, double(kept), double(old));

    // A stored value that is not a number is replaced by this frame's, without a reset.
    const double replaced = std::log2(double(run(true, NAN, false, 0.25f)));
    Check(std::fabs(replaced - want) < 0.01, "scene meter, %s: a stored NaN gives way to 2^%+.3f (want 2^%+.3f)",
          s.format->name, replaced, want);
    meter->Release();
    scene->Release();
}

// ---------------------------------------------------------------------------------------------------------------
// The frame dump (nr.hlsl's DUMP modes) and the preview.

void CheckDump(Scene& s, const Setup& u, const std::vector<uint8_t>& modelBytes)
{
    const UINT rw = s.width / NR_DUMP_SCALE, rh = s.height / NR_DUMP_SCALE;
    const UINT cw = std::min<UINT>(NR_DUMP_CROP, s.width), ch = std::min<UINT>(NR_DUMP_CROP, s.height);
    const UINT cx = (s.width - cw) / 2, cy = (s.height - ch) / 2;
    const UINT64 end = NR_DUMP_HEADER_BYTES + UINT64(NR_DUMP_PICTURES) * (UINT64(rw) * rh + UINT64(cw) * ch) * 8;
    const UINT64 bytes = end + 8;
    ID3D12Resource* dump = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);

    Reset(s, u);
    RecordEncode(s, u);
    Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(dump, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const unsigned dumpTable = Table(OutputView(s), { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                     { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT }, ExposureView(s, u), {}, dump, bytes);
    const unsigned compositeTable = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                          { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT }, ExposureView(s, u), OutputView(s));
    auto dumpPasses = [&](uint32_t mode) {
        NrConstants c = Constants(s, u, mode);
        c.part = 0;
        c.outWidth = rw;
        c.outHeight = rh;
        Dispatch(g.nr, dumpTable, c, Groups(rw, 8), Groups(rh, 8));
        c.part = 1;
        c.outWidth = cw;
        c.outHeight = ch;
        Dispatch(g.nr, dumpTable, c, Groups(cw, 8), Groups(ch, 8));
    };
    dumpPasses(NR_MODE_DUMP_BEFORE);
    Barrier(s.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Dispatch(g.nr, compositeTable, Constants(s, u, NR_MODE_COMPOSITE), Groups(s.width, 8), Groups(s.height, 8));
    Barrier(s.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dumpPasses(NR_MODE_DUMP_AFTER);
    Barrier(s.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<uint32_t> w = ReadBuffer(dump, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dump->Release();
    const std::vector<uint8_t> outputBytes = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<Pixel> proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    const std::vector<Pixel> model = DecodeAll(kHalf, modelBytes);

    Check(w[NR_D_TAG] == u.frame && w[end / 4] == u.frame && Bits(w[NR_D_WHITE]) == WhiteOf(u) &&
              Bits(w[NR_D_EXPOSURE]) == (u.useExposure ? u.exposure : 0.0f),
          "dump, %s: frame %u at both ends (%u, %u), white point %g, exposure %g", s.format->name, u.frame, w[NR_D_TAG],
          w[end / 4], double(Bits(w[NR_D_WHITE])), double(Bits(w[NR_D_EXPOSURE])));

    auto stored = [&](UINT part, UINT picture, UINT x, UINT y) {
        const UINT64 pixel = part == 0 ? UINT64(picture) * rw * rh + UINT64(y) * rw + x
                                       : UINT64(NR_DUMP_PICTURES) * rw * rh + UINT64(picture) * cw * ch + UINT64(y) * cw + x;
        const uint32_t* p = w.data() + (NR_DUMP_HEADER_BYTES + pixel * 8) / 4;
        return Pixel { HalfToFloat(uint16_t(p[0])), HalfToFloat(uint16_t(p[0] >> 16)), HalfToFloat(uint16_t(p[1])),
                       HalfToFloat(uint16_t(p[1] >> 16)) };
    };
    auto outputAt = [&](UINT x, UINT y) {
        const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
        return Decode(*s.format, outputBytes.data() + i * s.format->bytes);
    };
    // The reduced pictures, everywhere; the crop, everywhere.
    size_t bad = 0;
    for (UINT y = 0; y < rh; ++y)
    {
        for (UINT x = 0; x < rw; ++x)
        {
            Pixel mean[4] = {};
            unsigned zebra = 0;
            for (UINT dy = 0; dy < NR_DUMP_SCALE; ++dy)
            {
                for (UINT dx = 0; dx < NR_DUMP_SCALE; ++dx)
                {
                    const UINT fx = x * NR_DUMP_SCALE + dx, fy = y * NR_DUMP_SCALE + dy;
                    const Pixel sources[4] = { s.Frame(fx, fy), proxy[size_t(fy) * s.width + fx],
                                               model[size_t(fy) * s.width + fx], outputAt(fx, fy) };
                    for (int k = 0; k < 4; ++k)
                    {
                        mean[k].r += sources[k].r;
                        mean[k].g += sources[k].g;
                        mean[k].b += sources[k].b;
                        mean[k].a += sources[k].a;
                    }
                    zebra = std::max(zebra, ref::ZebraClass(Rgb(sources[1]), u.linear, u.knobs.shoulder));
                }
            }
            for (int k = 0; k < 4; ++k)
            {
                const float n = float(NR_DUMP_SCALE * NR_DUMP_SCALE);
                Pixel want = { mean[k].r / n, mean[k].g / n, mean[k].b / n, mean[k].a / n };
                if (k == 1)
                    want.a = float(zebra);
                const Pixel got = stored(0, UINT(k), x, y);
                bad += !ClosePixel(kHalf, got, Quantise(kHalf, want)) || (k == 1 && got.a != want.a);
            }
        }
    }
    for (UINT y = 0; y < ch; ++y)
    {
        for (UINT x = 0; x < cw; ++x)
        {
            const UINT fx = cx + x, fy = cy + y;
            const Pixel p = proxy[size_t(fy) * s.width + fx];
            const Pixel wants[4] = { s.Frame(fx, fy),
                                     { p.r, p.g, p.b, float(ref::ZebraClass(Rgb(p), u.linear, u.knobs.shoulder)) },
                                     model[size_t(fy) * s.width + fx], outputAt(fx, fy) };
            for (int k = 0; k < 4; ++k)
            {
                const Pixel got = stored(1, UINT(k), x, y);
                bad += !ClosePixel(kHalf, got, Quantise(kHalf, wants[k])) || (k == 1 && got.a != wants[k].a);
            }
        }
    }
    Check(bad == 0, "dump, %s: the four %ux%u reduced pictures and the four %ux%u crops, zebra classes in the proxy's "
                    "alpha (%zu values wrong)",
          s.format->name, rw, rh, cw, ch, bad);
}

void CheckPreview(Scene& s, const Setup& u)
{
    const UINT scale = 4, pw = Groups(s.width, scale), ph = Groups(s.height, scale);
    const std::vector<uint8_t> proxyBytes = EncodeAndReadProxy(s, u);
    const std::vector<Pixel> proxy = DecodeAll(kHalf, proxyBytes);
    ID3D12Resource* preview = MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, pw, ph, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Upload(s.model, proxyBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const unsigned table = Table({}, { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT }, { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT },
                                 {}, { preview, DXGI_FORMAT_R16G16B16A16_FLOAT });
    NrConstants c = Constants(s, u, NR_MODE_PREVIEW);
    c.flags |= NR_FLAG_ZEBRA;
    c.scale = scale;
    c.outWidth = pw;
    c.outHeight = ph;
    Dispatch(g.nr, table, c, Groups(pw, 8), Groups(ph, 8));
    Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<Pixel> got = DecodeAll(kHalf, Read(preview, 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    preview->Release();

    size_t bad = 0, striped[3] = {};
    for (UINT y = 0; y < ph; ++y)
    {
        for (UINT x = 0; x < pw; ++x)
        {
            Pixel sum = {};
            unsigned marked = 0;
            for (UINT dy = 0; dy < scale; ++dy)
            {
                for (UINT dx = 0; dx < scale; ++dx)
                {
                    const UINT qx = std::min(x * scale + dx, s.width - 1), qy = std::min(y * scale + dy, s.height - 1);
                    const Pixel e = WithAlpha(ref::Saturate(Rgb(proxy[size_t(qy) * s.width + qx])), 1.0f);
                    sum.r += e.r;
                    sum.g += e.g;
                    sum.b += e.b;
                    marked = std::max(marked, ref::ZebraClass(Rgb(e), true, u.knobs.shoulder));
                }
            }
            const float n = float(scale * scale);
            Pixel want = { sum.r / n, sum.g / n, sum.b / n, 1.0f };
            if (marked != 0 && ((x + y) / 4) % 2 == 0)
            {
                want = marked == 2 ? Pixel { 1.0f, 0.15f, 0.15f, 1.0f } : Pixel { 0.95f, 0.3f, 0.95f, 1.0f };
                ++striped[marked];
            }
            bad += !ClosePixel(kHalf, got[size_t(y) * pw + x], Quantise(kHalf, want));
        }
    }
    Check(bad == 0 && striped[1] > 0 && striped[2] > 0,
          "preview, %s: %ux%u at 1/%u, zebra stripes on %zu shoulder and %zu heavy squares (%zu pixels wrong)",
          s.format->name, pw, ph, scale, striped[1], striped[2], bad);
}

// ---------------------------------------------------------------------------------------------------------------
// ModelScale (NR_FLAG_SCALED): the model on a smaller copy of the frame. Of each side and its model side here one is
// odd and the other even, so no frame pixel's centre falls exactly between two model texels, and the CPU and the GPU
// always pick the same four texels around it.

const Pixel kSentinel = { 0.25f, 0.5f, 0.75f, 1.0f };

// How far the scaled composite may part from the CPU's, beyond the format's own steps, as a share of the pixel's
// largest channel (CheckOutput). The GPU takes the guide's log2 and the bilinear weights to a few millionths, and the
// change follows the guide by slopes of up to a few.
constexpr float kScaledSpread = 1.0f / 65536.0f;

// The model's picture (mw x mh) out of a frame-sized texture's pixels, and back into one: the rest white, which a
// pass reading beyond the picture would show as a change.
std::vector<Pixel> Picture(const std::vector<Pixel>& texture, UINT width, UINT mw, UINT mh)
{
    std::vector<Pixel> out(size_t(mw) * mh);
    for (UINT y = 0; y < mh; ++y)
        std::copy_n(texture.begin() + ptrdiff_t(size_t(y) * width), mw, out.begin() + ptrdiff_t(size_t(y) * mw));
    return out;
}

std::vector<uint8_t> Framed(const Scene& s, const std::vector<Pixel>& picture, UINT mw, UINT mh)
{
    std::vector<Pixel> texture(size_t(s.width) * s.height, Pixel { 1.0f, 1.0f, 1.0f, 1.0f });
    for (UINT y = 0; y < mh; ++y)
        std::copy_n(picture.begin() + ptrdiff_t(size_t(y) * mw), mw, texture.begin() + ptrdiff_t(size_t(y) * s.width));
    return Encode(texture);
}

// The CPU's encode of model texel (qx, qy): the light of the frame pixels it spans, each weighted by how much of it
// the texel covers, sRGB-encoded.
Pixel ExpectedScaledProxy(const Scene& s, const Setup& u, UINT qx, UINT qy)
{
    const float stepX = float(s.width) / float(ModelW(s, u)), stepY = float(s.height) / float(ModelH(s, u));
    const float loX = float(qx) * stepX, loY = float(qy) * stepY;
    const float hiX = std::min(loX + stepX, float(s.width)), hiY = std::min(loY + stepY, float(s.height));
    const UINT endX = std::min(UINT(std::ceil(hiX)), s.width), endY = std::min(UINT(std::ceil(hiY)), s.height);
    const float white = WhiteOf(u);
    ref::F3 sum = { 0.0f, 0.0f, 0.0f };
    float weight = 0.0f;
    for (UINT y = UINT(loY); y < endY; ++y)
    {
        const float wy = std::min(hiY, float(y) + 1.0f) - std::max(loY, float(y));
        for (UINT x = UINT(loX); x < endX; ++x)
        {
            const float w = wy * (std::min(hiX, float(x) + 1.0f) - std::max(loX, float(x)));
            if (w <= 0.0f)
                continue;
            ref::F3 frame = Rgb(s.Frame(x, y));
            sum = sum + ref::ProxyLight(frame, white, u.linear, u.knobs.shoulder) * w;
            weight += w;
        }
    }
    ref::F3 mean = weight > 0.0f ? sum / weight : ref::F3 { 0.0f, 0.0f, 0.0f };
    mean = { ref::Min(mean.r, 1.0f), ref::Min(mean.g, 1.0f), ref::Min(mean.b, 1.0f) };
    return WithAlpha(ref::SrgbEncode(mean), 1.0f);
}

// The encode over the model's picture as the CPU has it, and the proxy beyond it left as it was.
void CheckScaledEncode(Scene& s, const Setup& u, const char* what)
{
    const UINT mw = ModelW(s, u), mh = ModelH(s, u);
    Reset(s, u);
    Upload(s.proxy, Encode(std::vector<Pixel>(size_t(s.width) * s.height, kSentinel)), 8,
           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    RecordEncode(s, u);
    const std::vector<Pixel> proxy = DecodeAll(kHalf, Read(s.proxy, 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    size_t bad = 0, outside = 0;
    UINT firstX = 0, firstY = 0;
    Pixel got, want;
    for (UINT y = 0; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const Pixel& p = proxy[size_t(y) * s.width + x];
            if (x >= mw || y >= mh)
            {
                outside += p.r != kSentinel.r || p.g != kSentinel.g || p.b != kSentinel.b || p.a != kSentinel.a;
                continue;
            }
            const Pixel e = ExpectedScaledProxy(s, u, x, y);
            if ((!ClosePixel(kHalf, p, e) || p.a != 1.0f) && bad++ == 0)
                firstX = x, firstY = y, got = p, want = e;
        }
    }
    if (bad == 0)
        Check(outside == 0, "encode, %s, ModelScale %ux%u of %ux%u, %s: the area averages as the CPU, %zu texels "
                            "beyond the model's picture written",
              s.format->name, mw, mh, s.width, s.height, what, outside);
    else
        Check(false, "encode, %s, ModelScale %ux%u of %ux%u, %s: %zu texels differ; first (%u,%u) got %g %g %g %g, "
                     "want %g %g %g",
              s.format->name, mw, mh, s.width, s.height, what, bad, firstX, firstY, got.r, got.g, got.b, got.a, want.r,
              want.g, want.b);
}

// The fit's three textures as the GPU left them (frame-sized, as dxgi.dll makes them; the model's picture at their
// top left): the slope (gain, red, blue), the value at the texel's own guide and that guide, what the model changed.
struct Fit
{
    std::vector<Pixel> slope, value, raw;
};

// Encode, the model's output (a frame-sized texture, the model's picture at its top left), the fit and the
// composite, as dxgi.dll runs them with ModelScale. Returns the Output's bytes; the fit's textures into `fit`.
std::vector<uint8_t> RunScaled(Scene& s, const Setup& u, const std::vector<uint8_t>& modelBytes, Fit* fit)
{
    const UINT mw = ModelW(s, u), mh = ModelH(s, u);
    ID3D12Resource* textures[3];
    View views[3];
    for (int i = 0; i < 3; ++i)
    {
        textures[i] = MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, s.width, s.height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        views[i] = { textures[i], DXGI_FORMAT_R16G16B16A16_FLOAT };
    }
    Reset(s, u);
    RecordEncode(s, u);
    Upload(s.model, modelBytes, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const View model = { s.model, DXGI_FORMAT_R16G16B16A16_FLOAT };
    const View proxy = { s.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT };
    Dispatch(g.fit, FitTable(model, proxy, views[0], views[1], views[2]), Constants(s, u, NR_MODE_COMPOSITE),
             Groups(mw, 8), Groups(mh, 8));
    for (ID3D12Resource* t : textures)
        Barrier(t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const unsigned table =
        Table({}, model, proxy, ExposureView(s, u), OutputView(s), nullptr, 0, views[0], views[1], views[2]);
    Dispatch(g.nr, table, Constants(s, u, NR_MODE_COMPOSITE), Groups(s.width, 8), Groups(s.height, 8));
    Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const std::vector<uint8_t> output = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (fit != nullptr)
    {
        std::vector<Pixel>* const into[3] = { &fit->slope, &fit->value, &fit->raw };
        for (int i = 0; i < 3; ++i)
            *into[i] = DecodeAll(kHalf, Read(textures[i], 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    }
    for (ID3D12Resource* t : textures)
        t->Release();
    return output;
}

// The CPU copy of nr_fit.hlsl over the model's picture (`proxy` and `model`, mw x mh), checked against the GPU's
// textures. The half floats the GPU stores round the CPU's floats either way, and a fit's numerator can cancel, hence
// an absolute allowance of 1/4096 (of an EV, or of a chromaticity) besides the format's own.
void CheckFit(UINT width, UINT mw, UINT mh, const std::vector<Pixel>& proxy,
              const std::vector<Pixel>& model, const Fit& fit, const char* name, const char* what)
{
    const size_t count = size_t(mw) * mh;
    std::vector<float> guide(count);
    std::vector<ref::F3> target(count); // gain, red, blue
    for (size_t i = 0; i < count; ++i)
    {
        const ref::F3 p = ref::ProxyLinear(Rgb(proxy[i]));
        guide[i] = ref::Guide(p);
        target[i] = { 0.0f, 0.0f, 0.0f }; // a texel the model returned as it got it changed nothing
        if (model[i].r != proxy[i].r || model[i].g != proxy[i].g || model[i].b != proxy[i].b)
        {
            const ref::F3 o = ref::ModelLinear(Rgb(model[i]), Rgb(proxy[i]));
            const ref::F3 chroma = ref::ModelChroma(p, o);
            target[i] = { ref::ModelGain(p, o), chroma.r, chroma.b };
        }
    }
    auto at = [&](int x, int y) {
        return size_t(std::clamp(y, 0, int(mh) - 1)) * mw + size_t(std::clamp(x, 0, int(mw) - 1));
    };
    std::vector<ref::F3> a(count), b(count);
    for (UINT y = 0; y < mh; ++y)
    {
        for (UINT x = 0; x < mw; ++x)
        {
            const float centre = guide[at(int(x), int(y))];
            float mean = 0.0f, square = 0.0f;
            ref::F3 t = { 0.0f, 0.0f, 0.0f }, product = { 0.0f, 0.0f, 0.0f };
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    const size_t k = at(int(x) + dx, int(y) + dy);
                    const float d = guide[k] - centre;
                    mean += d;
                    square += d * d;
                    t = t + target[k];
                    product = product + target[k] * d;
                }
            }
            mean /= 9.0f;
            square /= 9.0f;
            t = t / 9.0f;
            product = product / 9.0f;
            const float variance = std::max(square - mean * mean, 0.0f);
            const ref::F3 slope = (product - t * mean) / (variance + ref::kFitEps);
            a[size_t(y) * mw + x] = slope;
            b[size_t(y) * mw + x] = t - slope * (mean + centre);
        }
    }
    auto close = [](float got, float want) {
        return std::fabs(got - want) <= std::max(1.0f / 4096.0f, std::fabs(want) / 256.0f);
    };
    size_t bad = 0, changed = 0;
    UINT firstX = 0, firstY = 0;
    Pixel gotSlope, wantSlope, gotValue, wantValue;
    for (UINT y = 0; y < mh; ++y)
    {
        for (UINT x = 0; x < mw; ++x)
        {
            ref::F3 sa = { 0.0f, 0.0f, 0.0f }, sb = { 0.0f, 0.0f, 0.0f };
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    sa = sa + a[at(int(x) + dx, int(y) + dy)];
                    sb = sb + b[at(int(x) + dx, int(y) + dy)];
                }
            }
            sa = sa / 9.0f;
            sb = sb / 9.0f;
            const size_t i = size_t(y) * mw + x;
            const Pixel slope = { sa.r, sa.g, sa.b, 0.0f };
            const ref::F3 v = sb + sa * guide[i];
            const Pixel value = { v.r, v.g, v.b, guide[i] };
            const Pixel raw = { target[i].r, target[i].g, target[i].b, 0.0f };
            const size_t j = size_t(y) * width + x; // the textures are frame-sized
            const Pixel& gs = fit.slope[j];
            const Pixel& gv = fit.value[j];
            const Pixel& gr = fit.raw[j];
            changed += raw.r != 0.0f || raw.g != 0.0f || raw.b != 0.0f;
            const bool ok = close(gs.r, slope.r) && close(gs.g, slope.g) && close(gs.b, slope.b) &&
                            close(gv.r, value.r) && close(gv.g, value.g) && close(gv.b, value.b) &&
                            close(gv.a, value.a) && close(gr.r, raw.r) && close(gr.g, raw.g) && close(gr.b, raw.b);
            if (!ok && bad++ == 0)
                firstX = x, firstY = y, gotSlope = gs, wantSlope = slope, gotValue = gv, wantValue = value;
        }
    }
    if (bad == 0)
        Check(true, "fit, %s, ModelScale %ux%u, %s: slopes, values and changes of %zu texels as the CPU (%zu changed)",
              name, mw, mh, what, count, changed);
    else
        Check(false, "fit, %s, ModelScale %ux%u, %s: %zu texels wrong; first (%u,%u) slope got %g %g %g want %g %g %g, "
                     "value got %g %g %g %g want %g %g %g %g",
              name, mw, mh, what, bad, firstX, firstY, gotSlope.r, gotSlope.g, gotSlope.b, wantSlope.r, wantSlope.g,
              wantSlope.b, gotValue.r, gotValue.g, gotValue.b, gotValue.a, wantValue.r, wantValue.g, wantValue.b,
              wantValue.a);
}

// The four model texels around frame pixel (x, y) and their bilinear weights, as nr.hlsl's ScaledChange takes them.
struct Taps
{
    UINT x[4], y[4];
    float weight[4];
};

Taps TapsAt(const Scene& s, const Setup& u, UINT x, UINT y)
{
    const UINT mw = ModelW(s, u), mh = ModelH(s, u);
    const float stepX = float(s.width) / float(mw), stepY = float(s.height) / float(mh);
    const float ux = std::clamp((float(x) + 0.5f) / stepX - 0.5f, 0.0f, float(mw) - 1.0f);
    const float uy = std::clamp((float(y) + 0.5f) / stepY - 0.5f, 0.0f, float(mh) - 1.0f);
    const UINT x0 = UINT(ux), y0 = UINT(uy);
    const UINT x1 = std::min(x0 + 1, mw - 1), y1 = std::min(y0 + 1, mh - 1);
    const float fx = ux - float(x0), fy = uy - float(y0);
    return { { x0, x1, x0, x1 }, { y0, y0, y1, y1 },
             { (1.0f - fx) * (1.0f - fy), fx * (1.0f - fy), (1.0f - fx) * fy, fx * fy } };
}

// nr.hlsl's ScaledChange from the GPU's own fit, for frame pixel (x, y) whose guide is `guide`.
bool ScaledChange(const Scene& s, const Setup& u, const Fit& fit, UINT x, UINT y, float guide, float* change,
                  ref::F3* chroma)
{
    const Taps taps = TapsAt(s, u, x, y);
    ref::F3 sum = { 0.0f, 0.0f, 0.0f };
    ref::F3 low = { 1.0e30f, 1.0e30f, 1.0e30f }, high = { -1.0e30f, -1.0e30f, -1.0e30f };
    for (int i = 0; i < 4; ++i)
    {
        const size_t j = size_t(taps.y[i]) * s.width + taps.x[i];
        const Pixel& value = fit.value[j];
        const ref::F3 raw = Rgb(fit.raw[j]);
        sum = sum + (Rgb(fit.slope[j]) * (guide - value.a) + Rgb(value)) * taps.weight[i];
        low = { ref::Min(low.r, raw.r), ref::Min(low.g, raw.g), ref::Min(low.b, raw.b) };
        high = { ref::Max(high.r, raw.r), ref::Max(high.g, raw.g), ref::Max(high.b, raw.b) };
    }
    const ref::F3 held = { ref::Min(ref::Max(sum.r, low.r), high.r), ref::Min(ref::Max(sum.g, low.g), high.g),
                           ref::Min(ref::Max(sum.b, low.b), high.b) };
    *change = held.r;
    *chroma = ref::ChromaFromRedBlue(held.g, held.b);
    return low.r != 0.0f || low.g != 0.0f || low.b != 0.0f || high.r != 0.0f || high.g != 0.0f || high.b != 0.0f;
}

// What the composite with ModelScale must leave in texture pixel (tx, ty), from the GPU's own fit.
Pixel ExpectedScaledOutput(const Scene& s, const Setup& u, const Fit& fit, UINT tx, UINT ty, bool* exact)
{
    const size_t i = size_t(ty) * s.textureWidth + tx;
    *exact = true;
    if (tx < s.baseX || tx >= s.baseX + s.width || ty < s.baseY || ty >= s.baseY + s.height)
        return s.texture[i];
    const UINT x = tx - s.baseX, y = ty - s.baseY;
    Pixel frame = s.texture[i];
    const float white = WhiteOf(u);
    bool written = false;
    Pixel result = frame;
    float change = 0.0f;
    ref::F3 chroma;
    if (u.knobs.detail != 0.0f && Finite(frame) &&
        ScaledChange(s, u, fit, x, y, ref::Guide(ref::ProxyLight(Rgb(frame), white, u.linear, u.knobs.shoulder)), &change,
                     &chroma))
    {
        const ref::F3 r = ref::ApplyChange(Rgb(frame), change, chroma, white, u.linear, u.knobs);
        result = { r.r, r.g, r.b, frame.a };
        written = true;
    }
    *exact = !written;
    return written ? Quantise(*s.format, result) : result;
}

// Where the model brightened all four texels around a pixel by exactly `ev` (no clipping, well above the floor), the
// pixel must come out brighter by that much: a check that leans on neither CPU copy.
void CheckScaledRatio(const Scene& s, const Setup& u, const Fit& fit, const std::vector<uint8_t>& output, float ev,
                      const char* what)
{
    size_t counted = 0, bad = 0;
    double worst = 0.0;
    for (UINT y = 1; y < s.height; ++y)
    {
        for (UINT x = 0; x < s.width; ++x)
        {
            const Taps taps = TapsAt(s, u, x, y);
            bool uniform = true;
            for (int i = 0; i < 4; ++i)
                uniform &= std::fabs(fit.raw[size_t(taps.y[i]) * s.width + taps.x[i]].r - ev) < 0.002f;
            const Pixel& f = s.Frame(x, y);
            if (!uniform || !Finite(f))
                continue;
            const size_t i = size_t(y + s.baseY) * s.textureWidth + x + s.baseX;
            const Pixel o = Decode(*s.format, output.data() + i * s.format->bytes);
            // A display-encoded frame in linear light, where the gain is applied; its darks are too coarse in 8 bits
            // for a ratio.
            const bool linear = s.format->linear;
            const float before = linear ? Luma(f) : Luma(WithAlpha(ref::SrgbDecode(Rgb(f)), 1.0f));
            const float after = linear ? Luma(o) : Luma(WithAlpha(ref::SrgbDecode(Rgb(o)), 1.0f));
            if (before < (linear ? 1.0e-6f : 0.02f))
                continue;
            const double ratio = std::log2(double(after) / double(before));
            worst = std::max(worst, std::fabs(ratio - ev));
            ++counted;
            const double allowed = s.format->dxgi == DXGI_FORMAT_R11G11B10_FLOAT ? 0.06 : linear ? 0.02 : 0.1;
            bad += std::fabs(ratio - ev) > allowed;
        }
    }
    Check(counted > 100 && bad == 0,
          "composite, %s, %s: Output / frame is %+.2f EV over the %zu pixels whose four model texels all changed "
          "by that (worst off by %.3f EV)",
          s.format->name, what, double(ev), counted, worst);
}

// Everything ModelScale adds, on one frame: `base` with the model at mw x mh.
void TestScaled(Scene& s, const Setup& base, UINT mw, UINT mh)
{
    Setup u = base;
    u.modelWidth = mw;
    u.modelHeight = mh;
    char what[160];
    CheckScaledEncode(s, u, u.linear ? "white point 2.5" : "display-encoded");
    if (u.linear)
    {
        Setup exposure = u;
        exposure.whiteScale = 5.0f;
        exposure.useExposure = true;
        exposure.exposure = 2.0f;
        CheckScaledEncode(s, exposure, "pre-exposure 5 over an exposure texture of 2");
    }

    const std::vector<Pixel> proxy = Picture(DecodeAll(kHalf, EncodeAndReadProxy(s, u)), s.width, mw, mh);
    std::snprintf(what, sizeof what, "ModelScale %ux%u, the model returns its input", mw, mh);
    CheckUntouched(s, RunScaled(s, u, Framed(s, proxy, mw, mh), nullptr), what);

    Setup pure = u;
    pure.outputMode = OutputMode::PurePlus;
    CheckUntouched(s, RunScaled(s, pure, Framed(s, proxy, mw, mh), nullptr),
                   "budget: identical model and proxy preserve the original at full detail");
    const std::vector<Pixel> brighter = MakeModel(proxy, [](ref::F3 p, size_t) { return p * std::exp2(0.5f); });
    Setup off = u;
    off.knobs.detail = 0.0f;
    std::snprintf(what, sizeof what, "ModelScale %ux%u, DetailStrength 0", mw, mh);
    CheckUntouched(s, RunScaled(s, off, Framed(s, brighter, mw, mh), nullptr), what);

    Fit fit;
    std::vector<uint8_t> output = RunScaled(s, u, Framed(s, brighter, mw, mh), &fit);
    CheckFit(s.width, mw, mh, proxy, brighter, fit, s.format->name, "model +0.5 EV");
    std::snprintf(what, sizeof what, "ModelScale %ux%u, model +0.5 EV", mw, mh);
    CheckOutput(
        s, output, [&](UINT tx, UINT ty, bool* exact) { return ExpectedScaledOutput(s, u, fit, tx, ty, exact); }, what,
        kScaledSpread);
    CheckScaledRatio(s, u, fit, output, 0.5f, what);

    // Brighter and warmer by the column, every third texel left as it was: edges in the model's change for the fit to
    // follow and the hold to clamp, with the colour turned up.
    std::vector<Pixel> mixed = MakeModel(proxy, [mw](ref::F3 p, size_t i) {
        const float k = 1.0f + 0.25f * float(i % mw) / float(mw);
        return ref::F3 { p.r * 1.12f * k, p.g * 1.05f * k, p.b * 0.97f };
    });
    for (size_t i = 0; i < mixed.size(); i += 3)
        mixed[i] = proxy[i];
    Setup knobs = u;
    knobs.knobs.colour = 1.5f;
    knobs.knobs.detail = 1.3f;
    output = RunScaled(s, knobs, Framed(s, mixed, mw, mh), &fit);
    CheckFit(s.width, mw, mh, proxy, mixed, fit, s.format->name, "mixed model");
    std::snprintf(what, sizeof what, "ModelScale %ux%u, mixed model, ColourStrength 1.5, DetailStrength 1.3", mw, mh);
    CheckOutput(
        s, output, [&](UINT tx, UINT ty, bool* exact) { return ExpectedScaledOutput(s, knobs, fit, tx, ty, exact); },
        what, kScaledSpread);
}

// ---------------------------------------------------------------------------------------------------------------

// Exercise the manual grade with an identity model and one that turns everything grey.
void TestColourCorrection(const Format& f, OutputMode mode = OutputMode::Composite)
{
    using ref::F3;
    const auto linear = [&](Pixel p) { return f.linear ? Rgb(p) : ref::SrgbDecode(Rgb(p)); };
    const auto encoded = [&](F3 c) { return WithAlpha(f.linear ? c : ref::SrgbEncode(c), 0.75f); };
    Scene s = MakeSceneOf(f, 128, 16, 4, [&](UINT x, UINT) {
        const F3 patches[] = { { 0.23f, 0.25f, 0.075f }, { 0.26f, 0.20f, 0.26f },
                               { 0.25f, 0.25f, 0.25f }, { 0.65f, 0.0f, 0.0f },
                               { 0.91f, 0.74f, 0.57f }, { 0.12f, 0.25f, 0.34f },
                               { 1.0f, 1.0f, 1.0f }, { 0.42f, 0.24f, 0.16f } };
        return encoded(patches[x / 16]);
    });
    Setup u;
    u.linear = f.linear;
    u.whiteScale = 1.0f;
    u.outputMode = mode;
    const auto original = EncodeAndReadProxy(s, u);
    auto read = [&](const std::vector<uint8_t>& output, UINT x) {
        return Decode(f, output.data() + (size_t(s.baseY + 8) * s.textureWidth + s.baseX + x) * f.bytes);
    };
    for (UINT factor : { 1u, 2u })
    {
        if (factor > 1 && mode == OutputMode::PurePlus)
            break; // both direct modes always use full resolution
        const UINT w = s.width / factor, h = s.height / factor;
        Setup test = u;
        test.modelWidth = w;
        test.modelHeight = h;
        const auto proxy = Picture(DecodeAll(kHalf, EncodeAndReadProxy(s, test)), s.width, w, h);
        auto bytes = Framed(s, proxy, w, h);
        auto run = [&]() { return factor == 1 ? RunComposite(s, test, bytes) : RunScaled(s, test, bytes, nullptr); };
        const auto raw = run();
        if (mode == OutputMode::PurePlus)
        {
            // A migrated profile must reach the shader without a hidden second grade.
            test.grade.foliage = -0.06f;
            test.grade.firelight = 0.28f;
            test.grade.waterSky = 0.60f;
            test.grade.warmth = 0.07f;
            const auto previous = run();
            test.grade.SetAmount(0.30f);
            const auto midway = run();
            test.grade.SetAmount(0.0f);
            const auto neutralMix = run();
            test.grade.SetAmount(0.60f);
            Check(run() == previous && previous != midway && midway != neutralMix,
                  "filters: %s return to saved mix is pixel-exact", f.name);
            test.grade = {};
            test.grade.warmth = 0.07f;
            Check(run() == neutralMix, "filters: %s zero Colour keeps only Warmth", f.name);
            test.grade.foliage = -0.03f;
            test.grade.firelight = 0.14f;
            test.grade.waterSky = 0.30f;
            Check(run() == midway, "filters: %s half mix matches independent reference coefficients", f.name);
            test.grade = {};
            test.grade.SetAmount(0.80f);
            const auto boosted = run();
            test.grade.SetAmount(-0.80f);
            const auto reduced = run();
            auto chroma = [&](const std::vector<uint8_t>& frame, UINT at) {
                const F3 v = linear(read(frame, at));
                return std::max({ v.r, v.g, v.b }) - std::min({ v.r, v.g, v.b });
            };
            bool correct = true;
            for (UINT at : {8u, 72u, 88u})
                correct &= chroma(boosted, at) > chroma(raw, at) && chroma(raw, at) > chroma(reduced, at);
            Check(correct && chroma(boosted, 40) == 0 && chroma(boosted, 104) == 0 &&
                      read(reduced, 104).a == read(raw, 104).a,
                  "filters: %s signed Colour adjusts foliage, fire and water together, leaving grey and white neutral",
                  f.name);
            test.grade.enabled = false;
            Check(run() == raw, "filters: %s group bypass matches unfiltered Pure NR+", f.name);
            test.grade = {};
        }
        test.grade.stone = 0.5f;
        const auto half = run();
        test.grade.stone = 1.0f;
        test.grade.foliage = test.grade.firelight = test.grade.waterSky = 0.75f;
        const auto full = run();
        const F3 leaf = linear(read(full, 8)), wall = linear(read(full, 24)), grey = linear(read(full, 40));
        const F3 before = linear(read(raw, 24)), middle = linear(read(half, 24)), source = linear(read(raw, 8));
        Check(leaf.r / leaf.g < source.r / source.g - 0.08f && leaf.r / leaf.g > 0.55f &&
                  std::fabs(wall.b - wall.g) < 0.037f && std::fabs(wall.r - wall.g) < 0.037f &&
                  std::fabs(middle.b - (wall.b + before.b) * 0.5f) < 0.01f &&
                  std::fabs(Dot(wall - before, ref::kLuma)) < 0.006f && std::fabs(Dot(leaf - source, ref::kLuma)) < 0.006f &&
                  grey.r == grey.g && grey.g == grey.b && read(full, 56).r == read(raw, 56).r,
              "Foliage and Stone, %s, 1/%u: greener leaf, less purple wall, keeps luma, grey and red light",
              f.name, factor);
        const F3 fire = linear(read(full, 72)), lake = linear(read(full, 88)), white = linear(read(full, 104));
        const F3 skin = linear(read(full, 120)), baseSkin = linear(read(raw, 120));
        Check(fire.b / fire.r < 0.54f && lake.b / lake.g > 1.45f && white.r == white.g && white.g == white.b &&
                  std::fabs(skin.r - baseSkin.r) < 0.006f && std::fabs(skin.b - baseSkin.b) < 0.006f,
              "Firelight and WaterSky, %s, 1/%u: orange light, bluer lake, neutral white and unlit skin",
              f.name, factor);
        test.grade.enabled = false;
        Check(run() == raw, "manual colour off, %s, 1/%u: bitwise bypass", f.name, factor);
        test.grade = {};
        test.grade.vibrance = 0.6f;
        const auto vivid = run();
        Check(linear(read(vivid, 24)).b > before.b + 0.01f && read(vivid, 56).r == read(raw, 56).r,
              "Vibrance, %s, 1/%u: lifts muted colour and leaves saturated red", f.name, factor);
        test.grade = {};
        test.grade.foliage = test.grade.firelight = test.grade.waterSky = -0.8f;
        const auto soft = run();
        Check(linear(read(soft, 8)).b > source.b && linear(read(soft, 72)).b > linear(read(raw, 72)).b &&
                  linear(read(soft, 88)).b < linear(read(raw, 88)).b,
              "negative band controls, %s, 1/%u: fade their own colours", f.name, factor);
        bytes = Framed(s, MakeModel(proxy, [](F3 c, size_t) {
            const float y = Dot(c, ref::kLuma);
            return F3 { y, y, y };
        }), w, h);
        test.grade = {};
        const auto washed = run();
        test.grade.foliage = test.grade.firelight = 0.8f;
        const auto restored = run();
        const F3 paleLeaf = linear(read(washed, 8)), paleFire = linear(read(washed, 72));
        const F3 newLeaf = linear(read(restored, 8)), newFire = linear(read(restored, 72));
        Check(newLeaf.g - newLeaf.b > paleLeaf.g - paleLeaf.b + 0.05f &&
                  newFire.r - newFire.b > paleFire.r - paleFire.b + 0.08f &&
                  read(restored, 104).r == read(restored, 104).b,
              "source recovery, %s, 1/%u: washed leaves and fire regain colour, white stays neutral", f.name, factor);
        test.grade.hue = 30.0f;
        test.grade.tint = -0.1f;
        test.knobs.detail = 0.0f;
        CheckUntouched(s, run(), "colour correction with Strength zero");
    }

    // +120 degrees cycles RGB to BRG before restoring luma. On red, the out-of-gamut result must end on
    // the green axis with the same luminance. Check the divider and left side too, with an identity model.
    u.grade.hue = 120.0f;
    u.splitX = 12;
    const auto hue = RunComposite(s, u, original);
    const F3 light = linear(read(hue, 56));
    Check(read(hue, 8).r == s.Frame(8, 8).r && read(hue, 10).r == 0.0f && read(hue, 12).g == 1.0f &&
              read(hue, 40).r == s.Frame(40, 8).r && light.r < 0.001f && light.b < 0.001f && light.g > 0.17f &&
              std::fabs(Dot(light - linear(s.Frame(56, 8)), ref::kLuma)) < 0.005f && read(hue, 56).a == s.Frame(56, 8).a,
          "Hue, %s: NR side only, identity model, neutral grey, gamut, luma and alpha", f.name);
    u.grade.hue = 0.0f;
    u.grade.warmth = -0.10f;
    u.grade.tint = -0.20f;
    u.knobs.colour = 0.0f;
    const auto balance = RunComposite(s, u, original);
    const F3 grey = linear(read(balance, 40));
    Check(std::fabs(grey.r / grey.g - std::exp2(-0.3f)) < 0.025f &&
              std::fabs(grey.b / grey.g - std::exp2(-0.1f)) < 0.025f &&
              std::fabs(Dot(grey - linear(s.Frame(40, 8)), ref::kLuma)) < 0.005f,
          "manual colour, %s: Warmth and Tint set R/G and B/G even with Colour zero", f.name);
    Drop(s);
}

void DispatchLighting(const Scene& s, ID3D12Resource* history, unsigned table, NrConstants c)
{
    Dispatch(g.stats, table, c, 1, 1);
    if (c.nrContrast > 0.0f || (c.flags & NR_FLAG_STABLE_SCENE))
    {
        UavBarrier(history);
        c.mode = (c.flags & NR_FLAG_STABLE_SCENE) ? NR_STATS_REGIONS : NR_STATS_LIGHT_FIELD;
        Dispatch(g.stats, table, c, c.lightCols, c.lightRows);
    }
    UavBarrier(history);
    if (c.reserved & NR_MATCH_RANGE)
    {
        auto r = NrWhite::RangeProbe(c);
        Dispatch(g.nr, table, r, Groups(2 * NrRangeCols(s.width), 8), Groups(NrRangeRows(s.height), 8));
        UavBarrier(s.output);
        UavBarrier(history);
        r.mode = NR_STATS_RANGE;
        Dispatch(g.stats, table, r, 1, 1);
        UavBarrier(history);
    }
    c.mode = NR_MODE_COMPOSITE;
    Dispatch(g.nr, table, c, Groups(s.width, 8), Groups(s.height, 8));
}

// A night scene at 40 FPS. A bright swinging lamp covers one eighth of the image. Independently
// drive the illumination entering NR and the model's own brightness gain on a 1-pixel background.
// Use the compiled stats and composite passes, with a persistent UAV just as in the game.
void TestExposureStability(const Format& f)
{
    using ref::F3;
    Scene s = MakeSceneOf(f, 128, 64, 4, [](UINT, UINT) { return Pixel { 0, 0, 0, 0.75f }; });
    Setup u;
    u.outputMode = OutputMode::PurePlus;
    u.linear = f.linear;
    u.useExposure = f.linear;
    u.whiteScale = 1.0f;
    u.exposure = 16.0f;
    u.frame = 1;
    const float base = f.linear ? 0.016f : 0.085f;
    constexpr UINT64 size = NR_STABILITY_BYTES + NR_RANGE_BYTES;
    ID3D12Resource* history = MakeBuffer(size, D3D12_HEAP_TYPE_DEFAULT);
    const auto at = [&](UINT x, UINT y) { return (size_t(s.baseY + y) * s.textureWidth + s.baseX + x) * f.bytes; };
    auto value = [&](const std::vector<uint8_t>& bytes, UINT x) {
        const F3 c = Rgb(Decode(f, bytes.data() + at(x, 8)));
        return f.linear ? c.r / WhiteOf(u) : ref::SrgbDecode1(c.r);
    };
    View depth{}, motion{};
    bool block = false;
    bool skyPulse = false, inverted = true, fineDetail = false;
    float skyLevel = 0.0f;
    bool rangeLamp = false;
    View skyCurve{};
    bool bands = false;
    bool rockBands = false;
    float rockEV = 0.0f;
    float cloudPulse = 0.0f;
    unsigned cloudPhase = 0;
    float frameTime = 1.0f / 40.0f;
    auto draw = [&](ExposureStability mode, float input, float gain, bool bright, bool restart) {
        ++u.frame;
        u.stability = mode;
        for (UINT y = 0; y < s.height; ++y)
            for (UINT x = 0; x < s.width; ++x)
            {
                const float region = rockBands ? ((x & 16) ? (f.linear ? 3.0f : 1.5f) : 0.30f) :
                                     block && x >= 72 ? 2.5f : 1.0f;
                const float cloud = bands && x < 92 ? 0.125f : 1.0f;
                const float v = skyPulse && x >= 72 && x < 112 ? skyLevel * cloud :
                                x < 112 ? base * input * region * ((x & 1) ? 1.25f : 1.0f)
                                        : (bright ? (f.linear ? 4.0f : 1.0f) : rangeLamp ? 0.075f : 0.75f);
                const F3 c = skyPulse && x >= 72 && x < 112 ? F3 { 0.4f * v, 0.76f * v, v } :
                                                            F3 { v, 0.8f * v, 0.5f * v };
                Encode(f, WithAlpha(f.linear ? c * WhiteOf(u) : ref::SrgbEncode(c), 0.75f), s.bytes.data() + at(x, y));
            }
        auto proxy = EncodeAndReadProxy(s, u);
        if (gain != 1.0f)
        {
            // Preserve the lamp exactly as the game drew it.
            auto changed = DecodeAll(kHalf, proxy);
            for (size_t i = 0; i < changed.size(); ++i)
            {
                const size_t x = i % s.width;
                if (x < 112 && (!skyPulse || x >= 72))
                {
                    const float texture = fineDetail ? (((x + cloudPhase) & 1) ? 1.18f : 0.82f) : 1.0f;
                    const float pulse = rockBands ? std::exp2(rockEV * ((x & 16) ? 1.0f : -1.0f)) :
                                        bands ? std::exp2(cloudPulse * (x < 92 ? 1.0f : -0.65f)) : 1.0f;
                    changed[i] = WithAlpha(ref::SrgbEncode(ref::SrgbDecode(Rgb(changed[i])) * (gain * texture * pulse)), 1.0f);
                }
            }
            proxy = Encode(changed);
        }
        if (mode == ExposureStability::Off)
            return RunComposite(s, u, proxy);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, proxy, 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(history, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table(depth, { s.model, kHalf.dxgi }, { s.proxy, kHalf.dxgi },
                                     skyCurve.resource ? skyCurve : ExposureView(s, u),
                                     OutputView(s), history, size, motion);
        NrConstants c = Constants(s, u, NR_STATS_STABILIZE);
        if (skyCurve.resource) c.flags |= NR_FLAG_AUTO_INPUT;
        c.flags |= NR_FLAG_STABILIZE;
        if (mode == ExposureStability::Scene)
            c.flags |= NR_FLAG_STABLE_SCENE;
        if (depth.resource)
        {
            c.flags |= NR_FLAG_STABLE_DEPTH;
            if (inverted)
                c.flags |= NR_FLAG_DEPTH_INVERTED;
            c.guideWidth = 64;
            c.guideHeight = 32;
            c.depthBaseX = 2;
            c.depthBaseY = 1;
        }
        if (motion.resource)
        {
            c.flags |= NR_FLAG_STABLE_MOTION;
            c.outWidth = 64;
            c.outHeight = 32;
            c.motionBaseX = 2;
            c.motionBaseY = 1;
            c.stepX = 1;
            c.stepY = -1;
        }
        c.seconds = restart ? 0.0f : frameTime;
        if (rangeLamp) c.reserved |= NR_MATCH_RANGE;
        DispatchLighting(s, history, table, c);
        Barrier(history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        return Read(s.output, f.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };

    using Mode = ExposureStability;
    bool exact = true;
    for (int i = 0; i < 4; ++i)
    {
        auto out = draw(Mode::NR, 1.0f, 1.0f, (i & 1) != 0, i == 0);
        exact &= out == s.bytes;
    }
    Check(exact, "stability: %s isolated lamp change with identity model is bit-exact", f.name);
    bool isolated = true;
    for (int i = 0; i < 8; ++i)
        isolated &= draw(Mode::Scene, 1.0f, 1.0f, (i & 1) != 0, i == 0) == s.bytes;
    Check(isolated, "stability: %s Adaptive leaves isolated lamp and background intact", f.name);
    bool lamp = true, detail = true;
    auto swing = [&](Mode mode, bool modelShift) {
        float low = 100.0f, high = 0.0f;
        for (int i = 0; i < 40; ++i)
        {
            const float ev = 0.25f * std::sin(float(i) * (3.14159265f / 8.0f));
            auto out = draw(mode, modelShift ? 1.0f : std::exp2(ev), modelShift ? std::exp2(ev) : 1.0f,
                            ev > 0.0f, i == 0);
            if (i < 8)
                continue;
            const float v = value(out, 32);
            low = std::min(low, v);
            high = std::max(high, v);
            lamp &= !std::memcmp(out.data() + at(120, 8), s.bytes.data() + at(120, 8), f.bytes);
            detail &= std::fabs(value(out, 33) / v - 1.25f) < 0.09f;
        }
        return std::log2(high / low);
    };
    const float raw = swing(Mode::Off, true);
    const float corrected = swing(Mode::NR, true);
    Check(raw > 0.44f && corrected < 0.15f, "stability: %s model pumping %.4f -> %.4f EV peak to peak",
          f.name, raw, corrected);
    const float adaptive = swing(Mode::Scene, true);
    Check(adaptive < 0.15f, "stability: %s Adaptive model pumping %.4f -> %.4f EV peak to peak", f.name, raw, adaptive);
    const float real = swing(Mode::NR, false);
    const float passed = swing(Mode::Scene, false);
    Check(real > 0.44f && std::fabs(passed - real) < 0.03f,
          "stability: %s real input light preserved, NR only %.4f, Adaptive %.4f EV", f.name, real, passed);
    Check(lamp, "stability: %s lamp still swings", f.name);
    Check(detail, "stability: %s adjacent 1-pixel contrast intact", f.name);
    auto cut = draw(Mode::Scene, 4.0f, 1.0f, true, false);
    Check(cut == s.bytes, "stability: %s abrupt scene cut starts fresh", f.name);
    auto reset = draw(Mode::Scene, 3.0f, 1.0f, true, true);
    Check(reset == s.bytes, "stability: %s explicit reset ignores old history", f.name);
    u.frame += 12;
    auto gap = draw(Mode::Scene, 2.0f, 1.0f, true, false);
    Check(gap == s.bytes, "stability: %s missing frames cannot reuse stale exposure", f.name);
    auto dark = draw(Mode::Scene, 0.0f, 1.0f, true, false);
    Check(dark == s.bytes, "stability: %s no valid midtones bypass", f.name);
    auto back = draw(Mode::Scene, 1.0f, 1.0f, true, false);
    Check(back == s.bytes, "stability: %s recovery from black", f.name);
    u.splitX = 64;
    auto split = draw(Mode::Scene, 1.0f, 1.4f, true, false);
    Check(!std::memcmp(split.data() + at(0, 8), s.bytes.data() + at(0, 8), 62 * f.bytes) &&
              std::fabs(value(split, 86) / value(split, 12) - 1.0f) < 0.06f,
          "stability: %s only the NR side is stabilised", f.name);
    auto fresh = draw(Mode::Scene, 1.0f, 1.4f, true, true);
    Check(!std::memcmp(fresh.data() + at(0, 8), s.bytes.data() + at(0, 8), 62 * f.bytes) &&
              std::fabs(value(fresh, 86) / value(fresh, 12) - 1.4f) < 0.06f,
          "stability: %s split shows full NR gain with no history", f.name);
    u.splitX = 0;
    if (f.linear)
    {
        draw(Mode::Scene, 1.0f, 1.0f, true, true);
        u.exposure *= 4.0f;
        auto step = draw(Mode::Scene, 4.0f, 1.0f, true, false);
        const float multiple = value(step, 32) / base;
        Check(step == s.bytes && std::fabs(multiple - 4.0f) < 0.06f,
              "stability: %s exposure texture step does not dim identical raw input (%.3fx)", f.name, multiple);
        u.exposure /= 4.0f;
    }
    auto progress = [&](float target, int frames) {
        frameTime = 0.30f / float(frames);
        const float start = value(draw(Mode::Scene, 1.0f, 1.0f, true, true), 32);
        float current = start;
        for (int i = 0; i < frames; ++i)
            current = value(draw(Mode::Scene, 1.0f, target, true, false), 32);
        return std::log2(current / start);
    };
    const float rise = progress(2.0f, 12), fall = -progress(0.5f, 12), faster = progress(2.0f, 24);
    Check(std::fabs(fall - 1.0f) < 0.07f && std::fabs(rise - 1.0f) < 0.07f && std::fabs(rise - faster) < 0.06f,
          "stability: %s sustained NR change after 300ms bright %.3f / dark %.3f EV, bright at double fps %.3f", f.name, rise, fall, faster);
    frameTime = 1.0f / 40.0f;

    // A large moving bright area in a panning view. The guidance subrect is half resolution.
    constexpr auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto* z = MakeTexture(DXGI_FORMAT_R32_FLOAT, 68, 34, state);
    auto* mv = MakeTexture(DXGI_FORMAT_R32G32_FLOAT, 68, 34, state);
    std::vector<uint8_t> db(68 * 34 * 4), mb(68 * 34 * 8);
    for (size_t i = 0; i < 68 * 34; ++i)
    {
        const bool local = i % 68 >= 38 && i % 68 < 58;
        const float d = local ? 0.0f : 0.5f, vx = local ? 0.14f : 0.025f;
        std::memcpy(db.data() + i * 4, &d, 4);
        std::memcpy(mb.data() + i * 8, &vx, 4);
    }
    auto background = [&]() {
        block = false;
        const float start = value(draw(Mode::Scene, 1.0f, 1.0f, true, true), 32);
        block = true;
        return value(draw(Mode::Scene, 1.0f, 1.0f, true, false), 32) / start;
    };
    Reset(s, u);
    Upload(z, db, 4, state);
    Upload(mv, mb, 8, state);
    Read(s.output, f.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const float plain = background();
    depth = { z, DXGI_FORMAT_R32_FLOAT };
    const float sky = background();
    motion = { mv, DXGI_FORMAT_R32G32_FLOAT };
    const float both = background();
    depth = {};
    const float moving = background();
    Check(std::fabs(plain - 1) < 0.01f && std::fabs(sky - 1) < 0.05f && std::fabs(moving - 1) < 0.05f && std::fabs(both - 1) < 0.05f,
          "stability: %s wall brightness plain %.3f, depth %.3f, motion %.3f, both %.3f", f.name, plain, sky, moving, both);

    // A stable blue sky on the original side, only the model's sky fluctuates. A global
    // midtone meter alone misses this. Test the actual graded result as well as raw RGB.
    block = false;
    skyPulse = true;
    u.nrSky = false; // exact fallback from the previous release
    skyLevel = 0.32f;
    motion = {};
    depth = { z, DXGI_FORMAT_R32_FLOAT };
    auto skySwing = [&](Mode mode) {
        const auto dim = draw(mode, 1.0f, 0.80f, false, true);
        const auto lit = draw(mode, 1.0f, 1.20f, true, false);
        return std::log2(value(lit, 90) / value(dim, 90));
    };
    const float uncontrolled = skySwing(Mode::Off);
    const float nrOnly = skySwing(Mode::NR);
    const float guarded = skySwing(Mode::Scene);
    Check(uncontrolled > 0.50f && nrOnly > 0.45f && guarded == 0.0f,
          "sky: %s isolated NR pulse off %.4f, NR only %.4f, original sky %.4f EV", f.name, uncontrolled, nrOnly, guarded);
    const auto hist = ReadBuffer(history, size, D3D12_RESOURCE_STATE_COMMON);
    const auto* diag = hist.data() + NR_SKY_OFFSET / 4;
    float step[2];
    std::memcpy(step, diag + 5, sizeof step);
    Check(diag[0] == u.frame && diag[7] == u.frame && diag[1] == 1280 && diag[2] == 1280 &&
              std::fabs(step[0]) < 0.0001f && step[1] > 0.01f,
          "sky: %s log tags, coverage %u/4096, input/NR gain steps %.4f/%.4f", f.name, diag[1], step[0], step[1]);
    auto exactSky = draw(Mode::Scene, 1.0f, 1.8f, false, false);
    Check(!std::memcmp(exactSky.data() + at(74, 8), s.bytes.data() + at(74, 8), 36 * f.bytes) &&
              !std::memcmp(exactSky.data() + at(32, 8), s.bytes.data() + at(32, 8), f.bytes),
          "sky: %s stable sky and wall are bit-exact", f.name);
    skyLevel = f.linear ? 4.0f : 0.98f;
    auto sun = draw(Mode::Scene, 1.0f, 0.72f, true, false);
    Check(!std::memcmp(sun.data() + at(90, 8), s.bytes.data() + at(90, 8), f.bytes),
          "sky: %s preserves bright original even beyond the shoulder", f.name);
    skyLevel = 0.32f;
    u.grade.enabled = true;
    u.grade.waterSky = 0.32f;
    u.grade.warmth = -0.07f;
    u.grade.tint = 0.05f;
    u.grade.vibrance = -0.20f;
    u.splitX = 85;
    const auto originalGrade = draw(Mode::Off, 1.0f, 1.0f, true, true);
    const auto skyGrade = draw(Mode::Scene, 1.0f, 1.6f, true, true);
    Check(!std::memcmp(skyGrade.data() + at(78, 8), s.bytes.data() + at(78, 8), f.bytes) &&
              !std::memcmp(skyGrade.data() + at(96, 8), originalGrade.data() + at(96, 8), f.bytes) &&
              std::memcmp(skyGrade.data() + at(96, 8), s.bytes.data() + at(96, 8), f.bytes),
          "sky: %s split keeps original left, user's manual colour exactly once on right", f.name);
    u.grade = {};
    u.splitX = 0;
    inverted = false;
    for (size_t i = 0; i < 68 * 34; ++i)
    {
        const float d = i % 68 >= 38 && i % 68 < 58 ? 1.0f : 0.5f;
        std::memcpy(db.data() + i * 4, &d, 4);
    }
    Upload(z, db, 4, state);
    Submit();
    Check(skySwing(Mode::Scene) == 0.0f && skySwing(Mode::Game) == 0.0f,
          "sky: %s both paths handle standard depth and nonzero subrect", f.name);
    u.nrSky = true;
    rangeLamp = true;
    const float cloud = value(draw(Mode::Scene, 1.0f, 1.32f, false, true), 90);
    const float keptCloud = cloud / value(s.bytes, 90);
    float flicker = 0;
    for (int i = 0; i < 12; ++i)
    {
        auto frame = draw(Mode::Scene, 1.0f, 1.32f, !(i & 1), false);
        flicker = std::max(flicker, std::fabs(std::log2(value(frame, 90) / cloud)));
    }
    const auto matched = ReadBuffer(history, size, D3D12_RESOURCE_STATE_COMMON);
    Check(matched[NR_RANGE_OFFSET/4] == u.frame && flicker < 0.012f && std::fabs(keptCloud - 1.32f) < .055f,
          "sky range: %s swinging foreground lamp, cloud step %.4f EV, natural NR light %.3fx", f.name, flicker, keptCloud);
    if (f.linear)
    {
        // Bright overcast sky over a dark street. Same input curve in both paths.
        // Only automatic range matching should offset the persistent sky loss.
        skyLevel = 0.95f;
        const auto manual = draw(Mode::Scene, 1.0f, 0.78f, false, true);
        auto* curve = MakeTexture(DXGI_FORMAT_R32_FLOAT, 4, 1, state);
        const float texels[] = { u.exposure, u.knobs.shoulder, 0.0f, u.exposure };
        std::vector<uint8_t> data(sizeof(texels));
        std::memcpy(data.data(), texels, sizeof(texels));
        Upload(curve, data, 4, state);
        Submit();
        skyCurve = { curve, DXGI_FORMAT_R32_FLOAT };
        const auto overcast = draw(Mode::Scene, 1.0f, 0.78f, false, true);
        const float input = value(s.bytes, 90);
        const float before = value(manual, 90) / input, after = value(overcast, 90) / input;
        float skyStep = 0.0f;
        for (int i = 0; i < 12; ++i)
        {
            const auto pulse = draw(Mode::Scene, 1.0f, (i & 1) ? 0.78f : 0.83f, !(i & 1), false);
            skyStep = std::max(skyStep, std::fabs(std::log2(value(pulse, 90) / (input * after))));
        }
        Check(before > .97f && after >= before && after <= 1.001f && skyStep < 0.012f &&
                  !std::memcmp(manual.data() + at(32, 8), overcast.data() + at(32, 8), f.bytes),
              "sky range: %s overcast %.3fx -> %.3fx, pulse %.4f EV, wall unchanged", f.name, before, after, skyStep);
        skyCurve = {};
        curve->Release();
        skyLevel = 0.32f;
    }
    rangeLamp = false;
    for (const auto mode : { Mode::Game, Mode::Scene })
    {
        const char* label = mode == Mode::Game ? "game" : "adaptive";
        const auto lit = draw(mode, 1.0f, 1.32f, true, true);
        const float natural = value(lit, 94) / value(s.bytes, 94);
        Check(std::fabs(natural - 1.32f) < 0.055f, "sky: %s %s steady NR illumination kept (%.3fx)", f.name, label, natural);
        const float dim = value(draw(mode, 1.0f, 0.8f, true, true), 90);
        const float up = value(draw(mode, 1.0f, 1.2f, true, false), 90);
        const float jump = std::fabs(std::log2(up / dim));
        const auto snap = draw(mode, 1.0f, 1.2f, true, true);
        const float resetGain = value(snap, 90) / value(s.bytes, 90);
        Check(jump < 0.06f && std::fabs(resetGain - 1.2f) < 0.05f,
              "sky: %s %s rapid step %.4f EV, cut takes new NR light %.3fx", f.name, label, jump, resetGain);
        const auto darkSky = draw(mode, 1.0f, 1.25f, true, true);
        skyLevel *= 0.5f;
        const auto flash = draw(mode, 1.0f, 1.25f, true, false);
        const float realChange = std::log2(value(darkSky, 90) / value(flash, 90));
        skyLevel *= 2.0f;
        Check(std::fabs(realChange - 1.0f) < 0.06f,
              "sky: %s %s actual one-stop input change passes immediately (%.3f EV)", f.name, label, realChange);
    }
    // Two populations of sky pulse in opposite directions. A single exposure ratio cannot
    // remove that change. The simulated model also moves a cloud pattern by one pixel/frame.
    fineDetail = bands = true;
    float low[2] = { 100, 100 }, high[2] = {}, leastContrast = 10.0f;
    for (unsigned i = 0; i < 48; ++i)
    {
        cloudPhase = i & 1;
        cloudPulse = 0.25f * std::sin(float(i) * (3.14159265f / 8.0f));
        auto movingSky = draw(Mode::Scene, 1.0f, 1.28f, (i & 1) != 0, i == 0);
        if (i < 12)
            continue;
        for (int k = 0; k < 2; ++k)
        {
            const UINT x = k ? 98 : 78;
            const float v = value(movingSky, x + cloudPhase);
            low[k] = std::min(low[k], v);
            high[k] = std::max(high[k], v);
            leastContrast = std::min(leastContrast, value(movingSky, x + 1 - cloudPhase) / v);
        }
    }
    const float dimSwing = std::log2(high[0] / low[0]), brightSwing = std::log2(high[1] / low[1]);
    Check(dimSwing < 0.12f && brightSwing < 0.10f && leastContrast > 1.32f,
          "sky: %s opposing pulses 0.500/0.325 -> %.4f/%.4f EV, moving detail min %.3fx",
          f.name, dimSwing, brightSwing, leastContrast);
    fineDetail = bands = false;
    cloudPulse = 0.0f;
    cloudPhase = 0;
    draw(Mode::Scene, 1.0f, 0.85f, true, true);
    float steady = 0;
    for (int i = 0; i < 80; ++i)
        steady = value(draw(Mode::Scene, 1.0f, 1.35f, true, false), 90);
    Check(std::fabs(steady / value(s.bytes, 90) - 1.35f) < 0.06f,
          "sky: %s sustained lighting reaches %.3fx after 2 seconds", f.name, steady / value(s.bytes, 90));
    skyLevel = f.linear ? 16.0f : 1.0f;
    const auto saturated = draw(Mode::Scene, 1.0f, 0.70f, true, false);
    const float peak = value(saturated, 90) / value(s.bytes, 90);
    Check(peak > 0.96f && peak < 1.04f, "sky: %s saturated source peak stable (%.3fx)", f.name, peak);
    skyLevel = 0.32f;
    depth = {};
    const float fallback = skySwing(Mode::Game);
    Check(std::fabs(fallback) < 0.035f, "sky: %s Game light without depth %.4f EV", f.name, fallback);
    fineDetail = true;
    auto textured = draw(Mode::Game, 1.0f, 1.4f, true, true);
    const float contrast = value(textured, 91) / value(textured, 90);
    Check(contrast > 1.28f && contrast < 1.55f, "sky: %s Game light keeps added NR texture contrast %.3fx", f.name, contrast);
    fineDetail = false;
    skyPulse = false;
    const float gameShift = swing(Mode::Game, true);
    const float realShift = swing(Mode::Game, false);
    Check(gameShift < 0.05f && realShift > 0.44f && lamp,
          "sky: %s Game light rejects global NR shift %.4f EV, passes real input %.4f EV and lamp", f.name, gameShift, realShift);
    // A fixed 0.56 EV of NR modelling on a stone, plus a reversible 0.8 EV swing in
    // its contrast. Dark and bright faces change in opposite directions, leaving the
    // average almost unchanged. Measure added contrast relative to the game's two faces.
    rockBands = true;
    float retained = 0.0f, minRock = 100.0f, maxRock = -100.0f;
    for (int i = 0; i < 72; ++i)
    {
        rockEV = 0.28f + 0.20f * std::sin(float(i) * (3.14159265f / 8.0f));
        const auto out = draw(Mode::Game, 1.0f, 1.02f, (i & 1) != 0, i == 0);
        if (i < 24)
            continue;
        const float ratio = std::log2(value(out, 56) / value(s.bytes, 56)) -
                            std::log2(value(out, 40) / value(s.bytes, 40));
        minRock = std::min(minRock, ratio);
        maxRock = std::max(maxRock, ratio);
        retained += ratio / 48.0f;
    }
    Check(retained > 0.43f && retained < 0.59f && maxRock - minRock < 0.16f,
          "contrast: %s opposing rock faces, keep %.3f of 0.560 EV, pulse 0.800 -> %.3f EV",
          f.name, retained, maxRock - minRock);
    // The same surface under the new Adaptive path. Texture and steady contrast must
    // remain even when both sides flicker with opposing signs.
    retained = 0.0f;
    minRock = 100.0f;
    maxRock = -100.0f;
    for (int i = 0; i < 72; ++i)
    {
        rockEV = 0.28f + 0.20f * std::sin(float(i) * (3.14159265f / 8.0f));
        const auto out = draw(Mode::Scene, 1.0f, 1.02f, (i & 1) != 0, i == 0);
        if (i < 24)
            continue;
        const float ratio = std::log2(value(out, 56) / value(s.bytes, 56)) -
                            std::log2(value(out, 40) / value(s.bytes, 40));
        minRock = std::min(minRock, ratio);
        maxRock = std::max(maxRock, ratio);
        retained += ratio / 48.0f;
    }
    Check(std::fabs(retained - 0.56f) < 0.05f && maxRock - minRock < 0.16f,
          "regions: %s steady contrast %.3f of 0.560 EV, pulse 0.800 -> %.3f EV",
          f.name, retained, maxRock - minRock);
    // Legacy test reference with only fine detail.
    u.nrContrast = 0.0f;
    u.nrSky = false;
    rockEV = 0.28f;
    const auto old = draw(Mode::Game, 1.0f, 1.02f, true, false);
    const float left = value(old, 40) / value(s.bytes, 40), right = value(old, 56) / value(s.bytes, 56);
    Check(std::fabs(std::log2(right / left)) < 0.04f, "contrast: %s zero restores fine-only filtering", f.name);
    rockBands = false;
    skyPulse = true;
    depth = { z, DXGI_FORMAT_R32_FLOAT };
    Check(skySwing(Mode::Game) == 0.0f, "sky: %s original Game light fallback after live changes", f.name);

    // Combined HDR white-point change, tilt of the sky colour and a split inside the sky.
    // The NR gain should stay on the right, with grade exactly once, no change on the left.
    u.nrContrast = 90.0f;
    u.nrSky = true;
    u.whiteScale = 2.0f;
    u.exposure = 31.0f;
    u.grade.enabled = true;
    u.grade.waterSky = 0.32f;
    u.grade.warmth = -0.07f;
    u.grade.tint = 0.05f;
    u.grade.vibrance = -0.10f;
    u.grade.foliage = -0.06f;
    u.grade.firelight = 0.08f;
    u.splitX = 85;
    const auto fullGrade = draw(Mode::Off, 1.0f, 1.3f, false, true);
    const auto retainedGrade = draw(Mode::Scene, 1.0f, 1.3f, false, true);
    const auto actual = Decode(f, retainedGrade.data() + at(98, 8));
    const auto expected = Decode(f, fullGrade.data() + at(98, 8));
    const float difference = std::max({ std::fabs(actual.r - expected.r), std::fabs(actual.g - expected.g),
                                        std::fabs(actual.b - expected.b) });
    Check(!std::memcmp(retainedGrade.data() + at(0, 8), s.bytes.data() + at(0, 8), 83 * f.bytes) &&
              difference < WhiteOf(u) * 0.012f && actual.a == expected.a,
          "sky: %s retains graded NR lighting with split, RGB error / white %.5f", f.name, difference / WhiteOf(u));
    // Lose the sky for one frame. Its first reappearance should not inherit the correction
    // from an earlier view, even without an explicit camera reset.
    draw(Mode::Scene, 1.0f, 0.9f, true, false);
    depth = {};
    draw(Mode::Scene, 1.0f, 0.9f, true, false);
    depth = { z, DXGI_FORMAT_R32_FLOAT };
    const auto returned = draw(Mode::Scene, 1.0f, 1.3f, false, false);
    Check(!std::memcmp(returned.data() + at(98, 8), retainedGrade.data() + at(98, 8), f.bytes),
          "sky: %s reacquisition discards earlier exposure", f.name);
    z->Release();
    mv->Release();
    history->Release();
    Drop(s);
}

// A stable wall with different NR illumination on each side. Symmetric, opposite pulses
// leave the global histogram almost stationary. Compare against actual unfiltered NR+ pixels.
void TestRegionalLighting(const Format& f)
{
    using ref::F3;
    Setup u;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Scene;
    u.linear = f.linear;
    u.useExposure = f.linear;
    u.whiteScale = 2.0f;
    u.exposure = 24.0f;
    constexpr UINT w = 512, h = 64;
    constexpr float pi = 3.14159265f;
    const float value = f.linear ? WhiteOf(u) * 0.028f : ref::SrgbEncode1(0.085f);
    Scene s = MakeSceneOf(f, w, h, 4, [&](UINT, UINT) { return Pixel { value, value, value, 0.75f }; });
    const auto proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
    constexpr UINT64 size = NR_STABILITY_BYTES;
    auto* history = MakeBuffer(size, D3D12_HEAP_TYPE_DEFAULT);
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto* depth = MakeTexture(DXGI_FORMAT_R32_FLOAT, w / 2, h / 2, srv);
    auto* motion = MakeTexture(DXGI_FORMAT_R32G32_FLOAT, w / 2, h / 2, srv);
    auto guides = [&](float movement, float z) {
        std::vector<uint8_t> depths(w * h), flow(2 * w * h);
        const float vector = movement / float(w);
        for (UINT i = 0; i < w * h / 4; ++i)
        {
            std::memcpy(depths.data() + 4 * i, &z, 4);
            std::memcpy(flow.data() + 8 * i, &vector, 4);
        }
        Upload(depth, depths, 4, srv);
        Upload(motion, flow, 8, srv);
        Submit();
    };
    guides(0, 0.5f);
    bool pan = false;
    float dt = 0.025f;
    auto draw = [&](float pulse, bool restart, bool active = true, float phase = 0.0f) {
        ++u.frame;
        auto model = proxy;
        for (UINT x = 0; x < w; ++x)
        {
            const float stationary = x < 160 ? 0.46f + pulse : x >= 352 ? -0.39f - pulse : 0.12f;
            const float moving = 0.55f * std::sin(2.0f * pi * (x + phase) / float(w));
            const float ev = (pan ? moving + pulse : stationary) + ((x & 1) ? 0.11f : -0.11f);
            const F3 colour = ref::SrgbDecode(Rgb(proxy[x])) * std::exp2(ev);
            const Pixel p = WithAlpha(ref::SrgbEncode(colour), 1);
            for (UINT y = 0; y < h; ++y)
                model[x + y * w] = p;
        }
        const auto data = Encode(model);
        if (!active)
            return RunComposite(s, u, data);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, data, 8, srv);
        Barrier(s.proxy, uav, srv);
        Barrier(history, D3D12_RESOURCE_STATE_COMMON, uav);
        const unsigned table = Table({ depth, DXGI_FORMAT_R32_FLOAT }, { s.model, kHalf.dxgi },
                                     { s.proxy, kHalf.dxgi }, ExposureView(s, u), OutputView(s), history, size,
                                     { motion, DXGI_FORMAT_R32G32_FLOAT });
        NrConstants c = Constants(s, u, NR_STATS_STABILIZE);
        c.flags |= NR_FLAG_STABILIZE | NR_FLAG_STABLE_SCENE | NR_FLAG_STABLE_DEPTH |
                   NR_FLAG_STABLE_MOTION | NR_FLAG_DEPTH_INVERTED;
        c.guideWidth = c.outWidth = w / 2;
        c.guideHeight = c.outHeight = h / 2;
        c.stepX = c.stepY = 1.0f;
        c.seconds = restart ? 0.0f : dt;
        DispatchLighting(s, history, table, c);
        Barrier(history, uav, D3D12_RESOURCE_STATE_COMMON);
        Barrier(s.proxy, srv, uav);
        return Read(s.output, f.bytes, uav);
    };
    const auto ev = [&](const std::vector<uint8_t>& data, UINT x) {
        const auto index = (size_t(s.baseY + 27) * s.textureWidth + x + s.baseX) * f.bytes;
        const float code = Decode(f, data.data() + index).r;
        return std::log2(f.linear ? code : ref::SrgbDecode1(code));
    };
    const auto reference = draw(0, true, false);
    auto stable = draw(0, true);
    for (int i = 0; i < 5; ++i)
        stable = draw(0, false);
    Check(stable == reference && ev(stable, 64) - ev(stable, 448) > 0.80f,
          "regions: %s static 0.85 EV lighting gradient and fine detail bit-exact", f.name);
    float lo = 10, hi = -10, lo2 = 10, hi2 = -10, average = 0, center = 0, detail = 0;
    for (int i = 0; i < 80; ++i)
    {
        const auto out = draw(0.30f * std::sin(i * pi / 8), i == 0);
        if (i < 32)
            continue;
        const float a = ev(out, 64) - ev(reference, 64), b = ev(out, 448) - ev(reference, 448);
        lo = std::min(lo, a);
        hi = std::max(hi, a);
        lo2 = std::min(lo2, b);
        hi2 = std::max(hi2, b);
        average += (ev(out, 64) - ev(out, 448)) / 48;
        center = std::max(center, std::fabs(ev(out, 256) - ev(reference, 256)));
        detail = std::max(detail, std::fabs(ev(out, 65) - ev(out, 64) - 0.22f));
    }
    Check(hi - lo < 0.12f && hi2 - lo2 < 0.12f && std::fabs(average - 0.85f) < 0.05f &&
              center < 0.035f && detail < 0.055f,
          "regions: %s opposite 0.600 EV -> %.4f/%.4f, steady %.4f of 0.850, center %.4f, texture error %.4f EV",
          f.name, hi - lo, hi2 - lo2, average, center, detail);
    draw(0.30f, false);
    const auto stats = ReadBuffer(history, size, D3D12_RESOURCE_STATE_COMMON);
    const auto* diag = stats.data() + NR_REGION_DIAG / 4;
    Check(diag[-1] == u.frame && diag[0] == 8 && diag[1] == 8 && diag[2] >= 4 && diag[3] > 512,
          "regions: %s tagged diagnostics, valid %u tracked %u active %u peak %.3f EV",
          f.name, diag[0], diag[1], diag[2], double(diag[3]) / 4096.0);
    guides(0, 0.10f);
    Check(draw(0, false) == reference, "regions: %s disocclusion rejects the old wall", f.name);
    draw(0.45f, false);
    u.frame += 3;
    Check(draw(0, false) == reference, "regions: %s skipped frame discards bank", f.name);
    draw(-0.45f, false);
    Check(draw(0, true) == reference, "regions: %s explicit cut restarts on current lighting", f.name);
    const auto transient = draw(0.45f, false);
    const float impulse = std::fabs(ev(transient, 64) - ev(reference, 64));
    for (int i = 0; i < 12; ++i)
        stable = draw(0.45f, false);
    const float held = ev(stable, 64) - ev(reference, 64);
    Check(impulse < 0.10f && std::fabs(held - 0.45f) < 0.045f,
          "regions: %s 0.45 EV step, first frame %.4f EV, held 325 ms %.4f EV", f.name, impulse, held);
    float ramp = 0;
    for (int i = 0; i < 32; ++i)
    {
        const float rise = 0.006f * i;
        const auto out = draw(rise, !i);
        ramp = std::max(ramp, std::fabs(ev(out, 64) - ev(reference, 64) - rise));
    }
    Check(ramp < 0.045f, "regions: %s slow lighting ramp max error %.4f EV", f.name, ramp);
    pan = true;
    guides(8.0f, 0.1f);
    float worst = 0;
    for (int i = 0; i < 24; ++i)
    {
        const auto moved = draw(0, !i, true, i * 8.0f);
        for (UINT x = 96; x < w - 96; x += 16)
        {
            const float delta = ev(moved, x) - ev(reference, 256) + 0.12f;
            const float expected = 0.55f * std::sin(2.0f * pi * (x + i * 8.0f) / float(w));
            worst = std::max(worst, std::fabs(delta - expected));
        }
    }
    Check(worst < 0.065f, "regions: %s camera pan, worst error %.4f EV", f.name, worst);
    float combined = 0.0f;
    for (int i = 0; i < 48; ++i)
    {
        const auto out = draw(0.30f * std::sin(i * pi / 8), !i, true, i * 8.0f);
        if (i < 16)
            continue;
        const float delta = ev(out, 160) - ev(reference, 256) + 0.12f;
        const float expected = 0.55f * std::sin(2.0f * pi * (160 + i * 8.0f) / float(w));
        combined = std::max(combined, std::fabs(delta - expected));
    }
    Check(combined < 0.11f, "regions: %s pan plus +/-0.30 EV oscillation, max error %.4f EV",
          f.name, combined);
    motion->Release();
    depth->Release();
    history->Release();
    Drop(s);
}

// Recreate the low midtones and 3:2 output-to-guidance ratio of a dawn scene. The game
// light moves in the foreground. The sky, two overlapping distance layers and the ground
// have known independent NR gains. Read the actual composited HDR pixels, not meter state.
void TestDawn()
{
    constexpr UINT w = 288, h = 144, gw = 192, gh = 96;
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr UINT64 bytes = NR_STABILITY_BYTES;
    Setup u;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Scene;
    u.whiteScale = 2.0f;
    u.useExposure = true;
    u.exposure = 24.0f;
    Scene s = MakeSceneOf(kHalf, w, h, 4, [](UINT, UINT) { return Pixel{0, 0, 0, 0.75f}; });
    auto* history = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    auto* z = MakeTexture(DXGI_FORMAT_R32_FLOAT, gw + 4, gh + 2, srv);
    auto* mv = MakeTexture(DXGI_FORMAT_R32G32_FLOAT, gw + 4, gh + 2, srv);
    std::vector<uint8_t> db((gw + 4) * (gh + 2) * 4), mb((gw + 4) * (gh + 2) * 8);
    std::vector<uint8_t> model(w * h * 8);
    const auto offset = [&](UINT x, UINT y) { return (size_t(s.baseY + y) * s.textureWidth + x + s.baseX) * 8; };
    // Sky, a thin far ridge with gaps between trees, vegetation, and foreground.
    UINT phase = 0;
    bool pan = false;
    auto layer = [&](UINT x, UINT y) -> UINT {
        x += phase;
        if (y < 16) return 0;
        if (y >= 62) return 3;
        if (y < 28 || (y < 52 && (x % 16) >= 10)) return 1;
        return 2;
    };
    bool reversed = true, hasMotion = true;
    unsigned depthMode = 0;
    bool ambiguous = false;
    auto guides = [&]() {
        const float depths[] = {0.0f, 0.00016f, 0.0035f, 0.085f};
        for (UINT y = 0; y < gh; ++y)
            for (UINT x = 0; x < gw; ++x)
            {
                const float d = depths[layer(x, y)];
                const float vx = pan ? 1.0f / float(gw) : 0.0f;
                std::memcpy(mb.data() + (size_t(y + 1) * (gw + 4) + x + 2) * 8, &vx, 4);
                // Negative view-space distances are legal. Put the foreground exactly
                // at 1, which must never be taken for a cleared forward-Z sky.
                const float viewZ[] = { -65536.0f, -4096.0f, -38.0f, 1.0f };
                const float v = ambiguous ? 0.5f : depthMode == NR_FLAG_LINEAR_DEPTH ? viewZ[layer(x, y)] :
                                reversed ? d : 1.0f - d;
                std::memcpy(db.data() + (size_t(y + 1) * (gw + 4) + x + 2) * 4, &v, 4);
            }
        Upload(z, db, 4, srv);
        Upload(mv, mb, 8, srv);
        Submit();
    };
    guides();
    const float mainGain[] = {0.22f, 0.38f, -0.27f, 0.13f};
    bool hasDepth = true, unchanged = false;
    float dt = 1.0f / 38.0f;
    auto draw = [&](float lamp, float pulse, float white, bool restart) {
        ++u.frame;
        u.exposure = 24.0f * std::exp2(white);
        uint8_t sourceCodes[4][2][8], outputCodes[4][2][8];
        for (unsigned k = 0; k < 4; ++k)
            for (unsigned tex = 0; tex < 2; ++tex)
            {
                const float level = k == 0 ? -2.0f : -7.45f + (tex ? 0.11f : -0.11f) + (k == 3 ? lamp : 0.0f);
                const float v = (2.0f / 24.0f) * std::exp2(level);
                Encode(kHalf, {v, v, v, 0.75f}, sourceCodes[k][tex]);
                const float add = k == 1 ? pulse : k == 2 ? -pulse : 0.0f;
                const float gain = unchanged ? 0.0f : mainGain[k] + add;
                const float m = ref::SrgbEncode1(v * std::exp2(gain) / WhiteOf(u));
                Encode(kHalf, {m, m, m, 1}, outputCodes[k][tex]);
            }
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
            {
                const auto k = layer((2*x + 1) * gw / (2*w), (2*y + 1) * gh / (2*h));
                std::memcpy(s.bytes.data() + offset(x, y), sourceCodes[k][x & 1], 8);
                std::memcpy(model.data() + (size_t(y) * w + x) * 8, outputCodes[k][x & 1], 8);
            }
        if (unchanged)
            model = EncodeAndReadProxy(s, u);
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, model, 8, srv);
        Barrier(s.proxy, uav, srv);
        Barrier(history, D3D12_RESOURCE_STATE_COMMON, uav);
        const View depth = hasDepth ? View{z, DXGI_FORMAT_R32_FLOAT} : View{};
        const unsigned table = Table(depth, {s.model, kHalf.dxgi}, {s.proxy, kHalf.dxgi}, ExposureView(s, u),
                                     OutputView(s), history, bytes, hasMotion ? View{mv, DXGI_FORMAT_R32G32_FLOAT} : View{});
        auto c = Constants(s, u, NR_STATS_STABILIZE);
        c.flags |= NR_FLAG_STABILIZE | NR_FLAG_STABLE_SCENE | depthMode;
        if (depthMode) c.flags &= ~NR_FLAG_NR_SKY;
        if (hasMotion) c.flags |= NR_FLAG_STABLE_MOTION;
        if (hasDepth) c.flags |= NR_FLAG_STABLE_DEPTH;
        if (reversed && !depthMode) c.flags |= NR_FLAG_DEPTH_INVERTED;
        c.guideWidth = c.outWidth = gw;
        c.guideHeight = c.outHeight = gh;
        c.motionBaseX = c.depthBaseX = 2;
        c.motionBaseY = c.depthBaseY = 1;
        c.stepX = 1;
        c.stepY = -1;
        c.seconds = restart ? 0.0f : dt;
        DispatchLighting(s, history, table, c);
        Barrier(history, uav, D3D12_RESOURCE_STATE_COMMON);
        Barrier(s.proxy, srv, uav);
        return Read(s.output, 8, uav);
    };
    const UINT xs[] = {100, 100, 100, 100, 114, 101}, ys[] = {8, 34, 60, 120, 60, 60};
    const auto gain = [&](const std::vector<uint8_t>& pixels, UINT i) {
        const auto n = offset(xs[i], ys[i]);
        return std::log2(Decode(kHalf, pixels.data() + n).r / Decode(kHalf, s.bytes.data() + n).r);
    };
    unchanged = true;
    draw(0, 0, 0, true);
    const auto identity = draw(0.85f, 0, 0, false);
    Check(identity == s.bytes, "dawn: identity NR with lamp, remote shift %.4f EV", gain(identity, 1));
    unchanged = false;
    auto run = [&](const char* name, float lampEV, float pulseEV, float whiteEV) {
        float maximum[6] = {}, mean[6] = {};
        float textureError = 0.0f;
        for (int i = 0; i < 64; ++i)
        {
            const float wave = std::sin(6.283185307f * i / 16.0f);
            const auto out = draw(lampEV * wave, pulseEV * wave, whiteEV * wave, i == 0);
            if (i < 16) continue;
            for (UINT j = 0; j < 6; ++j)
            {
                const float d = gain(out, j);
                maximum[j] = std::max(maximum[j], std::fabs(d - mainGain[j == 4 ? 1 : j == 5 ? 2 : j]));
                mean[j] += d / 48.0f;
            }
            textureError = std::max(textureError, std::fabs(gain(out, 2) - gain(out, 5)));
        }
        const float limit = pulseEV > 0 ? 0.082f : 0.018f;
        Check(maximum[1] < limit && maximum[2] < limit && maximum[4] < limit && maximum[0] < 0.018f &&
                  maximum[3] < 0.035f && textureError < 0.02f,
              "dawn: %s peak errors sky %.4f, ridge %.4f, trees %.4f, ground %.4f, gaps %.4f, detail %.4f EV",
              name, maximum[0], maximum[1], maximum[2], maximum[3], maximum[4], textureError);
        Check(std::fabs(mean[1] - 0.38f) < 0.03f && std::fabs(mean[2] + 0.27f) < 0.03f,
              "dawn: %s retained %.4f / %.4f EV of steady +0.38 / -0.27 EV", name, mean[1], mean[2]);
    };
    run("lamp only", 0.75f, 0, 0);
    run("white point", 0, 0, 0.20f);
    run("opposing depths", 0, 0.22f, 0);
    run("dawn combined", 0.75f, 0.22f, 0.16f);
    const auto stats = ReadBuffer(history, bytes, D3D12_RESOURCE_STATE_COMMON);
    const auto* cells = stats.data() + NR_REGION_DIAG / 4;
    const auto* layers = stats.data() + NR_LAYER_DIAG / 4;
    Check(cells[0] > 0 && layers[0] > cells[0] && layers[1] >= layers[2] && layers[1] <= layers[0] &&
              layers[2] >= 2 && layers[3] > 0 && layers[3] <= cells[0],
          "dawn: %u cells, %u valid / %u tracked / %u active bands, %u mixed cells",
          cells[0], layers[0], layers[1], layers[2], layers[3]);

    // One guide texel per frame. Include the half-texel ties at a 3:2 resolution ratio
    // and check every crossing of a branch silhouette, not only the centres of the gaps.
    pan = true;
    float edgeError = 0, interiorError = 0;
    unsigned edges = 0;
    for (UINT i = 0; i < 64; ++i)
    {
        phase = i % 16;
        guides();
        const float wave = std::sin(6.283185307f * i / 16.0f);
        const auto out = draw(0.75f * wave, 0.22f * wave, 0.16f * wave, i == 0);
        if (i < 16) continue;
        auto surface = [&](UINT x) { return layer((2*x + 1) * gw / (2*w), 40); };
        for (UINT x = 32; x < w - 32; ++x)
        {
            const auto n = offset(x, 60);
            const float ev = std::log2(Decode(kHalf, out.data() + n).r / Decode(kHalf, s.bytes.data() + n).r);
            const float error = std::fabs(ev - mainGain[surface(x)]);
            if (surface(x) != surface(x-1) || surface(x) != surface(x+1))
            {
                edgeError = std::max(edgeError, error);
                ++edges;
            }
            else
                interiorError = std::max(interiorError, error);
        }
    }
    Check(edges > 1000 && edgeError < 0.082f && interiorError < 0.082f,
          "dawn: moving foliage over ridge, %u edge samples, edge error %.4f, interior %.4f EV",
          edges, edgeError, interiorError);
    phase = 0;
    pan = false;
    reversed = false;
    guides();
    run("standard depth", 0.50f, 0.22f, 0.12f);
    hasDepth = false;
    run("no depth stable NR", 0.75f, 0, 0.16f);
    hasMotion = false;
    run("regions alone", 0.75f, 0, 0.16f);
    hasDepth = true;
    run("no motion scale", 0.50f, 0.22f, 0.12f);
    depthMode = NR_FLAG_LINEAR_DEPTH;
    guides();
    run("linear view depth", 0.75f, 0.22f, 0.16f);
    const auto hint = [&](UINT expected, bool restart) {
        const auto data = ReadBuffer(history, bytes, D3D12_RESOURCE_STATE_COMMON);
        return data[NR_DEPTH_HINT / 4] == expected && data[NR_DEPTH_HINT / 4 + 1] == u.frame &&
               (!restart || data[NR_LAYER_DIAG / 4 + 1] == 0);
    };
    Check(hint(0, false), "dawn: linear depth never elects a device endpoint");
    depthMode = NR_FLAG_RELATIVE_DEPTH;
    guides();
    run("unknown forward direction", 0.75f, 0.22f, 0.16f);
    Check(hint(1, false), "dawn: dense high end gets full layer resolution");
    reversed = true;
    guides();
    draw(0, 0, 0, false);
    Check(hint(2, true), "dawn: opposite depth distribution discards incompatible history without a game reset");
    run("unknown reverse direction", 0.75f, 0.22f, 0.16f);
    Check(hint(2, false), "dawn: dense low end gets full layer resolution");
    ambiguous = true;
    guides();
    draw(0, 0, 0, false);
    Check(hint(0, true), "dawn: an ambiguous distribution returns to symmetric layers without stale history");
    ambiguous = false;
    depthMode = 0;
    hasMotion = true;
    guides();
    run("recovered inputs", 0.75f, 0.22f, 0.16f);
    mv->Release();
    z->Release();
    history->Release();
    Drop(s);
}

// Exercise the last cell, both banks and vertical interpolation at the game's 4K output size.
// Alternating quadrants brighten and dim together while the central patch stays fixed.
void TestRegionalGrid()
{
    constexpr UINT w = 3840, h = 2160;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr UINT64 bytes = NR_STABILITY_BYTES;
    Setup u;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Scene;
    u.whiteScale = 1.0f;
    Scene s = MakeSceneOf(kHalf, w, h, 4, [](UINT, UINT) { return Pixel{ 0.03125f, 0.03125f, 0.03125f, 0.75f }; });
    auto* history = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    std::vector<uint8_t> model(size_t(w) * h * 8);
    auto render = [&](float flash, bool first) {
        ++u.frame;
        uint8_t levels[5][8];
        for (unsigned i = 0; i < 5; ++i)
        {
            const float fixed = 0.10f * (float(i) - 2.0f);
            const float swing = i == 4 ? 0.0f : (i == 0 || i == 3) ? flash : -flash;
            const float c = ref::SrgbEncode1(0.03125f * std::exp2(fixed + swing));
            Encode(kHalf, { c, c, c, 1.0f }, levels[i]);
        }
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
            {
                const bool center = x >= w * 3 / 8 && x < w * 5 / 8 && y >= h / 3 && y < h * 2 / 3;
                const UINT index = center ? 4 : (y >= h / 2 ? 2u : 0u) + (x >= w / 2 ? 1u : 0u);
                std::memcpy(model.data() + 8 * (size_t(y) * w + x), levels[index], 8);
            }
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, model, 8, srv);
        Barrier(s.proxy, uav, srv);
        Barrier(history, D3D12_RESOURCE_STATE_COMMON, uav);
        const auto table = Table({}, {s.model, kHalf.dxgi}, {s.proxy, kHalf.dxgi}, {}, OutputView(s), history, bytes);
        auto c = Constants(s, u, NR_STATS_STABILIZE);
        c.flags |= NR_FLAG_STABILIZE | NR_FLAG_STABLE_SCENE;
        c.seconds = first ? 0.0f : 1.0f / 60.0f;
        DispatchLighting(s, history, table, c);
        Barrier(history, uav, D3D12_RESOURCE_STATE_COMMON);
        Barrier(s.proxy, srv, uav);
        return Read(s.output, kHalf.bytes, uav);
    };
    const auto base = render(0, true);
    float worst = 0.0f, center = 0.0f;
    for (float delta : { 0.375f, -0.375f })
    {
        const auto out = render(delta, false);
        auto error = [&](UINT x, UINT y) {
            const auto offset = (size_t(y + s.baseY) * s.textureWidth + x + s.baseX) * kHalf.bytes;
            return std::fabs(std::log2(Decode(kHalf, out.data() + offset).r / Decode(kHalf, base.data() + offset).r));
        };
        for (UINT y : { 0u, h - 1 })
            for (UINT x : { 0u, w - 1 })
                worst = std::max(worst, error(x, y));
        center = std::max(center, error(w / 2, h / 2));
    }
    const auto data = ReadBuffer(history, bytes, D3D12_RESOURCE_STATE_COMMON);
    const auto* diag = data.data() + NR_REGION_DIAG / 4;
    Check(diag[0] == 240 && diag[1] == 240 && diag[2] >= 180 && diag[2] < 240 &&
              worst < 0.055f && center < 0.005f,
          "regions: 3840x2160 FP16, %u/240 tracked, +/-0.375 EV -> corner error %.4f, center %.4f EV",
          diag[1], worst, center);
    history->Release();
    Drop(s);
}

// Measure the amplitude of NR shading at several scales on a 3840-wide strip. Interleave
// high, medium and low spatial frequencies on the same surface while changing the common
// log gain by half a stop. Exclude neither tile edges nor the first/last column.
void TestGameContrast(const Format& f)
{
    using ref::F3;
    constexpr UINT w = 3840, h = 67;
    constexpr unsigned periods[] = { 8, 16, 32, 64, 128, 256 };
    constexpr size_t count = sizeof periods / sizeof periods[0];
    constexpr float amplitude = 0.12f;
    Setup u;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Game;
    u.linear = f.linear;
    u.useExposure = f.linear;
    u.whiteScale = 2.0f;
    u.exposure = 24.0f;
    const float v = f.linear ? WhiteOf(u) * 0.012f : ref::SrgbEncode1(0.09f);
    Scene s = MakeSceneOf(f, w, h, 4, [&](UINT, UINT) { return Pixel { v, v, v, 0.75f }; });
    const auto proxy = EncodeAndReadProxy(s, u);
    const auto original = DecodeAll(kHalf, proxy);
    const UINT64 size = NR_S_WORDS * 4;
    auto* history = MakeBuffer(size, D3D12_HEAP_TYPE_DEFAULT);
    auto tone = [&](unsigned x, unsigned i) {
        return std::sin(6.283185307179586 * (x + 0.5) / periods[i]);
    };
    auto render = [&](float setting, float commonEV, unsigned shift) {
        ++u.frame;
        u.nrContrast = setting;
        auto model = original;
        for (unsigned x = 0; x < w; ++x)
        {
            double ev = commonEV;
            for (unsigned i = 0; i < count; ++i)
                ev += amplitude * tone(x + shift, i);
            const F3 p = ref::SrgbDecode(Rgb(original[x]));
            const Pixel pixel = WithAlpha(ref::SrgbEncode(p * float(std::exp2(ev))), 1.0f);
            for (unsigned y = 0; y < h; ++y)
                model[y * w + x] = pixel;
        }
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, Encode(model), 8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(history, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const unsigned table = Table({}, { s.model, kHalf.dxgi }, { s.proxy, kHalf.dxgi }, ExposureView(s, u),
                                     OutputView(s), history, size);
        NrConstants c = Constants(s, u, NR_STATS_STABILIZE);
        c.flags |= NR_FLAG_STABILIZE;
        c.seconds = 0.0f;
        DispatchLighting(s, history, table, c);
        Barrier(history, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Barrier(s.proxy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const auto out = Read(s.output, f.bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        std::vector<double> result(w);
        const float base = f.linear ? s.Frame(0, 0).r : ref::SrgbDecode1(s.Frame(0, 0).r);
        for (unsigned x = 0; x < w; ++x)
        {
            const auto offset = (size_t(s.baseY + 30) * s.textureWidth + s.baseX + x) * f.bytes;
            const float code = Decode(f, out.data() + offset).r;
            result[x] = std::log2((f.linear ? code : ref::SrgbDecode1(code)) / base);
        }
        return result;
    };
    auto response = [&](const std::vector<double>& frame, unsigned i) {
        double sum = 0;
        for (unsigned x = 0; x < w; ++x)
            sum += frame[x] * tone(x, i);
        return sum * 2 / w / amplitude;
    };
    auto old = render(0, -0.25f, 0);
    auto mid = render(50, -0.25f, 0);
    auto normal = render(90, -0.25f, 0);
    auto high = render(100, -0.25f, 0);
    auto pulse = render(90, 0.25f, 0);
    auto pan = render(90, 0.25f, 13);
    for (unsigned i = 0; i < count; ++i)
    {
        const double a = response(old, i), b = response(mid, i), c = response(normal, i), d = response(high, i);
        Check(a < b && b < c && c < d && c > 0.77 && d > 0.84 && d < 1.10,
              "contrast: %s %3u px, 0/50/90/100 percent settings retain %.1f/%.1f/%.1f/%.1f percent",
              f.name, periods[i], a * 100, b * 100, c * 100, d * 100);
    }
    double flicker = 0.0, motion = 0.0;
    for (unsigned x = 0; x < w; ++x)
    {
        const double flash = pulse[x] - normal[x];
        const double move = pan[x] - normal[(x + 13) % w];
        flicker += flash * flash;
        motion += move * move;
    }
    flicker = std::sqrt(flicker / w);
    motion = std::sqrt(motion / w);
    Check(flicker < 0.031 && motion < 0.038,
          "contrast: %s 3840-wide RMS EV for 0.5 EV pulse %.5f, pulse+13px pan %.5f", f.name, flicker, motion);
    history->Release();
    Drop(s);
}

// Probing a scene must not affect the model or output. The measurement must
// precede protection so moving the slider cannot bias the next measurement.
// The native UI path uses t3 for the second pass and u2 for the pre-FG copy.
// A probe must use the production mix, skip even translucent UI and leave both
// full-size render targets byte-for-byte untouched.
// Both models work in the top left of larger textures. Opposite padding on
// the two P2 buffers makes a single unclamped reconstruction tap observable.
void TestSplitLayers(UINT mw, UINT mh)
{
    constexpr UINT w = 75, h = 43, stride = 104, rows = 64, edge = 37;
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const auto fmt = kHalf.dxgi;
    auto* first = MakeTexture(fmt, stride, rows, read);
    auto* resized = MakeTexture(fmt, stride, rows, write);
    auto* second = MakeTexture(fmt, stride, rows, read);
    auto* guide = MakeTexture(fmt, stride, rows, read);
    auto* bands = MakeTexture(fmt, stride, rows, write);
    std::vector<Pixel> scene(stride*rows, Pixel{1,1,1,1}), masks(stride*rows);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
        {
            const float v = x < edge ? .25f : .625f;
            scene[y*stride+x] = {v,v,v,1};
            // Share one fixture for depth (red) and opaque HUD (alpha).
            masks[y*stride+x] = {y >= 7 && y < 12 ? 1.f : .5f,0,0,x >= 22 && x < 30 ? 1.f : 0.f};
        }
    Upload(first, Encode(scene), 8, read);
    Upload(guide, Encode(masks), 8, read);
    Upload(resized, Encode(std::vector<Pixel>(stride*rows, Pixel{0,0,0,0})), 8, write);
    NrConstants c{};
    c.mode = NR_MODE_RESIZE_PASS;
    c.width = c.guideWidth = w;
    c.height = c.guideHeight = h;
    c.modelWidth = mw;
    c.modelHeight = mh;
    c.stepX = float(w)/mw;
    c.stepY = float(h)/mh;
    Dispatch(g.nr, Table({first,fmt},{},{},{},{resized,fmt}), c, Groups(mw,8), Groups(mh,8));
    auto pixels = DecodeAll(kHalf, Read(resized,8,write));
    bool footprint = true;
    for (UINT y = 0; y < rows; ++y)
        for (UINT x = 0; x < stride; ++x)
        {
            auto& p = pixels[y*stride+x];
            if (x >= mw || y >= mh)
            {
                footprint &= p.r == 0 && p.g == 0 && p.b == 0 && p.a == 0;
                p = {1,1,1,1};
                continue;
            }
            // Fraction to the right of the step for area / bilinear sampling.
            const float t = std::clamp(mw < w ? float(x)+1.f-edge/c.stepX : (float(x)+.5f)*c.stepX+.5f-edge, 0.f, 1.f);
            const float expected = ref::SrgbEncode1((1-t)*ref::SrgbDecode1(.25f) + t*ref::SrgbDecode1(.625f));
            footprint &= std::fabs(p.r-expected) < .001f && p.r == p.g && p.g == p.b && p.a == 1;
        }
    Check(footprint, "split P2 %ux%u: linear-light step and untouched padding", mw, mh);
    Barrier(resized, write, read);
    c.mode = NR_MODE_LAYERS;
    c.reserved = NR_SPLIT_GRID;
    c.flags = NR_FLAG_UI_NATIVE | NR_FLAG_STABLE_DEPTH;
    for (bool change : {false,true})
    {
        if (change)
            for (UINT y = 0; y < mh; ++y)
                for (UINT x = 0; x < mw; ++x)
                {
                    auto& p = pixels[y*stride+x];
                    p.r += .125f; p.g += .125f; p.b += .125f;
                }
        Upload(second, Encode(pixels), 8, read);
        const auto table = Table({guide,fmt},{first,fmt},{first,fmt},{second,fmt},{bands,fmt},
                                 nullptr,0,{},{resized,fmt},{guide,fmt});
        Dispatch(g.nr, table, c, Groups(w,8), Groups(h,8));
        const auto result = DecodeAll(kHalf, Read(bands,8,write));
        unsigned errors = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
            {
                const UINT i = y*stride+x;
                const bool blocked = masks[i].r == 1 || masks[i].a == 1;
                const Pixel p = result[i];
                const bool valid = (blocked || !change) ? p.r == 0 && p.g == 0 :
                                   std::isfinite(p.r) && std::fabs(p.g-.16f) < .001f;
                if (!valid || p.a != (blocked ? 0.f : 1.f)) ++errors;
            }
        Check(!errors, "split P2 %ux%u: %s, %u mismatches", mw, mh,
              change ? "light reaches surfaces only, excluding UI and sky" : "neutral is exact up to edges", errors);
    }
    for (auto* t : {first,resized,second,guide,bands}) t->Release();
}

#include "lens_test.inl"

#include "range_test.inl"

void TestRangeUI()
{
    constexpr UINT w = 256, h = 128, n = w * h;
    constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Scene s = MakeSceneOf(kHalf, w, h, 0, [](UINT, UINT) { return Pixel { 0.42f, 0.42f, 0.42f, 1 }; });
    Setup u;
    u.whiteScale = 1;
    u.knobs.shoulder = 0.70f;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Off;
    Reset(s, u);
    RecordEncode(s, u);
    Upload(s.model, Encode(std::vector<Pixel>(n, Pixel { 0.80f, 0.80f, 0.80f, 1 })), 8, srv);
    Barrier(s.proxy, uav, srv);
    auto* layer = MakeTexture(kHalf.dxgi, w, h, srv);
    auto* ok = MakeTexture(kHalf.dxgi, 1, 1, srv);
    auto* back = MakeTexture(kHalf.dxgi, w, h, srv);
    auto* mask = MakeTexture(kHalf.dxgi, w, h, srv);
    auto* ui = MakeTexture(kHalf.dxgi, w, h, uav);
    auto* companion = MakeTexture(kHalf.dxgi, w, h, uav);
    const auto sentinel = Encode(std::vector<Pixel>(n, Pixel { 0.12f, 0.40f, 0.10f, 1 }));
    std::vector<Pixel> coverage(n, Pixel { 0, 0, 0, 0 });
    for (unsigned i = 0; i < n; ++i)
        if (i % w < w / 2) coverage[i].a = 0.5f;
    Upload(layer, Encode(std::vector<Pixel>(n, Pixel { 0.08f, 0, 0, 0 })), 8, srv);
    Upload(ok, Encode(std::vector<Pixel>(1, Pixel { 1, 1, 1, 1 })), 8, srv);
    Upload(back, s.bytes, 8, srv);
    Upload(mask, Encode(coverage), 8, srv);
    // The model's UI input carries encoded backbuffer RGB even at zero coverage.
    const auto pack = Table({ back, kHalf.dxgi }, { mask, kHalf.dxgi }, {}, {}, { ui, kHalf.dxgi });
    Dispatch(g.nr, pack, Constants(s, u, NR_MODE_UI_PACK), Groups(w, 8), Groups(h, 8));
    Barrier(ui, uav, srv);
    Upload(companion, sentinel, 8, uav);
    constexpr UINT64 bytes = NR_STABILITY_BYTES + NR_RANGE_BYTES;
    auto* buf = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(buf, D3D12_RESOURCE_STATE_COMMON, uav);
    const unsigned table = Table({}, { s.model, kHalf.dxgi }, { s.proxy, kHalf.dxgi },
                                 { layer, kHalf.dxgi }, OutputView(s), buf, bytes,
                                 { ok, kHalf.dxgi }, { back, kHalf.dxgi }, { ui, kHalf.dxgi });
    WriteTextureUav(table + kSrvs + 2, { companion, kHalf.dxgi });
    auto c = Constants(s, u, NR_MODE_COMPOSITE);
    c.flags |= NR_FLAG_UI_NATIVE;
    c.reserved |= NR_COMBINE_LAYERS | NR_SHARE_SCENE;
    c.outWidth = 1250;
    c.outHeight = 75;
    const auto p = NrWhite::RangeProbe(c);
    const unsigned cols = NrRangeCols(w), rows = NrRangeRows(h);
    Dispatch(g.nr, table, p, Groups(2 * cols, 8), Groups(rows, 8));
    const auto data = ReadBuffer(buf, bytes, uav);
    const auto* taps = data.data() + (NR_STABILITY_BYTES + NR_RANGE_HEADER) / 4;
    unsigned valid = 0;
    for (unsigned i = 0; i < cols * rows * 2; ++i)
        valid += taps[2*i] != 0xffffffffu;
    float value;
    std::memcpy(&value, &taps[4*(cols-1)+1], sizeof(value));
    const float level = std::exp2(value);
    Check(valid == cols * rows && taps[0] == 0xffffffffu && level > 0.69f && level < 0.74f &&
          p.outWidth == c.outWidth && p.outHeight == c.outHeight,
          "range: translucent UI excluded, pass mix retained (%u, %.4f)", valid, double(level));
    Check(Read(companion, 8, uav) == sentinel && Read(s.output, 8, uav) == s.bytes,
          "range: no writes to native UI scene or frame generation copy");
    // One half-float residual on the UI copy must not become a bright
    // outline when only a tiny fraction of the scene remains visible.
    const float a[]={0.f,.5f,.875f,.9375f,.984375f,1.f};
    for (unsigned i=0;i<n;++i) coverage[i]={.796875f,.796875f,.796875f,a[i%6]};
    Upload(ui,Encode(coverage),8,srv);
    c.reserved=0;
    c.mode=NR_MODE_UNCOVER;
    Dispatch(g.nr,table,c,Groups(w,8),Groups(h,8));
    const auto restored=Read(s.output,8,uav);
    const auto proxyData=Read(s.proxy,8,srv);
    const float corrected=Decode(kHalf,Read(s.model,8,srv).data()).r;
    for (unsigned j=0;j<6;++j)
    {
        const float v=1-a[j];
        const float t=std::clamp((v-.02f)/.18f,0.f,1.f);
        const float expected=Decode(kHalf,proxyData.data()+8*j).r+
                             (corrected-.796875f)*t*t*(3-2*t)/std::max(v,.02f);
        const auto actual=Decode(kHalf,restored.data()+8*j);
        Check(std::abs(actual.r-expected)<.0006f,"native UI: bounded recovery at coverage %.5f",double(a[j]));
    }
    Upload(s.output,s.bytes,8,uav);
    c.mode=NR_MODE_COMPOSITE;
    Dispatch(g.nr,table,c,Groups(w,8),Groups(h,8));
    const auto mixed=Read(s.output,8,uav);
    Check(std::memcmp(mixed.data()+32,s.bytes.data()+32,16)==0,
          "native UI: near-opaque and fully covered pixels stay exact on the main pass");
    // Alternating one-pixel strokes have half coverage on the model grid.
    // The original R mask must still protect every covered display pixel.
    for (unsigned i=0; i<n; ++i) coverage[i]={float(i&1),0,0,0};
    Upload(mask,Encode(coverage),8,srv);
    Barrier(ui,srv,uav);
    c.flags |= NR_FLAG_UI_RED | NR_FLAG_SCALED;
    c.modelWidth=w/2; c.modelHeight=h/2;
    c.stepX=c.stepY=2.f;
    c.mode=NR_MODE_UI_PACK;
    Dispatch(g.nr,pack,c,Groups(w/2,8),Groups(h/2,8));
    Barrier(ui,uav,srv);
    auto packed=Read(ui,8,srv);
    auto ref=Decode(kHalf,packed.data());
    Check(ref.a==.5f && Decode(kHalf,packed.data()+8*((h/2-1)*w+w/2-1)).a==.5f,
          "scaled UI: subpixel coverage survives at both corners");
    auto* clean=MakeTexture(kHalf.dxgi,w,h,uav);
    float rgb=ref.r+.03125f;
    Upload(clean,Encode(std::vector<Pixel>(n,Pixel{rgb,rgb,rgb,1})),8,uav);
    auto recover=Table({},{},{s.proxy,kHalf.dxgi},{},{clean,kHalf.dxgi},nullptr,0,
                       {},{},{ui,kHalf.dxgi});
    c.mode=NR_MODE_UNCOVER;
    Dispatch(g.nr,recover,c,Groups(w,8),Groups(h,8));
    Barrier(clean,uav,srv);
    auto scene=Read(clean,8,srv);
    Check(std::abs(Decode(kHalf,scene.data()).r-Decode(kHalf,proxyData.data()).r-.0625f)<.001f &&
          std::abs(Decode(kHalf,scene.data()+8*(w/2)).r-rgb)<.001f,
          "scaled UI: in-place recovery confined to the active subrect");
    auto draw=Table({},{clean,kHalf.dxgi},{s.proxy,kHalf.dxgi},{layer,kHalf.dxgi},
                    OutputView(s),buf,bytes,{ok,kHalf.dxgi},{back,kHalf.dxgi},{mask,kHalf.dxgi});
    WriteTextureUav(draw+kSrvs+2,{companion,kHalf.dxgi});
    c.mode=NR_MODE_COMPOSITE;
    c.reserved=NR_SHARE_SCENE;
    c.outWidth=1000; c.outHeight=0;
    Upload(s.output,s.bytes,8,uav); // composite reads the original scene in place
    Dispatch(g.nr,draw,c,Groups(w,8),Groups(h,8));
    const auto single=Read(s.output,8,uav);
    c.reserved|=NR_COMBINE_LAYERS;
    Upload(s.output,s.bytes,8,uav); // composite reads the original scene in place
    Dispatch(g.nr,draw,c,Groups(w,8),Groups(h,8));
    const auto two=Read(s.output,8,uav);
    const auto shared=Read(companion,8,uav);
    unsigned errors=0;
    for (unsigned i=0;i<n;++i)
    {
        const auto offset=8*i;
        const auto* expected=(i&1) ? s.bytes.data() : two.data();
        if (std::memcmp(shared.data()+offset,expected+offset,8) ||
            ((i&1) ? std::memcmp(two.data()+offset,s.bytes.data()+offset,8)!=0 :
                Decode(kHalf,two.data()+offset).r<=Decode(kHalf,single.data()+offset).r)) ++errors;
    }
    Check(!errors,"scaled UI: P2 affects visible pixels, HUD and pre-FG scene stay separate (%u errors)",errors);
    // Keep the UI confirmation gate on real shader code. A small untagged
    // overlay, a widespread mismatch and an invalid alpha have different risks.
    auto* hudless=MakeTexture(kHalf.dxgi,w,h,srv);
    Upload(hudless,s.bytes,8,srv);
    auto inspect=Table({back,kHalf.dxgi},{mask,kHalf.dxgi},{hudless,kHalf.dxgi},{},{ok,kHalf.dxgi});
    c.mode=NR_MODE_UI_CHECK;
    Barrier(ok,srv,uav);
    auto gate=[&](unsigned rows, bool invalid=false) {
        std::vector<Pixel> colors(n,Pixel{.42f,.42f,.42f,1});
        for(unsigned i=0;i<rows*w;++i) colors[i].r=.78f;
        Upload(back,Encode(colors),8,srv);
        Upload(mask,Encode(std::vector<Pixel>(n,Pixel{invalid?2.f:0.f,0,0,0})),8,srv);
        Dispatch(g.nr,inspect,c,1,1);
        return Decode(kHalf,Read(ok,8,uav).data()).r;
    };
    const float base=gate(0),localPatch=gate(2),soft=gate(4),large=gate(8),invalid=gate(0,true);
    Check(base==1 && localPatch==1 && soft>0 && soft<1 && large==0 && invalid==0,
          "native UI: small reflection stays local, broad mismatch and invalid masks bypass (%.3f %.3f %.3f %.3f %.3f)",
          double(base),double(localPatch),double(soft),double(large),double(invalid));
    gate(0);
    Barrier(ok,uav,srv);
    // Read() recycled the previous command list's descriptor tables.
    draw=Table({},{clean,kHalf.dxgi},{s.proxy,kHalf.dxgi},{layer,kHalf.dxgi},
               OutputView(s),buf,bytes,{ok,kHalf.dxgi},{back,kHalf.dxgi},{mask,kHalf.dxgi});
    WriteTextureUav(draw+kSrvs+2,{companion,kHalf.dxgi});
    std::vector<Pixel> stepColors(n,Pixel{.42f,.42f,.42f,1});
    for(unsigned i=0;i<n;++i) stepColors[i].r+=.001f*(i%7);
    Upload(back,Encode(stepColors),8,srv);
    Upload(s.output,s.bytes,8,uav);
    c.mode=NR_MODE_COMPOSITE;
    c.reserved=NR_SHARE_SCENE;
    Dispatch(g.nr,draw,c,Groups(w,8),Groups(h,8));
    const auto ramp=Read(s.output,8,uav);
    const auto fgRamp=Read(companion,8,uav);
    float last=10.f;
    unsigned badRamp=0;
    for(unsigned j=0;j<7;++j)
    {
        const float delta=Decode(kHalf,ramp.data()+j*8).r-stepColors[j].r;
        const float sharedDelta=Decode(kHalf,fgRamp.data()+j*8).r-.42f;
        if (delta>last+.001f || std::abs(delta-sharedDelta)>.001f ||
            (j==0 && delta<.02f) || (j==3 && !(delta>.001f && delta<last-.001f)) ||
            (j==6 && std::abs(delta)>.001f)) ++badRamp;
        last=delta;
    }
    Check(!badRamp,"native UI: continuous local protection agrees with pre-FG (%u errors)",badRamp);
    hudless->Release();
    for (auto* resource : { layer, ok, back, mask, ui, companion, buf, clean }) resource->Release();
    Drop(s);
}

// Real shader, signed scRGB. Test full-colour and luminance-only regions
// with the same synthetic model gain, including the boundary between them.
void TestWideDisplay()
{
    Scene s=MakeSceneOf(kHalf,208,16,4,[](UINT x,UINT y){
        float v=(y&1) ? .72f:1.f;
        if (x<16) return Pixel{-.5f,.1f,.02f,.5f};       // negative Y
        if (x<32) return Pixel{-.15f,1.2f,.11f,.5f};    // flat
        if (x<48) return Pixel{-.8f*v,8*v,.5f*v,.5f};   // >406 nits
        if (x<80) return Pixel{-.17f*v,v,.04f*v,.5f};
        return Pixel{v,v*(.01f-.0005f*(x-80)),.08f*v,.5f};
    });
    Setup u;
    u.outputMode=OutputMode::PurePlus;
    u.whiteScale=203.f/80;
    u.transfer=NR_FLAG_LATE_SCRGB;
    auto proxyBytes=EncodeAndReadProxy(s,u);
    auto proxy=DecodeAll(kHalf,proxyBytes);
    CheckUntouched(s,RunComposite(s,u,proxyBytes),"wide: identity is bit-exact including signed values");
    auto ordinary=u;
    ordinary.transfer=0;
    Check(proxyBytes==EncodeAndReadProxy(s,ordinary),"wide: unchanged model proxy, including signed colours");
    bool clipped=true;
    for (UINT y=0;y<s.height;++y) for (UINT x=48;x<s.width;++x)
    {
        const auto& code=proxy[y*s.width+x];
        const auto c=ref::ProxyLinear(Rgb(code));
        auto a=s.Frame(x,y);
        a.r=std::max(a.r,0.f); a.g=std::max(a.g,0.f);
        clipped &= Finite(code) && code.r>=0 && code.g>=0 && code.b>=0 &&
            std::abs(ref::Dot(c,ref::kLuma)*WhiteOf(u)-Luma(a))<.0016f;
    }
    Check(clipped,"wide: gain reference is the model's actual input below shoulder");
    for(float gain:{.75f,1.2f})
    {
        const auto model=MakeModel(proxy,[gain](ref::F3 c,size_t){
            return ref::F3{c.r*gain,c.g*gain,c.b*gain};
        });
        const auto out=DecodeAll(kHalf,RunComposite(s,u,Encode(model)));
        bool bounded=true, retained=true;
        float largest=0;
        for (UINT y=0;y<s.height;++y)
        {
            float prior=0;
            for (UINT x=0;x<s.width;++x)
            {
                const auto& a=s.Frame(x,y);
                const auto& b=out[(y+s.baseY)*s.textureWidth+s.baseX+x];
                retained &= Finite(b) && a.a==b.a;
                if(x<48 && (a.r!=b.r || a.g!=b.g || a.b!=b.b))
                {
                    if(retained) Say("wide sample %u,%u: %.6f %.6f %.6f -> %.6f %.6f %.6f",x,y,a.r,a.g,a.b,b.r,b.g,b.b);
                    retained=false;
                }
                if(y==0 || y+1==s.height || x<48) continue;
                const float k=Luma(b)/Luma(a);
                if(x<80 || x>=152)
                    bounded &= (gain<1?k<.96f:k>1.04f) && k>=.75f && k<=1.25f &&
                               std::abs(b.r-a.r*k)<.002f && std::abs(b.g-a.g*k)<.002f &&
                               std::abs(b.b-a.b*k)<.002f;
                if(x>81) largest=std::max(largest,std::abs(k-prior));
                prior=k;
            }
        }
        Check(retained,"wide: preserve alpha, flat light, invalid input and HDR emitters");
        Check(bounded && largest<.015f,"wide: textured signed colours receive bounded gain %.2f, max step %.6f",
              gain,largest);
    }
    Drop(s);

    // Identical luminance ramp on either side of green=0. The previously
    // signed side skipped the range fit and could jump by much of the gain.
    Scene ramp=MakeSceneOf(kHalf,384,128,2,[](UINT x,UINT y){
        float v=.016f*std::exp2(y/20.f);
        float green=std::clamp((255.f-float(x))*.00025f,-.032f,.04f);
        return Pixel{v,v*green,.08f*v,.5f};
    });
    u.matchRange=true;
    const auto codes=DecodeAll(kHalf,EncodeAndReadProxy(ramp,u));
    CheckUntouched(ramp,RunComposite(ramp,u,Encode(codes)),
                   "wide: identity with MatchRange stays bit-exact including signed values");
    for(float gain:{.65f,1.32f})
    {
        const auto model=MakeModel(codes,[gain](ref::F3 c,size_t){
            return ref::F3{c.r*gain,c.g*gain,c.b*gain};
        });
        const auto matched=DecodeAll(kHalf,RunComposite(ramp,u,Encode(model)));
        float step=0, correction=0;
        for(UINT y=8;y<120;++y){
            auto ev=[&](UINT x){
                const auto& dst=matched[(y+ramp.baseY)*ramp.textureWidth+x+ramp.baseX];
                return std::log2(Luma(dst)/Luma(ramp.Frame(x,y)));
            };
            step=std::max(step,std::abs(ev(256)-ev(254)));
            correction=std::max(correction,std::abs(ev(254)-std::log2(gain)));
        }
        Check(correction>.06f && step<.01f,
              "wide: active range fit %.4f EV, largest step across green=0 %.6f EV",correction,step);

        // Isolated curve-crossing pixels (model == proxy) on both sides of green=0
        // must still receive the same active MatchRange gain.
        auto crossing=model;
        for (UINT y=0;y<ramp.height;++y)
        {
            crossing[size_t(y)*ramp.width+254]=codes[size_t(y)*ramp.width+254];
            crossing[size_t(y)*ramp.width+256]=codes[size_t(y)*ramp.width+256];
        }
        const auto crossed=DecodeAll(kHalf,RunComposite(ramp,u,Encode(crossing)));
        float isoStep=0, isoGain=0;
        for (UINT y=8;y<120;++y)
        {
            auto ev=[&](UINT x){
                const auto& dst=crossed[(y+ramp.baseY)*ramp.textureWidth+x+ramp.baseX];
                return std::log2(Luma(dst)/Luma(ramp.Frame(x,y)));
            };
            isoStep=std::max(isoStep,std::abs(ev(256)-ev(254)));
            isoGain=std::max(isoGain,std::abs(ev(256)));
        }
        Check(isoGain>.06f && isoStep<.01f,
              "wide: isolated unchanged pixel across green=0 gets range fit %.4f EV, step %.6f EV",
              isoGain,isoStep);
    }
    Drop(ramp);

    // At 4K (radius = 2), a 2-pixel alternating texture aliases at +/-2.
    // Checking 1-texel neighbours alongside the scaled radius keeps fine detail
    // while leaving flat wide-gamut patches bit-exact.
    Scene fine4k=MakeSceneOf(kHalf,32,2160,0,[](UINT x,UINT y){
        if (x<16) return Pixel{-.15f,1.2f,.11f,.5f};
        const float v=(y&1) ? .72f:1.f;
        return Pixel{-.17f*v,v,.04f*v,.5f};
    });
    u.matchRange=false;
    const auto proxy4k=DecodeAll(kHalf,EncodeAndReadProxy(fine4k,u));
    const auto model4k=MakeModel(proxy4k,[](ref::F3 c,size_t){
        return ref::F3{c.r*1.2f,c.g*1.2f,c.b*1.2f};
    });
    const auto out4k=DecodeAll(kHalf,RunComposite(fine4k,u,Encode(model4k)));
    bool flat4k=true, detail4k=true;
    for (UINT y=16;y<2144;y+=17)
    {
        for (UINT x=0;x<32;++x)
        {
            const auto& a=fine4k.Frame(x,y);
            const auto& b=out4k[size_t(y)*fine4k.textureWidth+x];
            if (x<16)
                flat4k &= a.r==b.r && a.g==b.g && a.b==b.b && a.a==b.a;
            else
            {
                const float k=Luma(b)/Luma(a);
                detail4k &= Finite(b) && k>1.04f && k<=1.25f &&
                            std::abs(b.r-a.r*k)<.002f && std::abs(b.g-a.g*k)<.002f &&
                            std::abs(b.b-a.b*k)<.002f;
            }
        }
    }
    Check(flat4k && detail4k,"wide: 4K 2px texture receives bounded detail while flat strip stays exact");
    Drop(fine4k);

    // GameLight on signed wide-gamut scRGB must use the nonnegative reference so a
    // uniform shift does not falsely darken textures, while local contrast survives.
    Scene gl=MakeSceneOf(kHalf,96,24,0,[](UINT x,UINT y){
        if (x<16) return Pixel{-.15f,1.2f,.11f,.5f};
        const float v=(y&1) ? .72f:1.f;
        return Pixel{1.1f*v,-.055f*v,.07f*v,.5f};
    });
    Setup gu=u;
    gu.stability=ExposureStability::Game;
    gu.nrContrast=0.0f;
    const auto glProxy=DecodeAll(kHalf,EncodeAndReadProxy(gl,gu));
    const auto glUniform=MakeModel(glProxy,[](ref::F3 c,size_t){
        return ref::F3{c.r*1.2f,c.g*1.2f,c.b*1.2f};
    });
    const auto glFlatOut=DecodeAll(kHalf,RunComposite(gl,gu,Encode(glUniform)));
    bool glNoDarken=true, glKeepFlat=true;
    for (UINT y=4;y<20;++y)
    {
        for (UINT x=0;x<96;++x)
        {
            const auto& a=gl.Frame(x,y);
            const auto& b=glFlatOut[size_t(y)*gl.textureWidth+x];
            if (x<16) glKeepFlat &= a.r==b.r && a.g==b.g && a.b==b.b;
            else if (x>=20 && x<92)
                glNoDarken &= Finite(b) && std::abs(Luma(b)/Luma(a)-1.f)<.015f;
        }
    }
    Check(glKeepFlat && glNoDarken,
          "wide: GameLight uniform shift does not falsely darken textured signed colours");
    const auto glLocal=MakeModel(glProxy,[&](ref::F3 c,size_t idx){
        const float k=(idx%gl.width)==48 ? 1.35f : 1.0f;
        return ref::F3{c.r*k,c.g*k,c.b*k};
    });
    const auto glDetailOut=DecodeAll(kHalf,RunComposite(gl,gu,Encode(glLocal)));
    bool glDetailOk=true;
    for (UINT y=4;y<20;++y)
    {
        const auto& a=gl.Frame(48,y);
        const auto& b=glDetailOut[size_t(y)*gl.textureWidth+48];
        const float k=Luma(b)/Luma(a);
        glDetailOk &= Finite(b) && k>1.04f && k<=1.25f &&
                      std::abs(b.r-a.r*k)<.002f && std::abs(b.g-a.g*k)<.002f &&
                      std::abs(b.b-a.b*k)<.002f;
    }
    Check(glDetailOk,"wide: GameLight local contrast applies bounded luminance detail on signed colours");
    Drop(gl);

    // Wide-gamut sunset sky crossing green=0 must fade smoothly out of SkyLighting
    // instead of snapping at green=0, while deep wide sky stays untouched.
    Scene skyRamp=MakeSceneOf(kHalf,128,16,0,[](UINT x,UINT){
        const float green=std::clamp((63.f-float(x))*.0008f,-.04f,.04f);
        return Pixel{1.0f,green,.08f,.5f};
    });
    constexpr auto srvState=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto* skyDepth=MakeTexture(DXGI_FORMAT_R32_FLOAT,128,16,srvState);
    std::vector<uint8_t> skyZ(128*16*4);
    for (size_t i=0;i<128*16;++i)
    {
        const float d=1.0f;
        std::memcpy(skyZ.data()+i*4,&d,4);
    }
    Upload(skyDepth,skyZ,4,srvState);
    constexpr UINT64 skyHistBytes=NR_STABILITY_BYTES+NR_RANGE_BYTES;
    auto* skyHist=MakeBuffer(skyHistBytes,D3D12_HEAP_TYPE_DEFAULT);
    Setup su=u;
    su.matchRange=false;
    su.nrSky=true;
    const auto skyProxy=DecodeAll(kHalf,EncodeAndReadProxy(skyRamp,su));
    const auto skyModel=MakeModel(skyProxy,[](ref::F3 c,size_t){
        return ref::F3{c.r*1.35f,c.g*1.35f,c.b*1.35f};
    });
    Reset(skyRamp,su);
    RecordEncode(skyRamp,su);
    Upload(skyRamp.model,Encode(skyModel),8,srvState);
    Barrier(skyRamp.proxy,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,srvState);
    Barrier(skyHist,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const unsigned skyTable=Table({skyDepth,DXGI_FORMAT_R32_FLOAT},{skyRamp.model,kHalf.dxgi},
                                  {skyRamp.proxy,kHalf.dxgi},ExposureView(skyRamp,su),
                                  OutputView(skyRamp),skyHist,skyHistBytes);
    NrConstants sc=Constants(skyRamp,su,NR_STATS_STABILIZE);
    sc.flags|=NR_FLAG_STABILIZE|NR_FLAG_STABLE_SCENE|NR_FLAG_STABLE_DEPTH;
    sc.guideWidth=128;
    sc.guideHeight=16;
    sc.seconds=0.0f;
    DispatchLighting(skyRamp,skyHist,skyTable,sc);
    Barrier(skyHist,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
    Barrier(skyRamp.proxy,srvState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto skyOut=DecodeAll(kHalf,Read(skyRamp.output,kHalf.bytes,D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    const auto skyEV=[&](UINT x){
        return std::log2(Luma(skyOut[8*skyRamp.textureWidth+x])/Luma(skyRamp.Frame(x,8)));
    };
    const float skyPos=skyEV(62);
    const float skyStep=std::abs(skyEV(64)-skyEV(62));
    const auto& deepIn=skyRamp.Frame(120,8);
    const auto& deepOut=skyOut[8*skyRamp.textureWidth+120];
    const bool deepExact=deepIn.r==deepOut.r && deepIn.g==deepOut.g && deepIn.b==deepOut.b;
    Check(skyPos>0.25f && skyStep<0.03f && deepExact,
          "wide: SkyLighting crosses green=0 smoothly (gain %.4f EV, step %.4f EV) and keeps deep wide sky exact",
          skyPos,skyStep);
    skyHist->Release();
    skyDepth->Release();
    Drop(skyRamp);
}

// A 1-pixel pattern exists only in the model. Neighbouring samples are deliberately much brighter.
// Compare against Pure NR itself, including all quantisation, then check a separate highlight ramp.
void TestPurePlus(const Format& f)
{
    using ref::F3;
    Scene s = MakeSceneOf(f, 64, 16, 4, [&](UINT x, UINT) {
        if (x >= 56)
            return Pixel { f.linear ? 1000.0f : 1.0f, 0.5f, 0.25f, 0.75f };
        if (x >= 53)
            return Pixel { f.linear ? 12.0f : 0.96f, 0.5f, 0.25f, 0.75f };
        return Pixel { 0.0f, 0.0f, 0.0f, 0.75f };
    });
    Setup u;
    u.linear = f.linear;
    u.whiteScale = f.linear ? 4.0f : 1.0f;
    u.useExposure = f.linear;
    u.exposure = 2.0f;
    u.knobs.shoulder = 0.65f;
    u.knobs.detail = 0.25f;
    u.knobs.maxGain = 0.0f;
    u.knobs.colour = 0.0f;
    u.castColour = 1.0f;
    const auto proxy = EncodeAndReadProxy(s, u);
    const auto model = MakeModel(DecodeAll(kHalf, proxy), [&](F3, size_t i) {
        const unsigned x = unsigned(i % s.width);
        if (x < 32)
        {
            const float v = (x ^ unsigned(i / s.width)) & 1 ? 0.18f : 0.22f;
            return F3 { v, v * 0.65f, v * 0.4f };
        }
        // A ramp at constant hue ends at the model's brightest value.
        const float peak = x >= 48 ? 1.0f : (f.linear ? 0.90f + 0.10f * (x - 32) / 15.0f
                                                      : 0.76f + 0.24f * (x - 32) / 15.0f);
        return F3 { peak, 0.50f * peak, 0.25f * peak };
    });
    auto bytes = Encode(model);
    Encode(kHalf, { NAN, 0.2f, 0.3f }, bytes.data() + 52 * kHalf.bytes);
    u.outputMode = OutputMode::PureNR;
    const auto direct = RunComposite(s, u, bytes);
    u.outputMode = OutputMode::PurePlus;
    CheckUntouched(s, RunComposite(s, u, proxy), "Pure NR+: identity even above white");
    Check(RunComposite(s, u, bytes) == direct, "range: %s bypass preserves all Pure NR peaks", f.name);
    u.matchRange = true;
    const auto safe = RunComposite(s, u, bytes);
    const auto at = [&](UINT x, UINT y) { return (size_t(s.baseY + y) * s.textureWidth + s.baseX + x) * f.bytes; };
    const auto read = [&](const auto& image, UINT x) {
        const F3 p = Rgb(Decode(f, image.data() + at(x, 0)));
        return f.linear ? p : ref::SrgbDecode(p);
    };
    bool exact = true;
    for (UINT y = 0; y < s.height; ++y)
        exact &= !std::memcmp(safe.data() + at(0, y), direct.data() + at(0, y), 32 * f.bytes);
    Check(exact && read(safe, 0).r > read(safe, 1).r && read(safe, 1).r > 0.0f,
          "Pure NR+: %s new 1-pixel detail over black matches Pure NR byte for byte", f.name);
    bool ramp = true;
    unsigned steps = 0;
    for (UINT x = 33; x <= 47; ++x)
    {
        const F3 c = read(safe, x);
        const float previous = read(safe, x - 1).r;
        steps += c.r > previous;
        ramp &= c.r >= previous && std::fabs(c.g / c.r - 0.50f) < 0.02f && std::fabs(c.b / c.r - 0.25f) < 0.02f;
    }
    const float hot = read(safe, 47).r;
    const float top = read(direct, 47).r / WhiteOf(u);
    // Too few nonblack samples for a global fit. Isolated peaks still
    // receive the local check, using the conservative fallback knee.
    const float knee = f.linear ? 1.50f : 0.80f;
    const float excess = top - knee;
    const float expected = knee + excess / (1.0f + excess / (0.20f * knee));
    Check(ramp && steps >= 8 && hot < read(direct, 47).r &&
              std::fabs(hot / WhiteOf(u) - expected) < (f.dxgi == kSmall.dxgi ? 0.025f : 0.01f),
          "range: %s smooth extreme ramp, colour ratios intact, %u steps, peak %g", f.name, steps, hot);
    const auto& peakReference = f.linear ? s.bytes : direct;
    Check(!std::memcmp(safe.data() + at(56, 0), peakReference.data() + at(56, 0), 8 * f.bytes) &&
              read(safe, 56).r == s.Frame(56, 0).r, "Pure NR+: %s existing bright peak retained", f.name);
    const float source = f.linear ? s.Frame(54, 0).r : ref::SrgbDecode1(s.Frame(54, 0).r);
    Check(read(safe, 54).r >= source && read(safe, 54).r <= read(direct, 54).r,
          "range: %s the local guard never lowers a new peak below its source", f.name);
    u.grade.hue = 24.0f;
    u.grade.warmth = 0.11f;
    u.grade.tint = -0.10f;
    u.grade.vibrance = 0.25f;
    const auto graded = RunComposite(s, u, bytes);
    bool luma = true;
    for (UINT x = 0; x < 32; ++x)
        luma &= std::fabs(Dot(read(graded, x) - read(safe, x), ref::kLuma)) < (f.linear ? 0.009f : 0.004f);
    Check(luma && std::fabs(read(graded, 0).g - read(safe, 0).g) > 0.01f &&
              Decode(f, graded.data() + at(0, 0)).a == s.Frame(0, 0).a,
          "Pure NR+: %s manual grade changes colour and keeps model detail, luma and alpha", f.name);
    Check(!std::memcmp(graded.data() + at(52, 0), s.bytes.data() + at(52, 0), f.bytes),
          "Pure NR+: %s invalid output falls back to original", f.name);
    u.grade.enabled = false;
    Check(RunComposite(s, u, bytes) == safe, "Pure NR+: %s disabling manual colour leaves protection on", f.name);
    u.grade.enabled = true;
    u.knobs.detail = 0.0f;
    CheckUntouched(s, RunComposite(s, u, bytes), "Pure NR+: zero strength");
    Drop(s);
}

// Test full-size output in a subrect. Include new detail over black, over-range lights and
// bad model values. The SDR reference is a direct byte conversion, independent of the composite.
void TestOutputModes(const Format& f)
{
    using ref::F3;
    Scene s = MakeSceneOf(f, 64, 16, 4, [&](UINT x, UINT) {
        if (x < 8)
            return Pixel { 0, 0, 0, 0.75f };
        if (f.linear && x >= 48)
            return Pixel { 1000, 300, 120, 0.75f };
        return Pixel { 0.10f, 0.15f, 0.20f, 0.75f };
    });
    Setup u;
    u.linear = f.linear;
    u.whiteScale = 4.0f;
    u.useExposure = f.linear;
    u.exposure = 2.0f;
    u.knobs.shoulder = 0.65f;
    u.knobs.maxGain = 0.25f;
    const auto proxyBytes = EncodeAndReadProxy(s, u);
    const auto proxy = DecodeAll(kHalf, proxyBytes);
    auto model = MakeModel(proxy, [](F3 p, size_t i) { return p * (i % 2 ? 0.1f : 6.0f); });
    const auto varied = Encode(model);
    const auto limited = RunComposite(s, u, varied);
    CheckComposite(s, u, proxy, model, limited, "original output with a narrow gain limit");
    u.outputMode = OutputMode::Unrestricted;
    const auto lifted = RunComposite(s, u, varied);
    Setup noLimit = u;
    noLimit.knobs.maxGain = 90.0f; // above any possible model change
    CheckComposite(s, noLimit, proxy, model, lifted, "unrestricted: both signs of gain");
    Check(lifted != limited, "unrestricted: %s removes MaxGainEV", f.name);
    u.knobs.detail = 0.0f;
    CheckUntouched(s, RunComposite(s, u, varied), "unrestricted: zero strength");

    u.outputMode = OutputMode::PureNR;
    u.knobs.detail = 0.35f;
    u.knobs.colour = 0.0f;
    u.castColour = 0.75f;
    u.grade.hue = 60.0f;
    u.grade.vibrance = -0.8f;
    CheckUntouched(s, RunComposite(s, u, proxyBytes), "Pure NR: identity and HDR headroom");
    const Pixel colours[] = {
        { 0.25f, 0.40f, 0.52f }, { 0.1f, 0.25f, 0.94f }, { 1.0f, 0.45f, 0.12f }, { 0.0f, 0.0f, 0.0f },
        { NAN, 0.8f, 0.3f }, { 0.3f, INFINITY, 0.2f }, { 1.0f, 0.85f, 0.05f }, { 0.04f, 0.12f, 0.03f }
    };
    for (size_t i = 0; i < model.size(); ++i)
        model[i] = Quantise(kHalf, colours[(i % s.width) / 8]);
    const auto bytes = Encode(model);
    const auto direct = RunComposite(s, u, bytes);
    auto exactBytes = s.bytes;
    CheckOutput(s, direct, [&](UINT tx, UINT ty, bool* exact) {
        *exact = true;
        const size_t index = size_t(ty) * s.textureWidth + tx;
        const Pixel original = s.texture[index];
        const UINT x = tx - s.baseX, y = ty - s.baseY;
        if (x >= s.width || y >= s.height)
            return original;
        const Pixel sample = model[size_t(y) * s.width + x];
        if (!Finite(sample))
            return original;
        *exact = false;
        F3 rgb = Rgb(sample);
        if (f.linear)
        {
            rgb = ref::SrgbDecode(rgb);
            const float m = ref::Max3(rgb);
            if (m == 1.0f)
            {
                // The second patch is brighter than the last reversible bin. A model peak of 1 must
                // preserve that light even when the proxy was rounded down to the previous half.
                const float last = ref::SrgbDecode1(HalfToFloat(0x3bff));
                rgb = rgb * (x >= 48 ? original.r : WhiteOf(u) * ref::ShoulderInverse(last, u.knobs.shoulder));
            }
            else
                rgb = rgb * (WhiteOf(u) * ref::InverseScale(m, u.knobs.shoulder));
        }
        const Pixel p = WithAlpha(rgb, original.a);
        if (!f.linear)
            Encode(f, p, exactBytes.data() + index * f.bytes);
        return Quantise(f, p);
    }, "Pure NR: raw RGB, HDR inverse, clipping, invalid pixels and alpha");
    if (!f.linear)
        Check(direct == exactBytes, "Pure NR: exact SDR conversion including black input");
    u.splitX = 12;
    const auto split = RunComposite(s, u, bytes);
    const auto at = [&](UINT x) { return (size_t(s.baseY + 4) * s.textureWidth + s.baseX + x) * f.bytes; };
    Check(!std::memcmp(split.data() + at(0), s.bytes.data() + at(0), 10 * f.bytes) &&
              Decode(f, split.data() + at(10)).g == 0 && Decode(f, split.data() + at(12)).g == WhiteOf(u) &&
              !std::memcmp(split.data() + at(14), direct.data() + at(14), (s.width - 14) * f.bytes),
          "Pure NR: %s split-screen and original side", f.name);
    u.splitX = 0;
    u.knobs.detail = 0.0f;
    CheckUntouched(s, RunComposite(s, u, bytes), "Pure NR: zero strength");
    Drop(s);

    TestPurePlus(f);
    TestColourCorrection(f, OutputMode::PurePlus);
    if (f.dxgi == kHalf.dxgi) TestRangeUI();
    TestExposureStability(f);
    TestRegionalLighting(f);
    if (f.dxgi == kHalf.dxgi)
        TestRegionalGrid();
    TestGameContrast(f);
}

void TestLinear(const Format& f, UINT border)
{
    if (!TypedLoad(f.dxgi))
    {
        Say("skip  %s: this GPU cannot load it through a UAV, so dxgi.dll stands down for it too", f.name);
        return;
    }
    TestOutputModes(f);
    TestColourCorrection(f);
    Scene s = MakeScene(f, 203, 117, border);
    Setup base;

    CheckEncode(s, base, "white point 2.5, Shoulder 0.70");
    Setup exposure = base;
    exposure.whiteScale = 5.0f;
    exposure.useExposure = true;
    exposure.exposure = 2.0f;
    CheckEncode(s, exposure, "pre-exposure 5 over an exposure texture of 2");
    Setup soft = base;
    soft.knobs.shoulder = 0.5f;
    soft.whiteScale = 0.8f;
    CheckEncode(s, soft, "white point 0.8, Shoulder 0.50");

    const std::vector<uint8_t> proxyBytes = EncodeAndReadProxy(s, base);
    const std::vector<Pixel> proxy = DecodeAll(kHalf, proxyBytes);
    CheckUntouched(s, RunComposite(s, base, proxyBytes), "the model returns its input");

    const std::vector<Pixel> brighter = MakeModel(proxy, [](ref::F3 p, size_t) { return p * std::exp2(0.5f); });
    const std::vector<uint8_t> brighterBytes = Encode(brighter);
    Setup off = base;
    off.knobs.detail = 0.0f;
    CheckUntouched(s, RunComposite(s, off, brighterBytes), "DetailStrength 0");

    std::vector<uint8_t> output = RunComposite(s, base, brighterBytes);
    CheckComposite(s, base, proxy, brighter, output, "model +0.5 EV");
    CheckRatio(s, proxy, output, 0.5f, "model +0.5 EV");

    const std::vector<Pixel> much = MakeModel(proxy, [](ref::F3 p, size_t) { return p * 8.0f; });
    output = RunComposite(s, base, Encode(much));
    CheckComposite(s, base, proxy, much, output, "model +3 EV, MaxGainEV 1");
    CheckRatio(s, proxy, output, 1.0f, "model +3 EV, MaxGainEV 1");

    // Some pixels a little brighter and warmer, every third left exactly as the model got it, the colour turned up;
    // then the same with the display's top 2 EV above the white point (HighlightColour 2).
    std::vector<Pixel> mixed =
        MakeModel(proxy, [](ref::F3 p, size_t) { return ref::F3 { p.r * 1.12f, p.g * 1.05f, p.b * 0.97f }; });
    for (size_t i = 0; i < mixed.size(); i += 3)
        mixed[i] = proxy[i];
    Setup strong = base;
    strong.knobs.colour = 1.5f;
    strong.knobs.detail = 1.3f;
    output = RunComposite(s, strong, Encode(mixed));
    CheckComposite(s, strong, proxy, mixed, output, "mixed model, ColourStrength 1.5, DetailStrength 1.3");
    CheckColourLight(s, strong, proxy, mixed, output, "mixed model");
    Setup display = strong;
    display.knobs.peak = 4.0f;
    output = RunComposite(s, display, Encode(mixed));
    CheckComposite(s, display, proxy, mixed, output, "mixed model, HighlightColour 2");
    CheckColourLight(s, display, proxy, mixed, output, "mixed model, HighlightColour 2");
    CheckClippedWhite(s, proxy);

    CheckStats(s, base, brighterBytes);
    Setup statsExposure = exposure;
    statsExposure.frame = 777;
    CheckStats(s, statsExposure, Encode(mixed));
    // Check the shipping histograms without the comparison-only grey fit.
    Setup production = base;
    production.outputMode = OutputMode::PurePlus;
    CheckStats(s, production, brighterBytes);
    statsExposure.outputMode = OutputMode::PurePlus;
    CheckStats(s, statsExposure, Encode(mixed));
    CheckMeter(s);
    CheckCast(s, base);
    CheckGreyPrior(s, base);
    CheckCastScenes(f);
    CheckDump(s, base, brighterBytes);
    CheckPreview(s, base);
    TestScaled(s, base, 140, 78); // about 0.69 of each side
    Drop(s);
}

void TestDisplayEncoded(const Format& f)
{
    if (!TypedLoad(f.dxgi))
    {
        Say("skip  %s: this GPU cannot load it through a UAV, so dxgi.dll stands down for it too", f.name);
        return;
    }
    TestOutputModes(f);
    TestColourCorrection(f);
    Scene s = MakeScene(f, 160, 90, 0);
    Setup base;
    base.linear = false;
    base.whiteScale = 1.0f;
    CheckEncode(s, base, "display-encoded: a copy");
    const std::vector<uint8_t> proxyBytes = EncodeAndReadProxy(s, base);
    const std::vector<Pixel> proxy = DecodeAll(kHalf, proxyBytes);
    CheckUntouched(s, RunComposite(s, base, proxyBytes), "the model returns its input");
    const std::vector<Pixel> brighter = MakeModel(proxy, [](ref::F3 p, size_t) { return p * std::exp2(0.5f); });
    Setup off = base;
    off.knobs.detail = 0.0f;
    CheckUntouched(s, RunComposite(s, off, Encode(brighter)), "DetailStrength 0");
    CheckComposite(s, base, proxy, brighter, RunComposite(s, base, Encode(brighter)), "model +0.5 EV");
    CheckCastScenes(f);
    TestScaled(s, base, 107, 61); // about 0.67 of each side
    Drop(s);
}

// ---------------------------------------------------------------------------------------------------------------
// What the game's depth adds (DilateMotion, the sky sliders, Show sky). The passes read the game's depth through a view
// of its depth plane alone; whether such a view reads a depth-stencil texture made with a fully typed format (The Last
// of Us Part II's) the documentation does not settle, so every depth format dxgi.dll reads is tried here, drawn the
// way a game draws depth: as a depth-stencil texture.

struct DepthCase
{
    const char* name;
    DXGI_FORMAT resource; // the texture, as the game made it
    DXGI_FORMAT target;   // its depth-stencil view, to draw the pattern with
    DXGI_FORMAT view;     // what the passes read it as (nr_dx12.cpp, DepthView)
    bool stencil;
};

const DepthCase kDepthCases[] = {
    { "R32G8X24_TYPELESS (The Witcher 3)", DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
      DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, true },
    { "D32_FLOAT_S8X24_UINT (The Last of Us Part II)", DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
      DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, true },
    { "R32_TYPELESS", DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, false },
    { "D32_FLOAT", DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, false },
    { "R24G8_TYPELESS", DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
      true },
    { "D24_UNORM_S8_UINT", DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT,
      DXGI_FORMAT_R24_UNORM_X8_TYPELESS, true },
    { "R16_TYPELESS", DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, false },
    { "D16_UNORM", DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, false },
};

// The pattern, in a 72x52 depth texture whose guide (the render subrect) is 64x48 at (5,3). Each rectangle is cleared
// over the ones before it, and the CPU reads the same list. Depths as a game without inverted depth writes them, 0
// nearest and 1 the far end; with inverted depth each is 1 minus that. 16- and 24-bit depth round them, which keeps
// their order and keeps the far end at the far end.
constexpr UINT kDepthWidth = 72, kDepthHeight = 52;
constexpr UINT kGuideX = 5, kGuideY = 3, kGuideWidth = 64, kGuideHeight = 48;

struct DepthRect
{
    float depth;
    D3D12_RECT rect; // in the texture
};

std::vector<DepthRect> DepthPattern()
{
    std::vector<DepthRect> p;
    auto add = [&p](float depth, LONG x0, LONG y0, LONG x1, LONG y1) { // in the guide's coordinates
        p.push_back({ depth, { x0 + LONG(kGuideX), y0 + LONG(kGuideY), x1 + LONG(kGuideX), y1 + LONG(kGuideY) } });
    };
    // Around the guide: nearer than anything in it.
    p.push_back({ 0.0625f, { 0, 0, LONG(kDepthWidth), LONG(kDepthHeight) } });
    add(1.0f, 0, 0, 64, 48);    // the sky
    add(0.75f, 0, 36, 64, 48);  // the ground, down to the guide's bottom edge
    add(0.25f, 20, 10, 36, 26); // a square in front
    add(0.5f, 44, 4, 45, 34);   // a bar one texel wide
    add(0.5f, 2, 30, 18, 31);   // and one a texel tall
    add(0.375f, 52, 6, 54, 30); // a bar two texels wide
    add(0.125f, 8, 8, 9, 9);    // single texels, the nearest in the guide
    add(0.125f, 60, 20, 61, 21);
    add(0.125f, 0, 0, 1, 1); // on the guide's corners and its right edge
    add(0.125f, 63, 47, 64, 48);
    add(0.125f, 63, 10, 64, 11);
    add(1.0f - 1.0e-4f, 10, 20, 11, 21); // all but at the far end: not sky
    return p;
}

float Stored(float depth, bool inverted) { return inverted ? 1.0f - depth : depth; }

// The depth the pattern leaves in texel (x, y) of the texture.
float PatternDepth(const std::vector<DepthRect>& pattern, UINT x, UINT y, bool inverted)
{
    for (size_t i = pattern.size(); i-- > 0;)
    {
        const D3D12_RECT& r = pattern[i].rect;
        if (LONG(x) >= r.left && LONG(x) < r.right && LONG(y) >= r.top && LONG(y) < r.bottom)
            return Stored(pattern[i].depth, inverted);
    }
    return Stored(1.0f, inverted); // never: the first rectangle covers the texture
}

// The CPU copy of nr.hlsl's IsSky, Closer and DepthTexel.
bool SkyDepth(float d, bool inverted) { return inverted ? d <= 1.0e-6f : d >= 1.0f - 1.0e-6f; }
bool CloserDepth(float a, float b, bool inverted) { return inverted ? a > b : a < b; }
UINT DepthTexel(UINT p, UINT size, UINT guide) { return std::min((p * 2 + 1) * guide / (size * 2), guide - 1); }

// The depth under texel (x, y) of a picture of width x height that shows the guide's view.
float DepthUnder(const std::vector<DepthRect>& pattern, UINT x, UINT y, UINT width, UINT height, bool inverted)
{
    return PatternDepth(pattern, kGuideX + DepthTexel(x, width, kGuideWidth),
                        kGuideY + DepthTexel(y, height, kGuideHeight), inverted);
}

// The depth texture with the pattern on it, in the NPSR state a game hands its depth over in; null when this GPU will
// not make this format a depth-stencil texture.
ID3D12Resource* MakeDepth(const DepthCase& d, bool inverted, const std::vector<DepthRect>& pattern,
                          ID3D12DescriptorHeap* targets)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = kDepthWidth;
    desc.Height = kDepthHeight;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = d.resource;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    ID3D12Resource* depth = nullptr;
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                 nullptr, IID_PPV_ARGS(&depth))))
        return nullptr;
    D3D12_DEPTH_STENCIL_VIEW_DESC view = {};
    view.Format = d.target;
    view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = targets->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateDepthStencilView(depth, &view, handle);
    // The first rectangle is the whole texture: a whole clear, the stencil with it.
    g.list->ClearDepthStencilView(
        handle, d.stencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH,
        Stored(pattern[0].depth, inverted), 0, 0, nullptr);
    for (size_t i = 1; i < pattern.size(); ++i)
        g.list->ClearDepthStencilView(handle, D3D12_CLEAR_FLAG_DEPTH, Stored(pattern[i].depth, inverted), 0, 1,
                                      &pattern[i].rect);
    Barrier(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return depth;
}

// The guide's part of the constants, as nr_dx12.cpp fills it from the game's depth.
void Guide(NrConstants* c, bool inverted)
{
    c->guideWidth = kGuideWidth;
    c->guideHeight = kGuideHeight;
    c->depthBaseX = kGuideX;
    c->depthBaseY = kGuideY;
    if (inverted)
        c->flags |= NR_FLAG_DEPTH_INVERTED;
}

// The sky pass: the control mask, one texel per depth texel, (1, SkyTone, SkyStructure, 1) on the sky and 1 elsewhere.
void CheckSkyMask(ID3D12Resource* depth, const DepthCase& d, bool inverted, const std::vector<DepthRect>& pattern,
                  const char* what)
{
    ID3D12Resource* mask =
        MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, kGuideWidth, kGuideHeight, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    NrConstants c = {};
    c.mode = NR_MODE_SKY;
    c.outWidth = kGuideWidth;
    c.outHeight = kGuideHeight;
    c.skyTone = 0.25f;
    c.skyStructure = 1.5f;
    Guide(&c, inverted);
    const unsigned table = Table({ depth, d.view }, {}, {}, {}, { mask, DXGI_FORMAT_R16G16B16A16_FLOAT });
    Dispatch(g.nr, table, c, Groups(kGuideWidth, 8), Groups(kGuideHeight, 8));
    const std::vector<Pixel> got = DecodeAll(kHalf, Read(mask, 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
    mask->Release();
    size_t sky = 0, bad = 0;
    UINT firstX = 0, firstY = 0;
    Pixel first, want;
    for (UINT y = 0; y < kGuideHeight; ++y)
    {
        for (UINT x = 0; x < kGuideWidth; ++x)
        {
            const bool isSky = SkyDepth(PatternDepth(pattern, kGuideX + x, kGuideY + y, inverted), inverted);
            sky += isSky;
            const Pixel e = { 1.0f, isSky ? 0.25f : 1.0f, isSky ? 1.5f : 1.0f, 1.0f };
            const Pixel& o = got[size_t(y) * kGuideWidth + x];
            if ((o.r != e.r || o.g != e.g || o.b != e.b || o.a != e.a) && bad++ == 0)
                firstX = x, firstY = y, first = o, want = e;
        }
    }
    if (bad == 0)
        Check(sky > 0 && sky < size_t(kGuideWidth) * kGuideHeight,
              "depth, %s: the sky mask as the CPU (%zu of %u texels sky)", what, sky, kGuideWidth * kGuideHeight);
    else
        Check(false, "depth, %s: the sky mask, %zu texels wrong; first (%u,%u) got %g %g %g %g, want %g %g %g %g", what,
              bad, firstX, firstY, first.r, first.g, first.b, first.a, want.r, want.g, want.b, want.a);
}

// The dilate pass, for motion vectors of width x height at (baseX, baseY) in a larger texture: each texel's own motion
// is (x + 0.25, -(y + 0.5)), so which texel a dilated one came from shows, and (1000, 1000) lies around them.
void CheckDilate(ID3D12Resource* depth, const DepthCase& d, bool inverted, const std::vector<DepthRect>& pattern,
                 DXGI_FORMAT format, UINT width, UINT height, UINT baseX, UINT baseY, const char* what)
{
    const bool wide = format == DXGI_FORMAT_R32G32_FLOAT;
    const UINT bytes = wide ? 8 : 4;
    const UINT textureWidth = width + 2 * baseX, textureHeight = height + 2 * baseY;
    auto store = [wide](uint8_t* at, float x, float y) {
        if (wide)
        {
            std::memcpy(at, &x, 4);
            std::memcpy(at + 4, &y, 4);
        }
        else
        {
            const uint16_t h[2] = { FloatToHalf(x), FloatToHalf(y) };
            std::memcpy(at, h, 4);
        }
    };
    auto load = [wide](const uint8_t* at, float* x, float* y) {
        if (wide)
        {
            std::memcpy(x, at, 4);
            std::memcpy(y, at + 4, 4);
        }
        else
        {
            uint16_t h[2];
            std::memcpy(h, at, 4);
            *x = HalfToFloat(h[0]);
            *y = HalfToFloat(h[1]);
        }
    };
    std::vector<uint8_t> data(size_t(textureWidth) * textureHeight * bytes);
    for (UINT ty = 0; ty < textureHeight; ++ty)
    {
        for (UINT tx = 0; tx < textureWidth; ++tx)
        {
            const bool inside = tx >= baseX && tx < baseX + width && ty >= baseY && ty < baseY + height;
            store(data.data() + (size_t(ty) * textureWidth + tx) * bytes, inside ? float(tx - baseX) + 0.25f : 1000.0f,
                  inside ? -(float(ty - baseY) + 0.5f) : 1000.0f);
        }
    }
    ID3D12Resource* motion =
        MakeTexture(format, textureWidth, textureHeight, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Upload(motion, data, bytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* dilated = MakeTexture(format, width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    NrConstants c = {};
    c.mode = NR_MODE_DILATE;
    c.outWidth = width;
    c.outHeight = height;
    c.motionBaseX = baseX;
    c.motionBaseY = baseY;
    Guide(&c, inverted);
    const unsigned table = Table({ depth, d.view }, { motion, format }, {}, {}, { dilated, format });
    Dispatch(g.nr, table, c, Groups(width, 8), Groups(height, 8));
    const std::vector<uint8_t> got = Read(dilated, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    motion->Release();
    dilated->Release();

    size_t moved = 0, bad = 0;
    UINT firstX = 0, firstY = 0;
    float gotX = 0.0f, gotY = 0.0f, wantX = 0.0f, wantY = 0.0f;
    for (UINT y = 0; y < height; ++y)
    {
        for (UINT x = 0; x < width; ++x)
        {
            // Itself, then left, right, up, down, each clamped to the subrect; a tie keeps the one before.
            const UINT taps[5][2] = { { x, y },
                                      { x > 0 ? x - 1 : 0, y },
                                      { std::min(x + 1, width - 1), y },
                                      { x, y > 0 ? y - 1 : 0 },
                                      { x, std::min(y + 1, height - 1) } };
            unsigned best = 0;
            float bestDepth = DepthUnder(pattern, x, y, width, height, inverted);
            for (unsigned i = 1; i < 5; ++i)
            {
                const float depthHere = DepthUnder(pattern, taps[i][0], taps[i][1], width, height, inverted);
                if (CloserDepth(depthHere, bestDepth, inverted))
                {
                    best = i;
                    bestDepth = depthHere;
                }
            }
            moved += best != 0;
            const float ex = float(taps[best][0]) + 0.25f, ey = -(float(taps[best][1]) + 0.5f);
            float ox, oy;
            load(got.data() + (size_t(y) * width + x) * bytes, &ox, &oy);
            if ((ox != ex || oy != ey) && bad++ == 0)
                firstX = x, firstY = y, gotX = ox, gotY = oy, wantX = ex, wantY = ey;
        }
    }
    const char* formatName = wide ? "R32G32_FLOAT" : "R16G16_FLOAT";
    if (bad == 0)
        Check(moved > 0,
              "depth, %s: motion vectors dilated as the CPU (%s, %ux%u at %u,%u; %zu texels take a "
              "neighbour's)",
              what, formatName, width, height, baseX, baseY, moved);
    else
        Check(false,
              "depth, %s: motion vectors dilated (%s, %ux%u at %u,%u), %zu texels wrong; first (%u,%u) got %g %g, "
              "want %g %g",
              what, formatName, width, height, baseX, baseY, bad, firstX, firstY, gotX, gotY, wantX, wantY);
}

// Show sky: the composite stripes the sky, as bright as the white point, and leaves every other pixel as it was
// (DetailStrength 0, so the stripes are all it does). A frame of twice the guide's size, inside a larger texture.
void CheckShowSky(ID3D12Resource* depth, const DepthCase& d, bool inverted, const std::vector<DepthRect>& pattern,
                  const char* what)
{
    Scene s = MakeScene(kHalf, 2 * kGuideWidth, 2 * kGuideHeight, 4);
    Setup u;
    u.knobs.detail = 0.0f;
    Reset(s, u);
    NrConstants c = Constants(s, u, NR_MODE_COMPOSITE);
    Guide(&c, inverted);
    c.flags |= NR_FLAG_SHOW_SKY;
    const unsigned table = Table({ depth, d.view }, {}, {}, ExposureView(s, u), OutputView(s));
    Dispatch(g.nr, table, c, Groups(s.width, 8), Groups(s.height, 8));
    const std::vector<uint8_t> output = Read(s.output, s.format->bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const float white = WhiteOf(u);
    size_t striped = 0, bad = 0;
    UINT firstX = 0, firstY = 0;
    Pixel got, want;
    for (UINT ty = 0; ty < s.textureHeight; ++ty)
    {
        for (UINT tx = 0; tx < s.textureWidth; ++tx)
        {
            const size_t i = size_t(ty) * s.textureWidth + tx;
            const bool inside = tx >= s.baseX && tx < s.baseX + s.width && ty >= s.baseY && ty < s.baseY + s.height;
            const UINT x = tx - s.baseX, y = ty - s.baseY;
            const bool stripe = inside && ((x + y) / 8) % 2 == 0 &&
                                SkyDepth(DepthUnder(pattern, x, y, s.width, s.height, inverted), inverted);
            const Pixel o = Decode(kHalf, output.data() + i * 8);
            bool ok;
            Pixel e = s.texture[i];
            if (stripe)
            {
                ++striped;
                e = Quantise(kHalf, { 0.95f * white, 0.3f * white, 0.95f * white, s.texture[i].a });
                ok = ClosePixel(kHalf, o, e) && o.a == e.a;
            }
            else
                ok = std::memcmp(output.data() + i * 8, s.bytes.data() + i * 8, 8) == 0;
            if (!ok && bad++ == 0)
                firstX = tx, firstY = ty, got = o, want = e;
        }
    }
    if (bad == 0)
        Check(striped > 0, "depth, %s: Show sky stripes %zu pixels of a %ux%u frame, the rest bit for bit as they were",
              what, striped, s.width, s.height);
    else
        Check(false, "depth, %s: Show sky, %zu pixels wrong; first (%u,%u) got %g %g %g %g, want %g %g %g %g", what,
              bad, firstX, firstY, got.r, got.g, got.b, got.a, want.r, want.g, want.b, want.a);
    Drop(s);
}

// The typed clone nr_dx12.cpp makes of a typeless depth (EnsureClone, Clone): as large as the game's texture, with no
// flags, the whole of it copied with no source box and no offset, as CopyTextureRegion allows for a depth-stencil
// texture. The guide's subrect is then where it lay in the game's, here at (5,3), not at the clone's corner.
void CheckClone(ID3D12Resource* depth, const DepthCase& d, bool inverted, const std::vector<DepthRect>& pattern,
                const char* what)
{
    const bool wide = d.resource == DXGI_FORMAT_R32_TYPELESS;
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = depth->GetDesc();
    desc.Format = wide ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16_UNORM; // nr_dx12.cpp's TypedFormat
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* clone = nullptr;
    Must(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                           IID_PPV_ARGS(&clone)),
         "CreateCommittedResource(clone)");
    Barrier(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = depth;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to = from;
    to.pResource = clone;
    g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(clone, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const std::vector<uint8_t> got = Read(clone, wide ? 4 : 2, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    unsigned wrong = 0;
    for (UINT y = 0; y < kDepthHeight; ++y)
    {
        for (UINT x = 0; x < kDepthWidth; ++x)
        {
            const float want = PatternDepth(pattern, x, y, inverted);
            float value = 0.0f;
            if (wide)
                std::memcpy(&value, got.data() + (size_t(y) * kDepthWidth + x) * 4, 4);
            else
            {
                uint16_t bits = 0;
                std::memcpy(&bits, got.data() + (size_t(y) * kDepthWidth + x) * 2, 2);
                value = float(bits) / 65535.0f;
            }
            if (std::fabs(value - want) > (wide ? 0.0f : 1.0f / 65535.0f))
                ++wrong;
        }
    }
    Check(wrong == 0, "depth, %s: the typed clone of the whole texture holds every texel where it lay (%u wrong)", what,
          wrong);
    clone->Release();
}

void TestMaterial()
{
    constexpr unsigned w=20,h=10;
    constexpr auto srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto make=[&](Pixel left,Pixel right) {
        auto* tex=MakeTexture(kHalf.dxgi,w,h,srv);
        std::vector<uint8_t> pixels(w*h*8);
        for(unsigned i=0;i<w*h;++i) Encode(kHalf,(i%w)<w/2?left:right,pixels.data()+i*8);
        Upload(tex,pixels,8,srv);
        return tex;
    };
    auto* diffuse=make({.35f,.24f,.18f,1},{.06f,.04f,.03f,1});
    auto* spec=make({.04f,.04f,.04f,1},{.65f,.6f,.61f,1});
    auto* normals=make({0,0,1,.90f},{0,0,1,.05f});
    auto* rough=make({.90f,0,0,1},{.05f,0,0,1});
    auto* depth=make({0,0,0,0},{.76f,0,0,1});
    auto* bad=make({NAN,NAN,NAN,NAN},{0,0,0,0});
    auto* mask=MakeTexture(kHalf.dxgi,w,h,uav);
    auto run=[&](unsigned bits,bool invalid=false) {
        NrConstants c{};
        c.mode=NR_MODE_MATERIAL;c.reserved=bits;
        c.flags=NR_FLAG_DEPTH_INVERTED;
        c.skyTone=.75f;c.skyStructure=1.25f;
        c.width=c.outWidth=w;c.height=c.outHeight=h;
        auto* d=invalid?bad:diffuse;
        unsigned table=Table({depth},{d},{invalid?bad:spec},{invalid?bad:rough},{mask},
                             nullptr,0,{invalid?bad:normals},{},{});
        Dispatch(g.nr,table,c,Groups(w,8),Groups(h,8));
        return DecodeAll(kHalf,Read(mask,8,uav));
    };
    auto neutral=[](const Pixel& p){return p.r==1 && p.g==1 && p.b==1 && p.a==1;};
    auto packed=run(NR_MAT_PRIMARY|NR_MAT_PACKED);
    auto separate=run(NR_MAT_PRIMARY);
    Check(packed[3].b>1.25f && packed[3].g>1.f && packed[15].b<.8f && packed[15].g<1.f,
          "material: matte relief rises and glossy control falls");
    Check(packed[3].b==separate[3].b && packed[15].b==separate[15].b && separate[3].r==1.f && separate[15].r==1.f,
          "material: packed equals separate, global intensity unchanged");
    auto sky=run(NR_MAT_PRIMARY|NR_MAT_DEPTH);
    Check(sky[2].g==.75f && sky[2].b==1.25f && sky[15].b==separate[15].b,
          "material: sky overrides surface with user controls");
    auto empty=run(0);
    auto invalid=run(NR_MAT_PRIMARY,true);
    Check(std::all_of(empty.begin(),empty.end(),neutral) && std::all_of(invalid.begin(),invalid.end(),neutral),
          "material: missing guides, NaN and cleared inputs return neutral factors");
    auto single=run(NR_MAT_ROUGHNESS);
    Check(single[2].b>1.f && single[2].b<packed[2].b && single[15].b<1.f && single[15].b>packed[15].b,
          "material: partial inputs reduce effect");
    for(auto* r:{diffuse,spec,normals,rough,depth,bad,mask})r->Release();
}

void TestDepth()
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options = {};
    const bool said = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof options));
    Say("depth: this GPU %s a fully typed format in another format of its family",
        !said                                      ? "does not say whether it views"
        : options.CastingFullyTypedFormatSupported ? "views"
                                                   : "does not view");
    D3D12_DESCRIPTOR_HEAP_DESC heap = {};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    heap.NumDescriptors = 1;
    ID3D12DescriptorHeap* targets = nullptr;
    Must(g.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets)), "CreateDescriptorHeap(DSV)");
    const std::vector<DepthRect> pattern = DepthPattern();
    for (const DepthCase& d : kDepthCases)
    {
        for (const bool inverted : { false, true })
        {
            char what[96];
            std::snprintf(what, sizeof what, "%s%s", d.name, inverted ? ", inverted" : "");
            ID3D12Resource* depth = MakeDepth(d, inverted, pattern, targets);
            if (depth == nullptr)
            {
                Check(false, "depth, %s: this GPU will not make it a depth-stencil texture", what);
                continue;
            }
            CheckSkyMask(depth, d, inverted, pattern, what);
            // At the render resolution, as both games give them; at the display resolution, as others may.
            CheckDilate(depth, d, inverted, pattern, DXGI_FORMAT_R16G16_FLOAT, kGuideWidth, kGuideHeight, 3, 1, what);
            CheckDilate(depth, d, inverted, pattern, DXGI_FORMAT_R16G16_FLOAT, 2 * kGuideWidth, 2 * kGuideHeight, 1, 1,
                        what);
            if (&d == &kDepthCases[0])
                CheckDilate(depth, d, inverted, pattern, DXGI_FORMAT_R32G32_FLOAT, kGuideWidth, kGuideHeight, 2, 2,
                            what);
            CheckShowSky(depth, d, inverted, pattern, what);
            if (d.resource == DXGI_FORMAT_R32_TYPELESS || d.resource == DXGI_FORMAT_R16_TYPELESS)
                CheckClone(depth, d, inverted, pattern, what);
            depth->Release();
        }
    }
    targets->Release();
}
// What the NR pass binds again (src/list_state.cpp): unknown until the list is reset, then whatever the game bound
// last, nothing after a Reset or ClearState, our own bindings undone by the restore, and each list its own.
bool SameState(const ListState& a, const ListState& b)
{
    if (a.known != b.known || a.heapCount != b.heapCount || a.heaps[0] != b.heaps[0] || a.heaps[1] != b.heaps[1] ||
        a.pipeline != b.pipeline || a.stateObject != b.stateObject || a.computeRoot != b.computeRoot ||
        a.graphicsRoot != b.graphicsRoot || a.constantCount != b.constantCount)
        return false;
    for (unsigned i = 0; i < kListStateArgs; ++i)
    {
        if (a.graphicsTables[i] != b.graphicsTables[i])
            return false;
    }
    for (unsigned i = 0; i < kListStateArgs; ++i)
    {
        if (a.args[i].kind != b.args[i].kind || (a.args[i].kind != 0 && a.args[i].value != b.args[i].value))
            return false;
    }
    for (unsigned i = 0; i < a.constantCount; ++i)
    {
        if (a.constants[i].parameter != b.constants[i].parameter || a.constants[i].offset != b.constants[i].offset ||
            a.constants[i].value != b.constants[i].value)
            return false;
    }
    return true;
}

bool Empty(const ListState& s, ID3D12PipelineState* pipeline)
{
    ListState empty = {};
    empty.known = true;
    empty.pipeline = pipeline;
    return SameState(s, empty);
}

// A copy of a command list's function table on the heap, outside any module, as Gears of War E-Day's lists came with.
// 86 entries are ID3D12GraphicsCommandList10's; fewer if the table ends sooner. Never freed: list_state.cpp keeps
// every table it took.
void** CopyTable(void** from)
{
    constexpr size_t kCopy = 86;
    size_t count = kCopy;
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(from, &info, sizeof info) == sizeof info)
        count = std::min(kCopy, (uintptr_t(info.BaseAddress) + info.RegionSize - uintptr_t(from)) / sizeof(void*));
    void** to = new void*[kCopy]();
    std::memcpy(to, from, count * sizeof(void*));
    return to;
}

// A list given a table of its own.
struct OwnTable
{
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList* list;
    void** own;
    void** classTable;
};

void MakeOwnTable(OwnTable* o)
{
    Must(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&o->allocator)),
         "CreateCommandAllocator");
    Must(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, o->allocator, nullptr, IID_PPV_ARGS(&o->list)),
         "CreateCommandList");
    o->classTable = *reinterpret_cast<void***>(o->list);
    o->own = CopyTable(o->classTable);
    *reinterpret_cast<void***>(o->list) = o->own;
}

void DropOwnTable(OwnTable* o)
{
    o->list->Close();
    *reinterpret_cast<void***>(o->list) = o->classTable;
    o->list->Release();
    o->allocator->Release();
}

// A spy in front of list_state.cpp's hooks, in a copy of the list's function table put on it for the restore alone:
// the order in which the restore sets the descriptor heaps and the graphics descriptor tables.
struct SpyCall
{
    bool heaps; // SetDescriptorHeaps; else SetGraphicsRootDescriptorTable
    UINT parameter;
    uint64_t handle;
};
std::vector<SpyCall> g_spy;
void* g_spyHeaps = nullptr; // the entries the spies stand in front of
void* g_spyTable = nullptr;

void STDMETHODCALLTYPE SpyHeaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps)
{
    g_spy.push_back({ true, 0, 0 });
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*)>(
        g_spyHeaps)(list, count, heaps);
}

void STDMETHODCALLTYPE SpyTable(ID3D12GraphicsCommandList* list, UINT parameter, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
    g_spy.push_back({ false, parameter, table.ptr });
    reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(
        g_spyTable)(list, parameter, table);
}

// Spies for the restore's root constants: what it sets, in which calls. They do not pass the calls on.
struct SpyConstantsCall
{
    UINT parameter;
    UINT offset;
    UINT count; // 0: SetComputeRoot32BitConstant, one value
    uint32_t values[4];
};
std::vector<SpyConstantsCall> g_spyConstants;

void STDMETHODCALLTYPE SpyConstant(ID3D12GraphicsCommandList*, UINT parameter, UINT value, UINT offset)
{
    g_spyConstants.push_back({ parameter, offset, 0, { value } });
}

void STDMETHODCALLTYPE SpyConstants(ID3D12GraphicsCommandList*, UINT parameter, UINT count, const void* values, UINT offset)
{
    SpyConstantsCall c = { parameter, offset, count, {} };
    memcpy(c.values, values, std::min(count, 4u) * 4);
    g_spyConstants.push_back(c);
}

// Root constants (src/list_state.cpp's SetConstants): a range over constants set before replaces them, a constant
// inside a range replaces it alone, all kept in order; and the restore sets each run at consecutive offsets of one
// parameter in one call. `list` is followed, known and empty.
void CheckConstants(ID3D12GraphicsCommandList* list, ID3D12RootSignature* gameRoot)
{
    list->SetComputeRootSignature(gameRoot);
    const uint32_t four[] = { 1, 2, 3, 4 };
    const uint32_t two[] = { 30, 40 };
    list->SetComputeRoot32BitConstants(0, 4, four, 0);
    list->SetComputeRoot32BitConstants(0, 2, two, 2);
    list->SetComputeRoot32BitConstant(0, 20, 1);
    ListState s = {};
    const uint32_t want[] = { 1, 20, 30, 40 };
    bool right = ListStateCapture(list, &s) && s.constantCount == 4;
    for (unsigned i = 0; right && i < 4; ++i)
        right = s.constants[i].parameter == 0 && s.constants[i].offset == i && s.constants[i].value == want[i];
    Check(right, "list state: constants over constants set before replace them, one inside a range replaces it alone");

    ListState runs = {};
    runs.known = true;
    runs.computeRoot = gameRoot;
    const ListStateConstant noted[] = { { 0, 0, 5 }, { 0, 1, 6 }, { 0, 3, 7 }, { 2, 0, 8 }, { 2, 1, 9 } };
    memcpy(runs.constants, noted, sizeof noted);
    runs.constantCount = 5;
    constexpr unsigned kConstant = 33, kConstants = 35; // ID3D12GraphicsCommandList's table
    void** const table0 = *reinterpret_cast<void***>(list);
    void** const spied = CopyTable(table0);
    spied[kConstant] = reinterpret_cast<void*>(&SpyConstant);
    spied[kConstants] = reinterpret_cast<void*>(&SpyConstants);
    g_spyConstants.clear();
    *reinterpret_cast<void***>(list) = spied;
    ListStateRestore(list, runs);
    *reinterpret_cast<void***>(list) = table0;
    const SpyConstantsCall expected[] = { { 0, 0, 2, { 5, 6 } }, { 0, 3, 1, { 7 } }, { 2, 0, 2, { 8, 9 } } };
    bool calls = g_spyConstants.size() == 3;
    for (size_t i = 0; calls && i < 3; ++i)
    {
        const SpyConstantsCall& a = g_spyConstants[i];
        const SpyConstantsCall& b = expected[i];
        calls = a.parameter == b.parameter && a.offset == b.offset && a.count == b.count &&
                memcmp(a.values, b.values, b.count * 4) == 0;
    }
    Check(calls, "list state: the restore sets constants 0:0-1, 0:3 and 2:0-1 in three calls (%zu made)",
          g_spyConstants.size());
}

// The game's graphics descriptor tables across the NR pass: the pass changes the descriptor heaps, which leaves every
// table undefined, so the restore must set them again, after the heaps. `list` is followed and known (reset since).
void CheckGraphicsTables(ID3D12GraphicsCommandList* list, ID3D12DescriptorHeap* const* gameHeaps,
                         ID3D12DescriptorHeap* ourHeap, ID3D12RootSignature* gameRoot)
{
    const D3D12_GPU_DESCRIPTOR_HANDLE table = gameHeaps[0]->GetGPUDescriptorHandleForHeapStart();
    list->SetDescriptorHeaps(2, gameHeaps);
    list->SetGraphicsRootSignature(gameRoot);
    list->SetGraphicsRootDescriptorTable(2, table);
    ListState game = {};
    Check(ListStateCapture(list, &game) && game.graphicsRoot == gameRoot && game.graphicsTables[2] == table.ptr,
          "list state: the game's graphics root signature and descriptor table");
    list->SetDescriptorHeaps(1, &ourHeap); // the NR pass's

    constexpr unsigned kHeaps = 28, kGraphicsTable = 32; // ID3D12GraphicsCommandList's table
    void** const table0 = *reinterpret_cast<void***>(list);
    void** const spied = CopyTable(table0);
    g_spyHeaps = table0[kHeaps];
    g_spyTable = table0[kGraphicsTable];
    spied[kHeaps] = reinterpret_cast<void*>(&SpyHeaps);
    spied[kGraphicsTable] = reinterpret_cast<void*>(&SpyTable);
    g_spy.clear();
    *reinterpret_cast<void***>(list) = spied;
    ListStateRestore(list, game);
    *reinterpret_cast<void***>(list) = table0;
    size_t heapsAt = SIZE_MAX, tableAt = SIZE_MAX, tables = 0;
    for (size_t i = 0; i < g_spy.size(); ++i)
    {
        if (g_spy[i].heaps)
            heapsAt = i;
        else
        {
            ++tables;
            if (g_spy[i].parameter == 2 && g_spy[i].handle == table.ptr)
                tableAt = i;
        }
    }
    Check(heapsAt != SIZE_MAX && tableAt != SIZE_MAX && tableAt > heapsAt && tables == 1,
          "list state: after the pass the game's graphics table is set again, after its heaps (%zu calls, %zu tables)",
          g_spy.size(), tables);

    ListState s = {};
    list->SetGraphicsRootSignature(g.root);
    bool none = ListStateCapture(list, &s) && s.graphicsRoot == g.root;
    for (const uint64_t t : s.graphicsTables)
        none = none && t == 0;
    Check(none, "list state: a new graphics root signature leaves no graphics table to set again");
}

void TestListState()
{
    auto makeHeap = [](D3D12_DESCRIPTOR_HEAP_TYPE type) {
        D3D12_DESCRIPTOR_HEAP_DESC desc = {};
        desc.Type = type;
        desc.NumDescriptors = 4;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ID3D12DescriptorHeap* heap = nullptr;
        Must(g.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
        return heap;
    };
    ID3D12DescriptorHeap* gameHeap = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12DescriptorHeap* gameSampler = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    ID3D12DescriptorHeap* ourHeap = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // The game's root signature: four constants, a CBV, a table; ours is shadertest's (as dxgi.dll's: two parameters).
    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER parameters[3] = {};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = 4;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[1].Descriptor.ShaderRegister = 1; // b0 holds the constants
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].DescriptorTable.NumDescriptorRanges = 1;
    parameters[2].DescriptorTable.pDescriptorRanges = &range;
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 3;
    desc.pParameters = parameters;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    Must(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "the game's root signature");
    ID3D12RootSignature* gameRoot = nullptr;
    Must(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&gameRoot)),
         "CreateRootSignature");
    blob->Release();
    if (errors != nullptr)
        errors->Release();

    // Lists with tables of their own, more than the four list_state.cpp once had room for. Their copies are made
    // before it takes any entry of the class's table, so they hold the class's own functions, as do `spare`'s.
    constexpr unsigned kOwnTables = 6;
    OwnTable own[kOwnTables] = {};
    for (OwnTable& o : own)
        MakeOwnTable(&o);
    void** const spare = CopyTable(*reinterpret_cast<void***>(g.list));

    ListState s = {};
    Check(!ListStateCapture(g.list, &s), "list state: a list first seen is unknown");
    g.list->SetDescriptorHeaps(1, &gameHeap);
    Check(!ListStateCapture(g.list, &s), "list state: and stays unknown until it is reset");
    Submit(); // Close, Reset with no pipeline
    Check(ListStateCapture(g.list, &s) && Empty(s, nullptr), "list state: nothing bound after a Reset");

    // The game binds its compute state.
    ID3D12DescriptorHeap* gameHeaps[] = { gameHeap, gameSampler };
    g.list->SetDescriptorHeaps(2, gameHeaps);
    g.list->SetComputeRootSignature(gameRoot);
    const uint32_t constants[] = { 7, 8 };
    g.list->SetComputeRoot32BitConstants(0, 2, constants, 1);
    g.list->SetComputeRoot32BitConstant(0, 9, 3);
    g.list->SetComputeRoot32BitConstant(0, 10, 1); // replaces the 7
    g.list->SetComputeRootConstantBufferView(1, 0x10000);
    g.list->SetComputeRootDescriptorTable(2, gameHeap->GetGPUDescriptorHandleForHeapStart());
    g.list->SetPipelineState(g.nr);
    ListState game = {};
    const bool known = ListStateCapture(g.list, &game);
    Check(known && game.heapCount == 2 && game.heaps[0] == gameHeap && game.heaps[1] == gameSampler &&
              game.computeRoot == gameRoot && game.pipeline == g.nr && game.args[1].value == 0x10000 &&
              game.args[2].value == gameHeap->GetGPUDescriptorHandleForHeapStart().ptr && game.constantCount == 3,
          "list state: the game's heaps, root signature, CBV, table, three constants and pipeline");
    bool constantsRight = game.constantCount == 3;
    for (unsigned i = 0; i < game.constantCount; ++i)
    {
        const ListStateConstant& c = game.constants[i];
        const uint32_t want = c.offset == 1 ? 10 : c.offset == 2 ? 8 : c.offset == 3 ? 9 : 0;
        constantsRight = constantsRight && c.parameter == 0 && c.value == want;
    }
    Check(constantsRight, "list state: constants 10, 8, 9 at offsets 1, 2, 3");

    // The NR pass binds its own, then the game's again.
    g.list->SetDescriptorHeaps(1, &ourHeap);
    g.list->SetComputeRootSignature(g.root);
    g.list->SetPipelineState(g.stats);
    Check(ListStateCapture(g.list, &s) && s.computeRoot == g.root && s.args[1].kind == 0 && s.args[2].kind == 0 &&
              s.constantCount == 0 && s.heapCount == 1 && s.heaps[0] == ourHeap && s.pipeline == g.stats,
          "list state: ours while the pass runs, and a new root signature leaves no argument bound");
    ListStateRestore(g.list, game);
    Check(ListStateCapture(g.list, &s) && SameState(s, game), "list state: the game's own again after the pass");

    g.list->ClearState(g.nr);
    Check(ListStateCapture(g.list, &s) && Empty(s, g.nr), "list state: nothing but ClearState's pipeline after it");
    Submit();
    Check(ListStateCapture(g.list, &s) && Empty(s, nullptr), "list state: nothing bound after the next Reset");
    CheckConstants(g.list, gameRoot);
    Submit();

    ID3D12CommandAllocator* otherAllocator = nullptr;
    Must(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&otherAllocator)),
         "CreateCommandAllocator");
    ID3D12GraphicsCommandList* other = nullptr;
    Must(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, otherAllocator, g.nr, IID_PPV_ARGS(&other)),
         "CreateCommandList");
    // Made since the watch began, in the recording state: known from its creation, with its initial pipeline. GTA V
    // brings new lists all through a session, and each one's first pass was a frame without NR.
    other->SetComputeRootSignature(gameRoot);
    Check(ListStateCapture(other, &s) && s.pipeline == g.nr && s.computeRoot == gameRoot && s.heapCount == 0,
          "list state: a list made since the watch began is known from its creation, with its initial pipeline");
    Must(other->Close(), "Close");
    Must(other->Reset(otherAllocator, nullptr), "Reset");
    other->SetDescriptorHeaps(1, &ourHeap);
    Check(ListStateCapture(other, &s) && s.heapCount == 1 && s.heaps[0] == ourHeap && ListStateCapture(g.list, &s) &&
              Empty(s, nullptr),
          "list state: each list its own");
    other->Close();
    other->Release();
    otherAllocator->Release();

    // A list made and reset since the watch began is known at its first pass, with no Reset more: GTA V records DLSS
    // on lists of a pool of about a thousand, and a pass skipped at each list's first was a frame without NR every few
    // seconds, a flash.
    ID3D12CommandAllocator* poolAllocator = nullptr;
    Must(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&poolAllocator)),
         "CreateCommandAllocator");
    ID3D12GraphicsCommandList* pooled = nullptr;
    Must(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, poolAllocator, nullptr, IID_PPV_ARGS(&pooled)),
         "CreateCommandList");
    Must(pooled->Close(), "Close");
    Must(pooled->Reset(poolAllocator, nullptr), "Reset");
    pooled->SetDescriptorHeaps(1, &gameHeap);
    pooled->SetComputeRootSignature(gameRoot);
    Check(ListStateCapture(pooled, &s) && s.heapCount == 1 && s.heaps[0] == gameHeap && s.computeRoot == gameRoot,
          "list state: a list reset since the watch began is known at its first pass");

    // A list born where a followed one died carries no mark until its own Reset, while its slot still holds the dead
    // list's state, which must not be taken for its own. Such a list is this one with its mark taken away (where the
    // heap hands an address out again cannot be counted on).
    const GUID seen = { 0x6b616e61, 0x6e61, 0x4c69, { 0x73, 0x74, 0x53, 0x74, 0x61, 0x74, 0x65, 0x21 } }; // kSeen
    Must(pooled->SetPrivateData(seen, 0, nullptr), "SetPrivateData");                                     // removes it
    Check(!ListStateCapture(pooled, &s), "list state: a list whose slot is known but which carries no mark is unknown");
    Must(pooled->Close(), "Close");
    Must(pooled->Reset(poolAllocator, nullptr), "Reset");
    Check(ListStateCapture(pooled, &s) && Empty(s, nullptr), "list state: and known after its own Reset");
    pooled->Close();
    pooled->Release();
    poolAllocator->Release();

    // Each list with a table of its own is followed: its table is taken when it first comes, its Reset goes
    // through us, and what it binds after is known.
    unsigned followed = 0, taken = 0;
    for (OwnTable& o : own)
    {
        const bool firstSeen = ListStateCapture(o.list, &s);
        taken += o.own[10] != spare[10] ? 1 : 0; // Reset
        Must(o.list->Close(), "Close");
        Must(o.list->Reset(o.allocator, nullptr), "Reset");
        o.list->SetDescriptorHeaps(1, &gameHeap);
        o.list->SetComputeRootSignature(gameRoot);
        followed += !firstSeen && ListStateCapture(o.list, &s) && s.heapCount == 1 && s.heaps[0] == gameHeap &&
                            s.computeRoot == gameRoot
                        ? 1
                        : 0;
    }
    Check(taken == kOwnTables && followed == kOwnTables,
          "list state: %u lists with tables of their own: %u tables taken, %u lists followed", kOwnTables, taken,
          followed);

    // A list given another table since its Reset: what went through that one was not seen, so it is unknown until
    // its next Reset, which goes through the new table.
    own[0].list->SetComputeRootSignature(g.root);
    *reinterpret_cast<void***>(own[0].list) = spare;
    own[0].list->SetComputeRootSignature(gameRoot); // through `spare`, not taken yet: not seen
    Check(!ListStateCapture(own[0].list, &s), "list state: a list given another table since its Reset is unknown");
    Must(own[0].list->Close(), "Close");
    Must(own[0].list->Reset(own[0].allocator, nullptr), "Reset");
    Check(spare[10] == own[1].own[10] && ListStateCapture(own[0].list, &s) && Empty(s, nullptr),
          "list state: and known again after a Reset through the new one, taken by then");
    *reinterpret_cast<void***>(own[0].list) = own[0].own;

    // A copy made after the class's table was taken holds our own entries: taken for the originals, they would call
    // themselves for ever. The class's own functions are kept for them.
    OwnTable late = {};
    MakeOwnTable(&late);
    Check(late.own[10] == own[1].own[10], "list state: a copy made now holds our entries");
    Check(!ListStateCapture(late.list, &s), "list state: a list with such a copy starts unknown");
    Must(late.list->Close(), "Close");
    Must(late.list->Reset(late.allocator, nullptr), "Reset");
    late.list->SetDescriptorHeaps(1, &ourHeap);
    Check(ListStateCapture(late.list, &s) && s.heapCount == 1 && s.heaps[0] == ourHeap,
          "list state: and is followed after its Reset, which reached the runtime's");
    CheckGraphicsTables(late.list, gameHeaps, ourHeap, gameRoot);
    DropOwnTable(&late);
    for (OwnTable& o : own)
        DropOwnTable(&o);
    gameRoot->Release();
    gameHeap->Release();
    gameSampler->Release();
    ourHeap->Release();
}
} // namespace

// The completion marker nr_dx12.cpp ends each recording into a game's list with (MarkRecording): a 32-bit stamp
// written by WriteBufferImmediate, MARKER_OUT, into a readback buffer, which rests in COPY_DEST. Not there while the
// list has not run, there once it has, and what lies in the word next to it is left alone.
void TestMarker()
{
    ID3D12Resource* markers = MakeBuffer(256, D3D12_HEAP_TYPE_READBACK);
    const volatile uint32_t* mapped = nullptr;
    const D3D12_RANGE all = { 0, 256 };
    Must(markers->Map(0, &all, reinterpret_cast<void**>(const_cast<uint32_t**>(&mapped))), "Map(markers)");
    ID3D12GraphicsCommandList2* two = nullptr;
    Must(g.list->QueryInterface(IID_PPV_ARGS(&two)), "QueryInterface(ID3D12GraphicsCommandList2)");
    // Work before it: the statistics buffer cleared, as a frame of the pass would do something first.
    ID3D12Resource* work = MakeBuffer(NR_S_WORDS * 4, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(work, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    NrConstants c = {};
    c.mode = NR_STATS_CLEAR;
    c.frame = 5;
    Dispatch(g.stats, Table({}, {}, {}, {}, {}, work, NR_S_WORDS * 4), c, 1, 1);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker = { markers->GetGPUVirtualAddress() + 4, 7u };
    const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    two->WriteBufferImmediate(1, &marker, &mode);
    Check(mapped[1] == 0, "completion marker: not there before the list has run (%u)", unsigned(mapped[1]));
    Submit();
    Check(mapped[1] == 7 && mapped[0] == 0 && mapped[2] == 0,
          "completion marker: there once the list has run, the words beside it untouched (%u, %u, %u)",
          unsigned(mapped[0]), unsigned(mapped[1]), unsigned(mapped[2]));
    two->Release();
    work->Release();
    markers->Unmap(0, nullptr);
    markers->Release();
}

#include "adaptive_gpu.inl"
int main(int argc, char** argv)
{
    const bool dawnOnly = argc == 2 && std::strcmp(argv[1], "--warp-dawn") == 0;
    const bool software = dawnOnly || (argc == 2 && std::strcmp(argv[1], "--warp-output") == 0);
    if (argc != 1 && !software)
        return 1;
    Init(software);
    TestFGCompletion();
    TestAdaptive();
    TestMaterial();
    TestSplitLayers(47,29);
    TestSplitLayers(99,57);
    TestInputFit();
    TestSceneEmission();
    TestDisplayEmission();
    TestBrightTexture();
    TestMatchRange(kHalf, true);
    TestMatchRange(kUnorm, false);
    TestMatchRange(kHalf, false);
    if (software)
    {
        TestDawn();
        if (dawnOnly)
        {
            Say("shadertest WARP dawn: %d checks, %d failed", g_checks, g_failed);
            return g_checks == 0 ? 1 : g_failed;
        }
        for (const Format& f : { kHalf, kSmall, kUnorm })
        {
            if (!TypedLoad(f.dxgi))
            {
                Say("skip  %s lacks typed loads", f.name);
                continue;
            }
            TestOutputModes(f);
            TestColourCorrection(f);
        }
        Say("shadertest WARP: %d checks, %d failed", g_checks, g_failed);
        return g_checks == 0 ? 1 : g_failed;
    }
    TestListState();
    TestMarker();
    TestLens();
    TestWideDisplay();
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options);
    Say("shadertest: nr_cso %zu bytes, nr_stats_cso %zu bytes, nr_fit_ref_cso %zu bytes, typed UAV loads of the "
        "additional formats: %s",
        sizeof nr_cso, sizeof nr_stats_cso, sizeof nr_fit_ref_cso, options.TypedUAVLoadAdditionalFormats ? "yes" : "no");
    TestLinear(kHalf, 4); // inside a larger texture, as a game with an output subrect
    TestLinear(kSmall, 0);
    TestDisplayEncoded(kUnorm);
    TestLargeCast();
    TestUnresolvedGrey();
    TestDepth(); // last: a view this GPU cannot read may take the device down with it
    Say("shadertest: %d checks, %d failed", g_checks, g_failed);
    if (g_failed == 0)
        std::puts("PASS");
    else
        std::printf("FAIL (%d)\n", g_failed);
    return g_failed;
}
