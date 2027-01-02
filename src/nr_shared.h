#pragma once

// What the Neural Rendering shaders (nr.hlsl, nr_stats.hlsl, nr_fit.hlsl) and the C++ side (nr_dx12.cpp) share,
// defined once so the two cannot drift: HLSL includes this file from beside it, C++ includes it directly. The
// constants go to the shaders as root constants (SetComputeRoot32BitConstants), so there is no constant buffer and no
// ring of them.
//
// Every dispatch sees the same descriptor table: t0-t6, then u0-u2. Which pass uses which slot:
//
//   pass              t0 frame   t1 model out  t2 proxy   t3 exposure   t4-t6 fit   u0             u1 buffer   u2
//   meter             read       -             -          -             -           -              meter       -
//   input fit         read       -             -          (game)        -           curve          lighting    -
//   meter resolve     -          -             -          -             -           scene exposure meter       -
//   encode            read       -             -          read          -           proxy          -           -
//   fit               -          read          read       -             -           slope          value       raw
//   lighting field    (depth)    read          read       -             -           -              cast        -
//   composite         (depth)    read          read       read          (read)      game Output    (cast)      -
//   preview           -          read          read       read             -           preview        -           -
//   dump (before)     read       read          read       read          -           -              dump        -
//   dump (after)      read       -             -          -             -           -              dump        -
//   stats clear       -          -             -          -             -           -              stats       -
//   stats input       read       -             -          read          -           -              stats       -
//   stats gain        -          read          read       read             -           -              stats       -
//   cast              -          read          read       -             -           -              cast        -
//   spread            -          read          read       read             -           -              stats/cast  -
//   dilate            depth      motion        -          -             -           dilated motion -           -
//   sky               depth      -             -          -             -           control mask   -           -
//
// "frame" is the game's Output, read through a shader resource view while it is in the NPSR state; the composite
// reads and writes it through u0 instead, in place. "exposure" is the game's exposure texture, or with the scene
// white point our own 1x1 texture that the meter's resolve pass writes. "depth" is the game's depth texture, read
// through a view of its depth plane alone, "motion" its motion vectors, both in the NPSR state the game hands them
// over in. The composite reads depth for the sky overlay and the Pure NR+ sky bypass.
//
// The fit runs only when the model works on a smaller copy of the frame (NR_FLAG_SCALED, ModelScale below 100%):
// nr_fit.hlsl writes three textures over the model's picture through u0-u2 (u1 is a texture there, not the buffer),
// and the composite then reads them through t4-t6 (slope, value, raw) instead of the proxy and the model's output.
//
// The cast (NR_FLAG_CAST, GlobalColour below 1): every frame, the cast pass sums the model's white balance over the
// greyish parts of its picture into a buffer laid out as the statistics' (NR_S_GLOBAL), and the composite reads it
// through u1 and divides that much of it out of each pixel's colour change.

#ifdef __cplusplus
#include "colour_grade.h"
#include <cmath>
#include <cstdint>
#define NR_UINT uint32_t
#define NR_FLOAT float
#else
#define NR_UINT uint
#define NR_FLOAT float
#endif

// nr.hlsl
#define NR_MODE_ENCODE 0      // the game's Output -> the model's input (the proxy)
#define NR_MODE_COMPOSITE 1   // the model's output -> the game's Output, in place
#define NR_MODE_PREVIEW 2     // the proxy or the model's output -> the small preview picture
#define NR_MODE_DUMP_BEFORE 3 // frame dump, before the composite: the frame, the proxy, the model's output
#define NR_MODE_DUMP_AFTER 4  // frame dump, after the composite: the result
#define NR_MODE_DILATE 5      // the game's motion vectors -> the same, dilated by depth (DilateMotion)
#define NR_MODE_RANGE_SAMPLE 15 // sparse original and pre-guard NR luminance pairs
#define NR_STATS_INPUT_FIT 12   // one group fits linear input before NR, sharing the prior range history
#define NR_INPUT_TEXELS 9       // 1/W, shoulder, EV, game exposure, scene white EV, mid, bright, frame, key
#define NR_STATS_RANGE 11       // match game shadows, shoulder and bright tail
#define NR_MATCH_RANGE 4u       // composite-only bit in reserved
#define NR_LOCAL_HDR 16u        // HDR protection without a histogram or regional history
#define NR_MODE_SKY 6         // the game's depth -> the control mask: the sky sliders on the sky, 1 elsewhere
#define NR_MODE_UNCOVER 9 // restore scene RGB from UI-corrected pass one
#define NR_MODE_LAYER_SAMPLE 16 // sparse calibration of the unweighted second pass
#define NR_MODE_FOCUS 17 // frozen-scene NR quality comparison
#define NR_MODE_STILL 18 // stationary motion field for independent replay
#define NR_MODE_RESIZE_PASS 19 // independent, UI-free P2 input
#define NR_SPLIT_GRID 8u // layer extraction only, t5 is the resized P2 input
#define NR_FOCUS_COLS 64
#define NR_FOCUS_ROWS 36
#define NR_FOCUS_POINTS (NR_FOCUS_COLS * NR_FOCUS_ROWS)
#define NR_FOCUS_SCORES (NR_FOCUS_POINTS * 16 * 4 * 2)
#define NR_FOCUS_BYTES (NR_FOCUS_POINTS * 16 + 16)
#define NR_LAYER_COLS 32
#define NR_LAYER_ROWS 18
#define NR_MODE_LAYERS 10 // extract only the second model's change
#define NR_MODE_MAT_VIEW 12 // diagnostic plane, called only in BZ_CAPTURE
#define NR_MODE_MATERIAL 11 // derive an external ControlMask from validated current-evaluation RR guides
#define NR_MAT_DIFFUSE 1u
#define NR_MAT_SPECULAR 2u
#define NR_MAT_NORMALS 4u
#define NR_MAT_ROUGHNESS 8u
#define NR_MAT_PACKED 16u
#define NR_MAT_UNSIGNED 32u
#define NR_MAT_HIT 64u
#define NR_MAT_SSS 128u
#define NR_MAT_DEPTH 256u
#define NR_MAT_EFFECT 512u
#define NR_MAT_PRIMARY (NR_MAT_DIFFUSE | NR_MAT_SPECULAR | NR_MAT_NORMALS | NR_MAT_ROUGHNESS)
#define NR_COMBINE_LAYERS 1u // composite-only bits of reserved
#define NR_SHARE_SCENE 2u
#define NR_MODE_UI_PACK 7     // pack display backbuffer proxy and coverage into an FP16 texture
#define NR_MODE_UI_CHECK 8    // same-frame correspondence check, before any display writes

// nr_stats.hlsl
#define NR_STATS_CLEAR 0 // zero the statistics buffer and stamp the frame number into both ends
#define NR_STATS_INPUT 1 // histograms of the frame relative to the white point, and the counts
#define NR_STATS_GAIN 2  // histogram of the brightness change the model made
#define NR_STATS_METER 3   // the scene meter: histogram of the frame's luminance in its own units
#define NR_STATS_RESOLVE 4 // the scene white point from that histogram, eased towards over time; empties the histogram
#define NR_STATS_CAST 5    // the gain pass's frame-wide sums alone (NR_S_GLOBAL), for the composite of the same frame
#define NR_STATS_SPREAD 6  // after the gain or cast pass: the greyish pixels' chroma and tint around their means
#define NR_STATS_STABILIZE 7 // Pure NR+: one group measures the frame and updates the exposure history in u1
#define NR_STATS_LIGHT_FIELD 8 // reference filter in the shader comparison tests
#define NR_STATS_REGIONS 9     // Adaptive: measure and update one overlapping region per group

// NrConstants.flags
#define NR_FLAG_LINEAR_HDR 0x01     // the frame is linear HDR: white point, shoulder, sRGB. Else it is display-encoded
                                    // already and the encode is a copy.
#define NR_FLAG_EXPOSURE 0x02       // the white point is divided by the exposure texture's value (t3): the game's,
                                    // or ours from the scene meter
#define NR_FLAG_AUTO_INPUT 0x04     // t3 contains the automatic input curve for this frame
#define NR_FLAG_ZEBRA 0x10          // the preview marks the shoulder and heavy compression
#define NR_FLAG_PREVIEW_OUTPUT 0x20 // the preview shows the model's output instead of its input
#define NR_FLAG_SCENE_RESET 0x40    // the scene white point jumps to this frame's instead of easing towards it
#define NR_FLAG_DEPTH_INVERTED 0x80 // the game's depth is inverted (DLSS's DepthInverted): 1 nearest, 0 the far end
#define NR_FLAG_SHOW_SKY 0x100      // the composite stripes what counts as sky (Show sky); t0 holds the depth
#define NR_FLAG_SCALED 0x200        // the model works on a smaller copy of the frame (ModelScale): modelWidth x
                                    // modelHeight at the top left of the proxy and of the model's output
#define NR_FLAG_CAST 0x400          // the composite divides the model's white balance out (castColour),
                                    // from the sums the cast pass left in u1
#define NR_FLAG_GRADE 0x800         // manual hue and balance
#define NR_FLAG_BANDS 0x1000        // manual vibrance and selective colour
#define NR_FLAG_UNRESTRICTED 0x2000 // apply the full gain without MaxGainEV
#define NR_FLAG_PURE 0x4000         // 1:1 model RGB instead of the composite
#define NR_FLAG_PROTECT 0x8000      // Pure NR+: Adaptive, optional range matching and manual colour
#define NR_FLAG_STABILIZE 0x80000     // u1 contains the same-frame correction for Pure NR+
#define NR_FLAG_STABLE_SCENE 0x100000 // Adaptive: use scene data to validate history, correct NR gain only
#define NR_FLAG_STABLE_DEPTH 0x200000 // readable depth in t0 for exposure metering and sky compositing
#define NR_FLAG_STABLE_MOTION 0x400000 // stability t4: discount movement relative to camera flow
#define NR_FLAG_GAME_LIGHT 0x800000   // Pure NR+: keep fine NR detail relative to the game's lighting
#define NR_FLAG_NR_SKY 0x1000000     // keep the model's sky and stabilise only NR's relative lighting
#define NR_FLAG_LINEAR_DEPTH 0x2000000   // view-space distance, no device far plane
#define NR_FLAG_RELATIVE_DEPTH 0x4000000 // direction unknown, separate layers without a sky test
#define NR_FLAG_LATE_PQ 0x8000000
#define NR_FLAG_LATE_SCRGB 0x10000000
#define NR_FLAG_LATE_HDR (NR_FLAG_LATE_PQ | NR_FLAG_LATE_SCRGB)
#define NR_FLAG_UI_NATIVE 0x20000000u
#define NR_FLAG_UI_RED 0x40000000u
#define NR_DEPTH_NO_SKY (NR_FLAG_LINEAR_DEPTH | NR_FLAG_RELATIVE_DEPTH)

// Additional scalar history in the exposure UAV. Read back only with periodic statistics.
#define NR_SKY_OFFSET 32  // byte offset after gain and history
#define NR_SKY_WORDS 36   // small diagnostic copy only, never the region histories
#define NR_SKY_FILTER (NR_SKY_OFFSET + 32)     // trend.xy, baseline.xy
#define NR_SKY_CORRECTION (NR_SKY_OFFSET + 48) // correction.xy, usable samples, end tag
#define NR_TONE_FILTER (NR_SKY_OFFSET + 64)    // surface contrast: trend, baseline, input mean, variance
#define NR_DEPTH_HINT (NR_TONE_FILTER + 8) // Adaptive only: layer distribution and its frame, after the camera motion
#define NR_TONE_CORRECTION (NR_SKY_OFFSET + 80) // contrast correction, strength, samples, end tag
#define NR_STABLE_SAMPLES 4096
#define NR_REGION_GLOBAL (NR_SKY_OFFSET + 96) // white step, input step, restart, frame
#define NR_REGION_DIAG (NR_SKY_OFFSET + 112)  // usable, tracked, active, peak correction (1/4096 EV)
#define NR_LAYER_DIAG (NR_SKY_OFFSET + 128)   // valid, tracked, active depth records, cells with >= 3 bands

// Adaptive outputs four floats per band and grid point. The comparison harness also uses
// this space for the older two-float field. Statistics use a different resource.
#define NR_LIGHT_OFFSET (NR_SKY_OFFSET + NR_SKY_WORDS * 4)
#define NR_LIGHT_MAX_COLS 20
#define NR_LIGHT_MAX_ROWS 12

// A foreground lamp and the mountain behind it can occupy the same cell. Keep their
// estimates in separate overlapping log-depth bands. Only the counters go to the CPU.
#define NR_DEPTH_LAYERS 10
#define NR_REGION_CELLS (NR_LIGHT_MAX_COLS * NR_LIGHT_MAX_ROWS)
#define NR_REGION_RECORDS (NR_REGION_CELLS * NR_DEPTH_LAYERS)
#define NR_REGION_BANKS (NR_LIGHT_OFFSET + NR_REGION_RECORDS * 16)
#define NR_REGION_STRIDE 80
#define NR_RANGE_OFFSET (NR_REGION_BANKS + 2 * NR_REGION_RECORDS * NR_REGION_STRIDE)
#define NR_STABILITY_BYTES (NR_RANGE_OFFSET + 48)
#define NR_RANGE_COLS 96u
#define NR_RANGE_ROWS 54u

// Each of the two samples per cell stores the game and NR log luminances.
// This tail is GPU-only. Pass mix weights remain in outWidth/outHeight.
#define NR_RANGE_HEADER 16
#define NR_RANGE_BYTES (NR_RANGE_HEADER + NR_RANGE_COLS * NR_RANGE_ROWS * 16)
inline NR_UINT NrRangeCols(NR_UINT width) { return width / 2u < NR_RANGE_COLS ? width / 2u : NR_RANGE_COLS; }
inline NR_UINT NrRangeRows(NR_UINT height) { return height < NR_RANGE_ROWS ? height : NR_RANGE_ROWS; }

struct NrConstants
{
    NR_UINT mode;      // NR_MODE_* or NR_STATS_*
    NR_UINT width;     // the frame: the game's output size
    NR_UINT height;
    NR_UINT baseX;     // where the frame starts inside the game's Output texture (its output subrect)
    NR_UINT baseY;
    NR_UINT badgeSize; // side of the badge square in the bottom-right corner, in pixels; 0 = no badge
    NR_UINT flags;     // NR_FLAG_*
    NR_UINT frame;     // our frame counter + 1 (never 0): stamps the statistics and the dump

    NR_FLOAT whiteScale; // the white point before the exposure texture: pre-exposure (or 1) times 2^WhiteEV
    NR_FLOAT shoulder;   // Shoulder: where the encode's compression starts, as a fraction of the white point
    NR_FLOAT detail;     // DetailStrength
    NR_FLOAT colour;     // ColourStrength
    NR_FLOAT maxGain;    // MaxGainEV
    NR_FLOAT peak;       // 2^HighlightColour: the top of the display a colour change is shown on, in white points

    NR_UINT part;        // dump: 0 the reduced whole frame, 1 the full-resolution crop from the centre
    NR_UINT scale;       // preview and dump: frame pixels per picture pixel along each axis
    NR_UINT outWidth;    // size written by preview/dump/dilate/sky, or motion subrect for NR_STATS_STABILIZE
    NR_UINT outHeight;

    NR_FLOAT seconds;  // elapsed time for meter resolve or exposure stability (0 starts a fresh history)
    NR_UINT splitX;    // the split screen (Compare): the composite leaves pixels left of this x as DLSS
                       // made them and draws the divider there; 0 = no split (M3)

    // What the game's depth adds (DilateMotion, the sky sliders, Show sky). The dilate pass writes the motion vectors'
    // subrect, the sky pass the depth's (outWidth x outHeight).
    NR_UINT guideWidth; // the depth's subrect: the render resolution
    NR_UINT guideHeight;
    NR_UINT depthBaseX; // where it starts inside the depth texture
    NR_UINT depthBaseY;
    NR_UINT motionBaseX; // where the motion vectors' subrect starts inside theirs
    NR_UINT motionBaseY;
    NR_FLOAT skyTone;      // SkyTone: the control mask's .y on the sky, a factor on LocalTone
    NR_FLOAT skyStructure; // SkyStructure: its .z, a factor on LocalStructure

    // ModelScale (NR_FLAG_SCALED): the size of the model's picture, and how many frame pixels one of its texels spans
    // along each axis (width / modelWidth, height / modelHeight), worked out once on the CPU so that every pass
    // maps between the two the same way. Without the flag: the frame's size, and 1.
    NR_UINT modelWidth;
    NR_UINT modelHeight;
    NR_FLOAT stepX; // NR_STATS_STABILIZE alone: motion vector scales in fractions of the view
    NR_FLOAT stepY;

    // How much of the model's white balance the composite divides out of each pixel's colour (NR_FLAG_CAST):
    // 1 - GlobalColour.
    NR_FLOAT castColour;
    NR_FLOAT statsScale; // fixed-point units per sum: NrStatsScale(modelWidth, modelHeight)
    NR_UINT reservedOutput; // retain the root-constant layout
    NR_FLOAT hueCos;
    NR_FLOAT hueSinScale;
    NR_FLOAT redGain;
    NR_FLOAT blueGain;
    NR_FLOAT vibrance;
    NR_FLOAT foliage;
    NR_FLOAT firelight;
    NR_FLOAT waterSky;
    NR_FLOAT stone;
    NR_FLOAT nrContrast; // Game light: mix from 5x5 detail to contrast relative to the broad lighting field
    NR_UINT lightCols;
    NR_UINT lightRows;
    NR_UINT reserved;
};

#ifdef __cplusplus
static_assert(sizeof(NrConstants) == 192, "NrConstants is passed as root constants: 4-byte scalars, 16-byte multiple");
#define NR_CONSTANTS_DWORDS (uint32_t(sizeof(NrConstants) / 4))

inline void NrSetColour(NrConstants& c, const NrGrade& filters)
{
    c.flags &= ~(NR_FLAG_GRADE | NR_FLAG_BANDS);
    if (!filters.enabled)
        return;
    const NrGrade grade = filters.Resolved();
    if (grade.hue != 0 || grade.warmth != 0 || grade.tint != 0)
    {
        c.flags |= NR_FLAG_GRADE;
        const float radians = grade.hue * (3.14159265f / 180.0f);
        c.hueCos = std::cos(radians);
        c.hueSinScale = std::sin(radians) * 0.57735027f;
        c.redGain = std::exp2(grade.tint + grade.warmth);
        c.blueGain = std::exp2(grade.tint - grade.warmth);
    }
    if (grade.vibrance != 0 || grade.foliage != 0 || grade.firelight != 0 || grade.waterSky != 0 || grade.stone != 0)
    {
        c.flags |= NR_FLAG_BANDS;
        c.vibrance = grade.vibrance;
        c.foliage = grade.foliage;
        c.firelight = grade.firelight;
        c.waterSky = grade.waterSky;
        c.stone = grade.stone;
    }
}
#endif

// The scene meter's buffer: a histogram of the frame's luminance in its own units, 1/8 EV bins from
// -24 to +24 EV; values outside go into the end bins, black and non-finite pixels are left out. The resolve pass
// empties it after reading it, so every frame starts from zero (the buffer is created zeroed). The meter looks at one
// pixel of every NR_METER_STEP x NR_METER_STEP square (nr_stats.hlsl's MeterPixel says which): the middle half of a
// frame's brightness is the same from a sixteenth of its pixels.
#define NR_METER_STEP 4
#define NR_METER_EV_MIN (-24)
#define NR_METER_PER_EV 8
#define NR_METER_BINS 384
#define NR_METER_WORDS NR_METER_BINS

// The statistics buffer (the menu's readouts, and M4's measurements): 32-bit words.
#define NR_HIST_EV_MIN (-16)   // the frame histograms: 1/8 EV bins, -16 to +8 EV relative to the white point
#define NR_HIST_PER_EV 8
#define NR_HIST_BINS 192
#define NR_GAIN_EV_MIN (-4)    // the gain histogram: 1/16 EV bins, -4 to +4 EV
#define NR_GAIN_PER_EV 16
#define NR_GAIN_BINS 128

#define NR_S_TAG_FIRST 0                                // frame + 1 (NrConstants.frame), written by the clear pass
#define NR_S_MAX_HIST 1                                 // largest channel / white point
#define NR_S_LUM_HIST (NR_S_MAX_HIST + NR_HIST_BINS)    // luminance / white point
#define NR_S_GAIN_HIST (NR_S_LUM_HIST + NR_HIST_BINS)   // log2 of the model's luminance / the proxy's
#define NR_S_COUNTS (NR_S_GAIN_HIST + NR_GAIN_BINS)
#define NR_C_PIXELS 0      // pixels the input pass looked at
#define NR_C_NONFINITE 1   // a channel is NaN or infinite
#define NR_C_NEGATIVE 2    // a channel is below zero
#define NR_C_BLACK 3       // largest channel <= 0: no place in the histogram
#define NR_C_BELOW 4       // below the histogram's range
#define NR_C_ABOVE 5       // above it
#define NR_C_SHOULDER 6    // largest channel / white point above Shoulder: compressed by the encode
#define NR_C_HEAVY 7       // compressed by more than 3 EV (the curve's slope below 1/8)
#define NR_C_DARK 8        // the proxy's largest channel below 0.5/255: 0 in 8 bits
#define NR_C_GAIN_PIXELS 9 // pixels the gain pass looked at
#define NR_C_GAIN_LOW 10   // the model's change was below -MaxGainEV, so the composite clamps it
#define NR_C_GAIN_HIGH 11  // above +MaxGainEV
#define NR_C_MAX_BITS 12   // largest finite channel value in the frame, as float bits
#define NR_C_EXPOSURE 13   // the exposure texture's value, as float bits (0 when none)
#define NR_C_WHITE 14      // the white point used, as float bits
#define NR_C_COLOUR 15     // pixels whose chromaticity the model changed by more than 0.05 (sum over R, G, B)
#define NR_COUNTS 16
// The gain pass's sums over the model's picture: what the model does to the frame as a whole, its brightness (each
// pixel weighted by its luminance in the proxy, so that the near black counts for little) and its white balance (each
// weighted by how grey it is, nr_common.hlsli's Greyness), and the colour of what it was given. Signed fixed point,
// statsScale to 1 (int32 bits), the same for every sum and both passes of a frame.
#define NR_S_GLOBAL (NR_S_COUNTS + NR_COUNTS)
#define NR_G_WEIGHT 0   // the luminances themselves
#define NR_G_GAIN 1     // times the model's brightness change in EV (ModelGain, before DetailStrength), held to +-2
#define NR_G_GREY 2     // the greyness weights themselves
#define NR_G_TINT_R 3   // times the model's gain on red over its gain on green, in EV (Tint), held to +-2
#define NR_G_TINT_B 4   // ... and on blue over green
#define NR_G_IN_R 5     // the proxy's linear red, green and blue, unweighted: the colour of the model's input
#define NR_G_IN_G 6
#define NR_G_IN_B 7
// For the white balance as the intercept of a fit of the tint to the greyish pixel's own chroma (nr.hlsl's CastTint):
// the greyness weights times its log2 red over green and blue over green in the proxy (its chroma), from the gain or
// cast pass; then, from the spread pass after it (NR_STATS_SPREAD), the weights times the products of the chroma and
// the tint each less its mean (the sums before over the greyness), so that a picture of one colour sums to nothing
// rather than to a large square less another (in fixed point, the difference of the two was all rounding).
#define NR_G_CHROMA_R 8
#define NR_G_CHROMA_B 9
#define NR_G_RR 10      // chroma R squared, around their means
#define NR_G_RB 11      // chroma R times chroma B
#define NR_G_BB 12      // chroma B squared
#define NR_G_R_TINT_R 13 // chroma R times tint R
#define NR_G_B_TINT_R 14 // chroma B times tint R
#define NR_G_R_TINT_B 15 // chroma R times tint B
#define NR_G_B_TINT_B 16 // chroma B times tint B
#define NR_GLOBALS 17
#define NR_G_SCALE 64.0
#ifdef __cplusplus
// Keep 4K's precision, reducing it only when the sums need the range. With N pixels and G groups, the spread pass's
// guard bounds all 17 sums, including group rounding, by 4*N*scale + 128*G (nr_stats.hlsl). Leave room below INT32_MAX
// for float arithmetic too. At Direct3D's largest 16384x16384 texture this still returns 1, never zero.
inline float NrStatsScale(uint32_t width, uint32_t height)
{
    const double pixels = double(width) * double(height);
    const double groups = double((width + 31) / 32) * double((height + 31) / 32);
    float scale = float(NR_G_SCALE);
    while (4.0 * pixels * scale + 128.0 * groups > 2140000000.0)
        scale *= 0.5f;
    return scale;
}
#endif
// The grey taken for granted as untinted when the white balance is divided out (nr.hlsl's TakeCastOff), as a share of
// the model's picture.
#define NR_GREY_PRIOR (1.0 / 256.0)
// The fit's ridge (nr.hlsl's CastTint), as a spread of chroma in EV: greyish pixels whose chroma spreads much less
// than this give no slope to fit, and the white balance is then their mean tint.
#define NR_GREY_SPREAD 0.1
// How far the fit is trusted to reach grey (nr.hlsl's CastTint): grey's distance from the greyish pixels' mean chroma,
// squared, in units of their spread (d^2), at which the fit's slope counts half towards the white balance. Quake II RTX
// frames lie at 2 to 20; a frame of one saturated colour at about 1700.
#define NR_GREY_REACH 128.0
#define NR_S_INPUT_FIT (NR_S_GLOBAL + NR_GLOBALS) // actual EV and shoulder
#define NR_S_TAG_LAST (NR_S_INPUT_FIT + 2)       // frame + 1 again
#define NR_S_WORDS (NR_S_TAG_LAST + 1)
#ifdef __cplusplus
static_assert(NR_STABILITY_BYTES >= NR_S_WORDS * 4);
#endif

// The frame dump (tools/bzdump.py reads it): NR_DUMP_HEADER_BYTES of words, then four pictures of the frame reduced
// NR_DUMP_SCALE times along each axis, then the same four as a full-resolution crop from the centre, each pixel four
// halves (two words), then a closing word. The pictures: the frame before the composite, the proxy (its alpha: 1 where
// a pixel went into the shoulder, 2 where it was compressed by more than 3 EV, 0 elsewhere; the largest in the square
// for the reduced picture), the model's output, the frame after the composite. The file adds a header of its own in
// front (nr_dx12.cpp, tools/bzdump.py).
#define NR_DUMP_SCALE 4
#define NR_DUMP_CROP 512
#define NR_DUMP_PICTURES 4
#define NR_DUMP_HEADER_BYTES 64
#define NR_D_TAG 0      // frame + 1, written by the pass before the composite; the closing word is frame + 1 again,
                        // written by the pass after it, so both ends match only once the whole copy has landed
#define NR_D_INPUT_FIT 3 // actual EV and shoulder when NR_FLAG_AUTO_INPUT is set
#define NR_D_WHITE 1    // the white point used, as float bits
#define NR_D_EXPOSURE 2 // the exposure texture's value, as float bits (0 when none)

// Range matching only: let NR add light normally up to the scene's bright
// tail AND at least 35% over this pixel's own peak. Above that point the
// slope falls smoothly from 1 towards 0, without clipping the game light.
inline float NrRangePeak(float peak, float original, float tail)
{
    const float local = original * 1.35f;
    const float knee = local > tail ? local : tail;
    if (peak <= knee) return peak;
    const float excess = peak - knee;
    const float room = 0.20f * knee;
    return knee + excess * (room / (room + excess));
}
