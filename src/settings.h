#pragma once

// Settings: one immutable snapshot, published through an atomic pointer, read once per
// evaluation without a lock. dlssnr.ini beside the game's exe (else beside the DLL, see IniPath in nr_dx12.cpp) is
// read at the first Neural Rendering evaluation, and read again whenever it changes (M4). The menu (M3) publishes a new snapshot at every step of a dragged slider
// and writes the changed keys back to the file (settings_write.h), or to its own copy when the file cannot be written
// (SettingsUserPath); the newer of the two is the one read at the next start. Keys the file does not name keep their
// defaults; for the model's own parameters, that is the model's own default.

#include <cstddef>
#include "colour_grade.h"

// A model parameter as the user may have set it. `set` false: not in the file, so the model's own default.
template <typename T> struct Tunable
{
    bool set = false;
    T value {};

    bool operator==(const Tunable&) const = default;
};

enum class InputType : unsigned
{
    Auto = 0,       // trust IsHDR, otherwise require float colour and exposure evidence
    LinearHdr = 1,  // linear HDR: white point, shoulder, sRGB
    ToneMapped = 2, // display-encoded already: the encode is a copy, the composite has no shoulder
};

enum class WhiteSource : unsigned
{
    Exposure = 0, // the game's pre-exposure over its exposure texture (whichever it gives), times 2^WhiteEV
    Manual = 1,   // 2^WhiteEV in the frame's own units
    Scene = 2,    // the scene meter: the frame's middle brightness 2.32 EV below the white point, times 2^WhiteEV
    Auto = 3,     // game exposure texture, scene meter, pre-exposure, then manual EV
};

enum class Preview : unsigned
{
    Off = 0,
    Input = 1,  // what the model sees
    Output = 2, // what the model made, before the composite
};

// How the menu is composited onto the swap chain (M3): by the back buffer's format and the display's mode,
// or as the user says when that guess is wrong.
enum class MenuTheme : unsigned
{
    Dark = 0,  // ImGui's dark colours, a little rounding
    Paper = 1, // warm kraft paper, clay accent
};

enum class MenuColour : unsigned
{
    Auto = 0, // 8-bit: as it is; FP16: scRGB; 10-bit with the display in HDR mode: PQ
    Sdr = 1,  // the back buffer holds display-encoded SDR whatever its format
    Hdr = 2,  // FP16: scRGB at MenuNits; 10-bit: PQ at MenuNits
};

// The model's own parameters. The model reads Preset when it creates its feature and the rest at every evaluation
// (model_config.cpp). Preset changes rebuild the feature; other controls apply at the next evaluation.
struct ModelSettings
{
    Tunable<unsigned> preset;      // Preset: DLSSNR.Hint.Render.Preset
    Tunable<float> intensity;      // Intensity: DLSSNR.Intensity, 0 .. 1 (the model treats more as 1)
    Tunable<unsigned> style;       // Style: DLSSNR.Style, 0 standard, 1 natural, 2 cinematic (the model reads 3+ as 2)
    Tunable<float> localStructure; // LocalStructure: DLSSNR.LocalStructureStrength
    Tunable<float> localTone;      // LocalTone: DLSSNR.LocalToneStrength
    Tunable<float> skinStructure;  // SkinStructure: DLSSNR.SkinStructureStrength, -1 = follow local structure
    Tunable<unsigned> autoMask;    // AutoMask: DLSSNR.UseAutoMask, 0 or 1; skin structure acts only with it on
    Tunable<unsigned> maskBlendMode; // MaskBlendMode: not set = Auto (from the sky/skin sliders), 0..3 by hand; NGX int

    bool operator==(const ModelSettings&) const = default;
};

struct Settings
{
    unsigned generation = 0; // 0 for the built-in defaults, then 1, 2, ... for each read of the file

    bool materialMask = true; // Use available material and effect guides, neutral without them
    bool secondPass = false;
    bool preFG = true;
    float passDetail = 1.0f;
    float passLight = 0.0f;
    float passTone = 0.70f;
    float passStructure = 1.10f;
    float passIntensity = 1.0f;
    unsigned lateNR = 0; // research build: probe only, HDR10, scRGB or SDR
    // An offscreen copy may never be promoted to a write point with an INI override.
    bool enabled = true;       // Enabled: the whole NR pass. 0 = the game runs as if dxgi.dll only forwarded.
    float badgeSeconds = 3.0f; // Badge: the corner square for this many seconds after NR starts; 0 = never.

    ModelSettings model;

    // The HDR encode (M4).
    InputType inputType = InputType::Auto;       // InputType
    WhiteSource whiteSource = WhiteSource::Auto; // WhiteSource: auto, confirmed by the second playtest
    float whiteEV = 0.0f;                        // WhiteEV: -4 .. +4
    float shoulder = 0.70f;                      // Shoulder: 0.50 .. 0.95

    // Pure NR+ is the only output. Older settings are accepted for upgrades.
    float highlightProtection = 50.0f; // Pure NR+ highlight protection, percent
    bool autoWhites = false;        // one-shot request, never stored or read from the INI
    bool adaptive = true;     // regional, depth-aware NR stability
    bool matchRange = true;   // Anchor NR shadows and highlight roll-off to the game
    bool keepHaze = false;    // Optional depth-gated LocalTone mask, never a final RGB blend
    bool nrSky = true;        // Stabilise NR lighting on the sky. Off restores the original sky.
    float detailStrength = 1.0f;   // DetailStrength: 0 .. 2; 0 leaves the frame exactly as DLSS made it
    float colourStrength = 1.0f;   // ColourStrength: 0 .. 2
    NrGrade grade;
    float maxGainEV = 1.0f;        // MaxGainEV: 0 .. 2
    // How much of the model's white balance is kept (nr.hlsl, TakeCastOff): it drifts with the scene (Forza Horizon 6,
    // The Witcher 3's sky). The menu calls it Model white balance.
    float globalColour = 1.0f;     // GlobalColour: 0 .. 1, no adaptive correction by default
    // How far above the white point the model's colour change still goes in at a pixel's own light (nr.hlsl, Shown).
    float highlightColour = 2.0f;  // HighlightColour: 0 .. 6 EV

    // The tuning aids.
    Preview preview = Preview::Off;       // Preview
    bool zebra = true;                    // Zebra

    // File-only diagnostics.
    // DumpEvery off since the defaults were measured (DumpEvery 60 measures again; tools/bzdump.py reads the dumps).
    // StatsLog on while Banana-Zero is being developed: a line every 10 s with the white point, the exposure and the
    // picture's levels, for what the log says about a picture that looks wrong (tools/bzstats.py reads them); the
    // statistics are taken on that one frame only.
    float statsSeconds = 10.0f; // StatsLog: a statistics line every this many seconds; 0 = never
    float dumpSeconds = 0.0f;   // DumpEvery: a frame dump every this many seconds, at most 16; 0 = never

    // The menu (M3), after M4's fields, which stay as they are.
    bool compare = false;                      // Compare: split screen, the original on the left, NR on the right
    float compareSplit = 50.0f;                // CompareSplit: the original's share of the width, 10 .. 90 percent
    unsigned menuKey = 0x23;                   // MenuKey: virtual-key code (keys.h); VK_END. 0 = not bound
    unsigned toggleKey = 0;                    // ToggleKey: NR on and off (A/B)
    unsigned freezeKey = 0;                    // FreezeKey: freeze the frame and open the menu; again = unfreeze
    MenuColour menuColour = MenuColour::Auto;  // MenuColour
    float menuNits = 200.0f;                   // MenuNits: the menu's white on an HDR display, 80 .. 400
    MenuTheme menuTheme = MenuTheme::Paper;    // MenuTheme: dark | paper

    // Model page. These overrides only apply when the game supplies depth.
    bool dilateMotion = false; // DilateMotion: the model gets the motion vectors dilated by depth
    float skyTone = 1.0f;      // SkyTone: Local tone on the sky, as a factor on LocalTone: 0 .. 2; 1 = as elsewhere
    float skyStructure = 1.0f; // SkyStructure: the same for Local structure
    bool showSky = false;      // ShowSky: stripes over what counts as sky (the menu will not store it)

    // Retained for compatibility with older files.
    float modelScale = 100.0f; // ModelScale: the model works on a copy of the frame this many percent of its size
                               // on each side, its change brought back to the full frame: 33.3 .. 100 in the steps
                               // ModelScaleStep gives; 100 = as before

    // Old scale values are retained for rollback. Direct output always needs a 1:1 input.
    float ModelInputPercent() const { return 100.0f; }

    bool operator==(const Settings&) const = default;
};

// ModelScale's sizes, in percent: a third, then each whole percent from 34 to 100, with two thirds in place of 67. The
// menu's slider moves in these steps and holds at the stops, its notches; a typed number and the file's value go to
// the nearest step.
constexpr float kModelScaleThird = 100.0f / 3.0f;
constexpr float kModelScaleTwoThirds = 200.0f / 3.0f;
constexpr float kModelScaleStops[] = { kModelScaleThird, 50.0f, kModelScaleTwoThirds, 80.0f, 100.0f };
float ModelScaleStep(float percent);

// Reads the file (absent is fine: defaults), publishes the snapshot and logs what it read. Returns the snapshot.
Settings SettingsLoad(const wchar_t* iniPath);

// Reads the file again if its time stamp or size changed since the last read; for a background thread. True when a
// new snapshot was published.
bool SettingsReloadIfChanged();

// A copy of the current snapshot, taken whole under a short lock; the defaults until SettingsLoad. Any thread.
Settings SettingsCurrent();

// The menu committed (M3): publishes `settings` as the next generation, as a reload does. Returns what was published.
// Any thread; a few at once are fine.
Settings SettingsPublish(const Settings& settings);

// The menu wrote the file: its new time stamp and size are noted so that SettingsReloadIfChanged does not read our
// own write back (the snapshot already holds it).
void SettingsNoteWritten();

// The path SettingsLoad was given, empty until then. Where the menu writes.
const wchar_t* SettingsPath();

// The menu's own copy of the file, for when it cannot write the one beside the game (a folder the game may not write
// to, a file another program holds, a guard that stops the game replacing files): %LOCALAPPDATA%\Banana-Zero\<the
// game's exe name, without .exe>\dlssnr.ini. With `create` the folders are made if need be. False when there is none.
bool SettingsUserPath(wchar_t* out, size_t size, bool create);

// Whether to read the copy rather than the file beside the game (`beside`, nullptr when there is none): the copy
// exists and was written after it. The menu writes the copy only when it cannot write the file beside the game, and
// starts it from that file, so the newer of the two holds the last settings, made in the menu or by hand.
bool SettingsPreferCopy(const wchar_t* beside, const wchar_t* copy);

// "Enabled 1, Badge 3.0 s; HDR InputType auto, ..." for the log.
void SettingsDescribe(const Settings& settings, char* out, size_t size);

// " Preset 3, Intensity 0.8" (each with a leading space), or " the model's defaults".
void SettingsDescribeModel(const ModelSettings& model, char* out, size_t size);
