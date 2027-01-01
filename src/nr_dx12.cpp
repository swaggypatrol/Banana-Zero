// The Neural Rendering pass. See nr_dx12.h: the pass itself came in M2, the HDR encode, the composite, the statistics
// and the frame dump in M4.
//
// Shape of a frame (all on the game's command list, right after its DLSS evaluation):
//   1. Output UAV -> NPSR; the scene meter        5. model output UAV -> NPSR; the legacy composite
//      (linear HDR only).                            alone requires the fit (nr_fit.hlsl).
//   2. encode: Output -> proxy (RGBA16F), at the  6. Output NPSR -> UAV; composite: the model's change -> Output,
//      frame's size or a smaller subrect.            in place, plus the badge and split divider.
//   3. proxy UAV -> NPSR; typeless guides cloned. 7. every resource back to the state it arrived in.
//   4. the model: Color = proxy, Depth/MVec = the
//      game's (or a typed clone of the whole
//      texture), Output = our model-output texture.
// On the frames the background thread asks for them, the statistics passes run beside 2 and 6 and the frame dump
// beside 6; both are copied into readback buffers that the CPU looks at a few frames later, once the frame numbers
// written at both ends show the copy has landed (no fence, no wait). While the menu shows the preview, the
// preview picture is rendered after 6 and the statistics run whenever the last copy has landed.
//
// At every frame, timestamps around the pass and around the model are resolved into a readback ring the same way,
// for its GPU time (the menu shows it, the log's periodic lines carry it); a slot is read when it comes round again,
// kRing frames later.
//
// Every recording into a game's list ends with a completion marker (WriteBufferImmediate, MARKER_OUT) into a readback
// ring: the marker lands once the GPU has finished everything before it. A descriptor slot is written again only once
// the frame that last used it has landed (else that frame goes without NR), and a retired texture or feature is
// released only once the recording after its retirement has.
//
// Nothing else reads back, waits or allocates per frame; the descriptors come from a ring, the constants are root
// constants. One lock guards the whole state and is only ever tried, never waited for, on the evaluate path: a
// second thread evaluating at the same time skips its frame. A second, small lock guards what the menu is handed of
// the preview; the menu holds it only to copy that out.

#include "nr_dx12.h"
#include "nr_focus.h"
#include <dxgi1_6.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <utility>
#include <vector>

#include "build_hash.h"
#include "freeze.h"
#include "list_state.h"
#include "late_sl.h"
#include "late_pair.h"
#include "nr_observer_gate.h"
thread_local LateScope currentSL{};
#include "log.h"
#include "ngx_hook.h"
#include "nr_fit_shader.h"
#include "nr_warp_shader.h"
#include "nr_frame.h"
#include "nr_output.h"
#include "nr_white.h"
#include "nr_layer_calibration.h"
#include "nr_runtime.h"
#include "nr_schedule.h"
#include "nr_shader.h"
#include "nr_shared.h"
#include "nr_stats_shader.h"
#include "nvsdk_ngx.h"
#include "nr_ngx_inputs.h"
#include "material_inputs.h"
#include "adaptive_inputs.h"
#include "adaptive_pipeline.h"
#include "native_ui.h"
#include "ui_pixels.h"
#include "settings.h"

namespace
{
constexpr int kFeatureNR = 18;
constexpr unsigned kRing = 8;                 // frames whose descriptors and timestamps are kept apart
constexpr uint64_t kNoSource = UINT64_MAX;    // outside the full range of 32-bit NGX handle IDs
constexpr unsigned kMarkers = 64;             // the completion markers' ring (see the top), in recordings
constexpr unsigned kSrvs = 7;                 // one descriptor table: t0-t6, then u0-u2 (nr_shared.h)
constexpr unsigned kUav0 = kSrvs;
constexpr unsigned kUav1 = kSrvs + 1;
constexpr unsigned kUav2 = kSrvs + 2;
constexpr unsigned kTable = kSrvs + 3;
#ifdef BZ_CAPTURE
constexpr unsigned kTablesPerFrame = 26;
#else
constexpr unsigned kTablesPerFrame = 23;
#endif      // last table reserved for late guide alignment
constexpr unsigned kDescriptorsPerFrame = kTable * kTablesPerFrame + AD_DESCRIPTORS;
constexpr uint64_t kEvaluatesBetweenCreates = 30; // the driver's feature slots
constexpr unsigned kMaxCreates = 64;
constexpr uint64_t kFailuresBeforeOff = 600;  // consecutive model failures before NR stops trying
constexpr unsigned kMaxModelLogLines = 200;

constexpr unsigned kStatsSlots = 4;           // the readback ring
constexpr uint64_t kStatsSlotBytes = ((NR_S_WORDS + NR_SKY_WORDS) * 4 + 255) / 256 * 256;
static_assert(NR_SKY_OFFSET + NR_SKY_WORDS * 4 <= NR_S_WORDS * 4);
constexpr uint64_t kStatsLatency = 3;         // frames before a statistics copy is looked at
constexpr uint64_t kStatsGiveUp = 60;         // ... and after which it is written off
constexpr uint64_t kDumpLatency = 8;
constexpr uint64_t kDumpGiveUp = 240;
constexpr unsigned kMaxDumps = 16;            // per process: each is about 25 MB at 4K
constexpr unsigned kPreviewWidth = 768;       // the preview picture's width to aim for: a fifth of a 4K frame
constexpr double kPreviewHold = 0.5;          // seconds the preview is kept after the menu last asked for it
// While the menu shows the preview: its picture and readouts follow separate periodic deadlines. A late frame skips
// missed periods; it never starts an early, shorter interval. Opening or changing the preview starts immediately.
// The log's statistics come when they are due, apart from these.
constexpr double kPreviewSeconds = 1.0 / 30.0;
constexpr double kPanelStatsSeconds = 0.1;
constexpr unsigned kTimestamps = 5;           // start, P1 start/end, end of both models, end of composite
constexpr unsigned kTimingSamples = 16;       // the menu and the log get the median of the last this many
constexpr uint64_t kModelSizeSettle = 60;     // frames a new model size holds before it is logged (ModelScale)
static_assert(kNrPreviewBins == NR_HIST_BINS && kNrPreviewEvMin == NR_HIST_EV_MIN &&
                  kNrPreviewBinsPerEv == NR_HIST_PER_EV,
              "the menu is handed the statistics' own histogram (nr_shared.h)");

constexpr unsigned long long kOurAppId = 0x42414E41ull; // "BANA"
constexpr unsigned long long kOldAppId = 0x24480451ull; // an older tool's, the last resort
constexpr int kSdkVersion = NVSDK_NGX_Version_API;       // 0x15

// ---------------------------------------------------------------------------------------------------------------
// The bridge (bridge/bridge.cpp) and the core exports we need.

using BzLoad = int(__cdecl*)(const wchar_t*);
using BzInit = int(__cdecl*)(unsigned long long, const wchar_t*, void*, int, const void*);
using BzPopulate = int(__cdecl*)(void*);
using BzCreate = int(__cdecl*)(void*, int, void*, void**);
using BzEvaluate = int(__cdecl*)(void*, const void*, void*, void*);
using BzRelease = int(__cdecl*)(void*);
using BzShutdown = int(__cdecl*)(void*);
using BzBuild = const char*(__cdecl*)();

struct Bridge
{
    HMODULE module = nullptr;
    BzLoad load = nullptr;
    BzInit init = nullptr;
    BzPopulate populate = nullptr;
    BzCreate create = nullptr;
    BzEvaluate evaluate = nullptr;
    BzRelease release = nullptr;
    BzShutdown shutdown = nullptr;
    BzBuild build = nullptr;
};

using AllocateParameters = decltype(&NVSDK_NGX_D3D12_AllocateParameters);
using GetCapabilityParameters = decltype(&NVSDK_NGX_D3D12_GetCapabilityParameters);

template <typename Function> Function Proc(HMODULE module, const char* name)
{
    return reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

// ---------------------------------------------------------------------------------------------------------------
// Why a frame was not run. Each reason is counted, and logged the first 20 times, then at every power of two (Logged).

enum Skip
{
    kSkipNone,
    kSkipOff,         // NR is off for this process: a failure earlier, or the core went away
    kSkipDisabled,    // Enabled=0
    kSkipZero,        // zero strength with no other work for the model
    kSkipNoParams,    // the evaluation carried no parameter block
    kSkipNoOutput,    // ... no Output texture
    kSkipNoDepth,
    kSkipNoMotion,
    kSkipGeometry,    // sizes or formats we cannot work with
    kSkipOtherSource, // a second SR/RR handle; NR follows the first
    kSkipBusy,        // another thread is inside NR
    kSkipCreated,     // the model's feature was created this frame; its first evaluation is next frame
    kSkipWaiting,     // a rebuild is due but too soon after the last one
    kSkipTypedLoad,   // the GPU cannot read the Output's format through a UAV, which the in-place composite needs
    kSkipState,       // what the game has bound on this list is not known yet (list_state.h)
    kSkipInFlight,    // the GPU has not finished the frame that last used this frame's descriptors
    kSkipCount
};

const char* const kSkipText[kSkipCount] = {
    "",
    "NR is off",
    "Enabled=0 in dlssnr.ini",
    "DetailStrength=0 with no preview, overlays or diagnostics due",
    "no parameters",
    "no Output in the parameters",
    "no Depth in the parameters",
    "no MotionVectors in the parameters",
    "the frame's geometry or formats",
    "another SR/RR handle; NR follows the first one it saw",
    "another thread was inside NR",
    "the model's feature was created this frame",
    "a rebuild is due but the last creation was fewer than 30 evaluations ago",
    "the GPU cannot load the Output's format through a UAV (typed UAV load), which the in-place composite needs",
    "what the game has bound on this command list is not known yet, so it could not be bound again afterwards",
    "the GPU has not finished the frame that last used this frame's descriptors",
};

// The same, short, for the counts in the log's evaluation lines: a reason logged once may still come every few
// seconds, and a skipped frame is one without NR, which shows.
const char* const kSkipShort[kSkipCount] = {
    "",
    "off",
    "disabled",
    "zero strength",
    "no parameters",
    "no Output",
    "no Depth",
    "no motion vectors",
    "geometry",
    "another handle",
    "busy",
    "feature created",
    "waiting",
    "typed load",
    "list state unknown",
    "GPU behind",
};

const char* ResultName(int result)
{
    switch (unsigned(result))
    {
    case NVSDK_NGX_Result_Success: return "Success";
    case NVSDK_NGX_Result_FAIL_FeatureNotSupported: return "FeatureNotSupported";
    case NVSDK_NGX_Result_FAIL_PlatformError: return "PlatformError";
    case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists: return "FeatureAlreadyExists";
    case NVSDK_NGX_Result_FAIL_FeatureNotFound: return "FeatureNotFound";
    case NVSDK_NGX_Result_FAIL_InvalidParameter: return "InvalidParameter";
    case NVSDK_NGX_Result_FAIL_NotInitialized: return "NotInitialized";
    case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat: return "UnsupportedInputFormat";
    case NVSDK_NGX_Result_FAIL_RWFlagMissing: return "RWFlagMissing";
    case NVSDK_NGX_Result_FAIL_MissingInput: return "MissingInput";
    case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "UnableToInitializeFeature";
    case NVSDK_NGX_Result_FAIL_OutOfDate: return "OutOfDate";
    case NVSDK_NGX_Result_FAIL_OutOfGPUMemory: return "OutOfGPUMemory";
    case NVSDK_NGX_Result_FAIL_UnsupportedFormat: return "UnsupportedFormat";
    case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath: return "UnableToWriteToAppDataPath";
    case NVSDK_NGX_Result_FAIL_UnsupportedParameter: return "UnsupportedParameter";
    case NVSDK_NGX_Result_FAIL_Denied: return "Denied";
    case NVSDK_NGX_Result_FAIL_NotImplemented: return "NotImplemented";
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------------------------
// The reader and dispatch must agree on which SRVs are usable.
using NrNgx::DepthView;
using NrNgx::MotionView;
using NrNgx::TypedFormat;
using NrNgx::ViewFormat;

const char* FormatName(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TYPELESS";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return "R32G32B32A32_TYPELESS";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "R10G10B10A2_TYPELESS";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32_FLOAT_X8X24_TYPELESS";
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_UNORM_X8_TYPELESS";
    case DXGI_FORMAT_R16_TYPELESS: return "R16_TYPELESS";
    case DXGI_FORMAT_R16_FLOAT: return "R16_FLOAT";
    case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
    case DXGI_FORMAT_D16_UNORM: return "D16_UNORM";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16_TYPELESS: return "R16G16_TYPELESS";
    case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
    case DXGI_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    case DXGI_FORMAT_R32G32_TYPELESS: return "R32G32_TYPELESS";
    case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
    default: return nullptr;
    }
}

// "R32_TYPELESS" or "format 39".
void DescribeFormat(DXGI_FORMAT format, char* out, size_t size)
{
    const char* name = FormatName(format);
    if (name != nullptr)
        snprintf(out, size, "%s", name);
    else
        snprintf(out, size, "format %d", int(format));
}

// ---------------------------------------------------------------------------------------------------------------
// Parameter reading and capability inference live in nr_ngx_inputs.h.
unsigned Min(unsigned a, unsigned b) { return a < b ? a : b; }
unsigned Groups(unsigned size, unsigned per) { return (size + per - 1) / per; }

// State.

struct Texture
{
    ID3D12Resource* resource = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    unsigned width = 0;
    unsigned height = 0;
};

// A buffer of ours: in the default heap (the GPU writes it through a UAV; it rests in the COMMON state between
// frames) or in the readback heap (the GPU copies into it; mapped for good, the CPU reads it).
struct Buffer
{
    ID3D12Resource* resource = nullptr;
    const uint8_t* mapped = nullptr;
    uint64_t size = 0;
};

// A feature and the resources its recorded commands may still reference, released once the recording after the one
// it was retired in has landed (Landed).
struct Parked
{
    void* handle = nullptr;
    ID3D12Resource* resources[4] = {};
    uint64_t recording = 0; // g_nr.recordings when it was retired
};

// What the CPU knew about a frame whose statistics or dump it recorded: goes into the log line or the file header.
struct FrameInfo
{
    uint64_t frame = 0; // our frame counter; the GPU's tags are this + 1
    unsigned feature = 0;
    unsigned width = 0;
    unsigned height = 0;
    unsigned modelWidth = 0; // the model's picture (ModelScale)
    unsigned modelHeight = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    unsigned flags = 0; // NrConstants.flags
    bool havePreExposure = false;
    float preExposure = 0.0f;
    float whiteScale = 1.0f;
    bool modelRan = false;
    unsigned generation = 0;
    InputType inputType = InputType::Auto;
    WhiteSource whiteSource = WhiteSource::Exposure;
    float whiteEV = 0.0f;
    float shoulder = 0.0f;
    float detail = 0.0f;
    float colour = 0.0f;
    float maxGain = 0.0f;
    float globalColour = 0.0f;
    bool colourCorrection = false;
};

// The statistics of one frame, handed from the render thread to the background thread that logs them.
struct Sample
{
    FrameInfo info;
    uint32_t words[NR_S_WORDS];
    uint32_t sky[NR_SKY_WORDS];
};
Sample g_sample;
std::atomic<int> g_sampleState { 0 }; // 0: the render thread may fill g_sample. 1: the background thread may read it.

// A frame dump goes Idle -> Recorded (commands in the game's list) -> Ready (the copy has landed; render thread)
// -> Writing -> Idle (background thread). The readback buffer is only read while Writing.
enum DumpState
{
    kDumpIdle,
    kDumpRecorded,
    kDumpReady,
    kDumpWriting,
};

// What changes all at once for the model when it changes (Reset then, so that its history does not blend
// the old input into the new).
struct EncodeKey
{
    InputType inputType = InputType::Auto;
    WhiteSource whiteSource = WhiteSource::Exposure;
    float whiteEV = 0.0f;
    float shoulder = 0.0f;
    bool linear = false;
    bool inverted = false;
    bool lowResMotion = false;
    NrDepth depth = NrDepth::None;
    bool gameTexture = false;

    bool operator==(const EncodeKey&) const = default;
};

struct Nr
{
    // Counts, read by the reporter thread without the lock.
    std::atomic<bool> attempted { false };
    std::atomic<bool> off { false };
    std::atomic<const char*> offReason { nullptr };
    std::atomic<uint64_t> frames { 0 };
    std::atomic<uint64_t> failed { 0 };
    std::atomic<uint64_t> skipped[kSkipCount] = {};
    std::atomic<bool> said[kSkipCount] = {};
    std::atomic<uint64_t> resetsAsked[5] = {}; // the model's history reset asked for, per ResetWhy (NoteReset)
    std::atomic<uint64_t> gameResets { 0 };    // the game's Reset flag on a frame NR ran (NoteGameReset)
    std::atomic<uint64_t> resetsApplied { 0 }; // frames the model was given Reset, for whichever reasons
    std::atomic<const char*> lastSkipDetail { nullptr }; // the last list-state reason logged (CountSkip)
    std::atomic<bool> coreGone { false };

    // Set by the background thread, taken by the render thread.
    std::atomic<bool> statsWanted { false };
    std::atomic<bool> dumpWanted { false };
    std::atomic<int> dumpState { kDumpIdle };

    // Set by the menu (NrPreview): LogClock() of its last call.
    std::atomic<double> previewAskedAt { -1.0e9 };
    // The rest is under g_lock.
    bool settingsLoaded = false;
    bool wasDisabled = false; // skipping the pass left the model's history stale: reset when NR is back
    bool ready = false;
    wchar_t directory[MAX_PATH] = {}; // where dxgi.dll is, with the trailing backslash
    wchar_t dataPath[MAX_PATH] = {};  // what the model's Init_Ext accepted
    ID3D12Device* device = nullptr;
    Bridge bridge;
    ModelCapabilities model;
    HMODULE modelOwner{};  // borrowed from the already loaded model
    bool populated{};
    NrRuntime driverCaps{}, modelStats{};
    unsigned requestedPreset = 0;
    unsigned createdPreset = 0;
    int blendLogged = -1;
    float blendScaleLogged = 0.f;
    NVSDK_NGX_Parameter* createParams = nullptr;
    NVSDK_NGX_Parameter* evalParams = nullptr;
    NVSDK_NGX_Parameter* capability = nullptr; // the core's, for the fallbacks; never destroyed
    bool ownBlocks = false;                   // false: the capability block is used for both
    ID3D12RootSignature* rootSignature = nullptr;
    ID3D12PipelineState* pipeline = nullptr;      // nr.hlsl
    ID3D12PipelineState* statsPipeline = nullptr; // nr_stats.hlsl
    ID3D12PipelineState* fitPipeline = nullptr;   // nr_fit.hlsl
    ID3D12PipelineState* warpPipeline = nullptr;  // lazy, only for a verified distortion tag
    ID3D12DescriptorHeap* heap = nullptr;
    UINT descriptorSize = 0;
    const char* initAttempt = nullptr; // which Init_Ext attempt the model accepted

    // Which DLSS handle NR follows. Atomic since NrSourceReleased runs on the game's thread
    // that releases the handle, which must never wait for the render thread.
    std::atomic<uint64_t> sourceId { kNoSource };

    void* handle = nullptr; // the model's feature
    void* otherPreset = nullptr; // 310.9.16.0 only, same creation size and shared textures
    unsigned createdWidth = 0;
    unsigned createdHeight = 0;
    unsigned creates = 0;
    uint64_t evaluatesSeen = 0; // SR/RR evaluations that reached us with their textures
    uint64_t createdAt = 0;     // evaluatesSeen at the last creation
    bool resetNext = false;     // the next evaluation says Reset
    uint64_t failRun = 0;
    bool haveEncodeKey = false;
    EncodeKey encodeKey;
    DXGI_FORMAT checkedFormat = DXGI_FORMAT_UNKNOWN; // the Output format whose typed UAV loads were checked
    bool typedLoad = false;
    bool checkedDepth = false;
    unsigned typedDepth = 0;

    Texture proxy;
    Texture modelOutput;
    Texture depthClone;  // a typeless guide's typed clone, the whole texture: made when its texture changes size or
    Texture motionClone; // format, none for a typed guide. Rest in COPY_DEST.
    std::vector<Parked> parked;

    // The completion markers (see the top): kMarkers words, each the stamp (recording + 1) of the last recording
    // whose marker went there. Made at the first recording; NR goes off without them.
    Buffer markers;
    uint64_t markersAddress = 0;
    bool markersFailed = false;
    uint64_t recordings = 0;            // recordings into a game's list so far, each ended with a marker
    uint64_t ringRecording[kRing] = {}; // per descriptor slot, the recording of the frame that last used it
    // What each descriptor last had written to it, so that the same view is not made again (Unchanged); valid while
    // `generation` is as it was then. Every texture or buffer of ours made, and the heap, starts a new generation.
    struct Written
    {
        ID3D12Resource* resource;
        DXGI_FORMAT format;
        uint8_t kind; // 0 nothing known, else a ViewKind
        uint64_t generation;
    };
    // Keep the zero-filled descriptor cache out of the initialized data of the singleton.
    inline static Written written[kRing * kDescriptorsPerFrame] = {};
    uint64_t generation = 1;

    // ModelScale: the model's picture as last evaluated (the frame's size, or smaller; 0 before the feature's first
    // evaluation), since which frame, and the size last logged. The fit's three textures (nr_fit.hlsl), at the
    // frame's size so that the slider can move without making them again: made the first frame the model works on a
    // smaller copy, kept until the frame's size changes. They rest in the UAV state.
    unsigned modelWidth = 0;
    unsigned modelHeight = 0;
    uint64_t modelSizeFrame = 0;
    unsigned loggedModelWidth = 0;
    unsigned loggedModelHeight = 0;
    Texture slope;
    Texture value;
    Texture raw;
    bool fitFailed = false;

    // The pass's GPU time, for the menu: timestamps around the pass and around the model, resolved into a readback
    // ring. Shared with the optional budget controller.
    ID3D12QueryHeap* queries = nullptr;
    Buffer timingReadback;      // kRing slots of kTimestamps ticks
    bool timed[kRing] = {};     // the slot was given a frame's timestamps that have not been looked at
    uint64_t lastTick = 0;      // the end of the last frame measured: a slot holding older ticks was not written yet
    double ticksPerMs = 0.0;
    NrBudget::Controller budget;
    unsigned budgetRejected = 0; // one bit per UI / pass-count combination
    int budgetFp16 = -1;
    bool timingFailed = false;
    float passSamples[kTimingSamples] = {};
    float modelSamples[kTimingSamples] = {};
    float extraSamples[kTimingSamples] = {};
    unsigned samples = 0;       // how many of them hold a measurement
    unsigned nextSample = 0;
    float passMs = 0.0f;        // their medians
    float modelMs = 0.0f;

    // What the game's depth adds (DilateMotion, the sky sliders): made the first frame each is wanted and again when
    // the guides change size or format, kept otherwise. Both rest in the UAV state.
    Texture dilated; // the motion vectors dilated by depth, in the motion vectors' own typed format
    Texture mask;    // the control mask: R16G16B16A16_FLOAT, one texel per depth texel
    bool dilatedFailed = false;
    bool maskFailed = false;
    bool saidDepth = false; // what the depth's passes read has been logged

    // Pure NR+ Adaptive history including two alternating banks of per-region statistics.
    Buffer lighting;
    bool lightingFailed = false;
    bool stability = false;
    bool adaptiveDepth = false;
    bool adaptiveMotion = false;
    bool renderScale = false;
    double stabilityClock = 0.0;
    unsigned missingStates = 0;
    bool guideGap = false;

    // Statistics: made the first time the background thread or the preview asks.
    Buffer stats;
    Buffer statsReadback; // kStatsSlots slots of kStatsSlotBytes
    bool statsFailed = false;
    bool statsPending = false;
    NrSchedule panelStatsSchedule; // the next readout and picture deadlines; only completed work advances them
    NrSchedule previewSchedule;
    unsigned previewKind = 0; // requested content; a change restarts both schedules
    bool statsForLog = false; // the copy in flight was asked for by the log; else by the preview alone
    FrameInfo statsInfo;

    // The preview picture: made the first frame the menu asks for it, dropped when it stops asking.
    Texture preview;
    unsigned previewScale = 0;
    unsigned previewGeneration = 0;
    bool previewFailed = false;

    // The scene meter: made the first frame whose white point is the scene's, kept for the rest of the process.
    Texture scene;           // R32_FLOAT curve and history. First texel always holds 1/W. Rests in UAV.
    Buffer meter;            // its histogram (nr_shared.h); rests in COMMON
    bool meterFailed = false;
    bool meterFresh = true;  // the next resolve starts afresh rather than easing from the last value: the first,
                             // and the first after a frame without the meter
    double meterClock = 0.0; // LogClock() of the last metered frame

    // The frame dump: made the first time one is due, and again when the frame's size changes.
    Buffer dump;
    Buffer dumpReadback;
    unsigned dumpWidth = 0;
    unsigned dumpHeight = 0;
    bool dumpFailed = false;
    FrameInfo dumpInfo; // written before dumpState becomes Ready, read by the background thread after

    uint64_t frame = 0; // NR frames recorded
    double badgeUntil = 0.0;
    unsigned badgeSize = 0;
    bool describedFrame = false;
    bool workerStarted = false;
};

Nr g_nr;
SRWLOCK g_lock = SRWLOCK_INIT;
NrObserverGate observers;

// What NrPreview hands the menu. The render thread writes it under g_previewLock (after g_lock, never the other way
// round); the menu holds the lock only to copy it out, so the render thread never waits longer than that copy.
SRWLOCK g_previewLock = SRWLOCK_INIT;
NrPreviewState g_preview = {};

void Off(const char* reason)
{
    g_nr.offReason.store(reason, std::memory_order_relaxed);
    g_nr.off.store(true, std::memory_order_release);
    Log("NR off for the rest of this process: %s", reason);
}

// Whether the nth event of a kind is logged: the first twenty one by one, then the 32nd, 64th, 128th ..., so that one
// that comes every frame adds a line now and then, not one a frame.
bool Logged(uint64_t n) { return n <= 20 || (n & (n - 1)) == 0; }

// Each skip is a frame without NR, which shows: where NR darkens bright surfaces, the game's own picture flashes
// brighter between NR's (GTA V, every few seconds, when each command list's first pass was skipped). So each is
// logged (Logged), with what is known of the list when its state was the reason; the reporter's lines count them by
// reason. `detail` is a string that outlives the call.
void CountSkip(Skip skip, const NrSource& source, ID3D12GraphicsCommandList* list = nullptr,
               const char* detail = nullptr)
{
    const uint64_t n = g_nr.skipped[skip].fetch_add(1, std::memory_order_relaxed) + 1;
    g_nr.said[skip].store(true, std::memory_order_relaxed);
    // A list-state reason other than the last one logged is logged at once, however many came before it.
    const bool newDetail =
        detail != nullptr && g_nr.lastSkipDetail.exchange(detail, std::memory_order_relaxed) != detail;
    if (!Logged(n) && !newDetail)
        return;
    char where[400] = "";
    if (detail != nullptr)
        snprintf(where, sizeof where, "list %p: %s; ", static_cast<void*>(list), detail);
    Log("NR skipped for %s #%u: %s (%s%llu for this reason so far)", source.feature == 13 ? "RR 13" : "SR 1", source.id,
        kSkipText[skip], where, static_cast<unsigned long long>(n));
}

// Why the model's history is thrown away at its next frame: what it shows then starts afresh, which can show too.
enum ResetWhy : unsigned
{
    kResetHandle,
    kResetFeature,
    kResetModelSize,
    kResetEncode,
    kResetBackOn,
    kResetCount
};

const char* const kResetText[kResetCount] = {
    "a new DLSS handle to follow",
    "a different model feature",
    "the model's input size changed (ModelScale)",
    "the model input, guide convention or HDR settings changed",
    "NR is back after a bypass",
};
static_assert(kResetCount == 5, "Nr::resetsAsked holds one counter per ResetWhy");

// Each reason is counted and logged apart (Logged), so that a slider dragged through a hundred steps does not hide a
// reset of another kind; the frames that were actually reset are counted where Run gives the model its Reset. Under
// the lock.
void NoteReset(ResetWhy why)
{
    g_nr.resetNext = true;
    const uint64_t n = g_nr.resetsAsked[why].fetch_add(1, std::memory_order_relaxed) + 1;
    if (Logged(n))
        Log("NR: the model's history is reset at its next frame: %s (%llu times for this reason so far)",
            kResetText[why], static_cast<unsigned long long>(n));
}

// The game's own Reset flag on its DLSS evaluation (a camera cut, a teleport, a loading screen), passed on to the
// model. Under the lock.
void NoteGameReset(uint64_t frame)
{
    const uint64_t n = g_nr.gameResets.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Logged(n))
        Log("NR: the game reset DLSS's history at frame %llu (%llu so far)", static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(n));
}

// The model's own log lines, through the logging callback of the FeatureCommonInfo we hand its Init_Ext. Capped:
// a model that logs per frame would otherwise put the evaluate path into the file.
std::atomic<unsigned> g_modelLogLines { 0 };

void NVSDK_CONV OnModelLog(const char* message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature)
{
    const unsigned line = g_modelLogLines.fetch_add(1, std::memory_order_relaxed);
    if (line > kMaxModelLogLines)
        return;
    if (line == kMaxModelLogLines)
    {
        Log("model: (further model log lines are dropped)");
        return;
    }
    size_t length = message != nullptr ? strlen(message) : 0;
    while (length > 0 && (message[length - 1] == '\n' || message[length - 1] == '\r'))
        --length;
    Log("model[%d]: %.*s", int(level), int(length), message != nullptr ? message : "");
}

// ---------------------------------------------------------------------------------------------------------------
// Initialisation: settings, bridge, model, Init_Ext ladder, parameter blocks, D3D12 objects. Once; any failure
// turns NR off.

bool ModuleDirectory(wchar_t* out, size_t size)
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&NrAfterEvaluate), &self))
        return false;
    const DWORD length = GetModuleFileNameW(self, out, DWORD(size));
    if (length == 0 || length >= size)
        return false;
    wchar_t* slash = wcsrchr(out, L'\\');
    if (slash == nullptr)
        return false;
    slash[1] = L'\0';
    return true;
}

// Path = directory + name, if it fits.
bool Join(const wchar_t* directory, const wchar_t* name, wchar_t* out, size_t size)
{
    if (wcslen(directory) + wcslen(name) + 1 > size)
        return false;
    wcscpy_s(out, size, directory);
    wcscat_s(out, size, name);
    return true;
}

bool FileExists(const wchar_t* path)
{
    const DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Where dlssnr.ini is: beside the game's exe, else beside this DLL. The two are one folder unless a loader runs the
// DLLs from elsewhere: REFramework runs every DLL of the game's folder from copies in a _storage_ folder, where an
// ini put in the game's folder was not seen. With the file in neither, beside the exe, where the menu then writes it.
bool IniBeside(wchar_t* out, size_t size)
{
    wchar_t directory[MAX_PATH];
    wchar_t beside[MAX_PATH];
    bool haveExe = false;
    const DWORD length = GetModuleFileNameW(nullptr, directory, MAX_PATH);
    wchar_t* slash = length != 0 && length < MAX_PATH ? wcsrchr(directory, L'\\') : nullptr;
    if (slash != nullptr)
    {
        slash[1] = L'\0';
        haveExe = Join(directory, L"dlssnr.ini", out, size);
    }
    if (haveExe && FileExists(out))
        return true;
    if (ModuleDirectory(directory, MAX_PATH) && Join(directory, L"dlssnr.ini", beside, MAX_PATH) &&
        (!haveExe || FileExists(beside)))
        return wcscpy_s(out, size, beside) == 0;
    return haveExe;
}

// The file to read: the one above, or the menu's own copy when the menu could not write that one and wrote the copy
// after it (settings.h, SettingsUserPath).
bool IniPath(wchar_t* out, size_t size)
{
    const bool beside = IniBeside(out, size);
    wchar_t copy[MAX_PATH];
    if (!SettingsUserPath(copy, MAX_PATH, false) || !SettingsPreferCopy(beside ? out : nullptr, copy))
        return beside;
    if (beside)
        Log("the menu's copy %ls was written after %ls, so it is the one read", copy, out);
    return wcscpy_s(out, size, copy) == 0;
}

// %LOCALAPPDATA%\Banana-Zero\<name>, created if need be. False if it cannot be made.
bool LocalFolder(const wchar_t* name, wchar_t* out, size_t size)
{
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", out, DWORD(size));
    if (length == 0 || length >= size || wcscat_s(out, size, L"\\Banana-Zero") != 0)
        return false;
    CreateDirectoryW(out, nullptr);
    if (wcscat_s(out, size, L"\\") != 0 || wcscat_s(out, size, name) != 0)
        return false;
    CreateDirectoryW(out, nullptr);
    const DWORD attributes = GetFileAttributesW(out);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool LoadBridge()
{
    wchar_t path[MAX_PATH];
    if (!Join(g_nr.directory, L"banana.nvngx.dll", path, MAX_PATH))
        return false;
    Bridge& b = g_nr.bridge;
    b.module = LoadLibraryW(path);
    if (b.module == nullptr)
    {
        Log("NR: %ls did not load (%lu)", path, GetLastError());
        return false;
    }
    b.load = Proc<BzLoad>(b.module, "bz_load");
    b.init = Proc<BzInit>(b.module, "bz_init");
    b.populate = Proc<BzPopulate>(b.module, "bz_populate");
    b.create = Proc<BzCreate>(b.module, "bz_create");
    b.evaluate = Proc<BzEvaluate>(b.module, "bz_evaluate");
    b.release = Proc<BzRelease>(b.module, "bz_release");
    b.shutdown = Proc<BzShutdown>(b.module, "bz_shutdown");
    b.build = Proc<BzBuild>(b.module, "bz_build");
    if (b.load == nullptr || b.init == nullptr || b.populate == nullptr || b.create == nullptr ||
        b.evaluate == nullptr || b.release == nullptr || b.shutdown == nullptr || b.build == nullptr)
    {
        Log("NR: %ls lacks the bz_* exports; it is not our bridge", path);
        return false;
    }
    const char* build = b.build();
    if (build == nullptr || strcmp(build, BUILD_HASH) != 0)
    {
        Log("NR: the bridge is build %s, dxgi.dll is build %s; the two must come from one build", build ? build : "?",
            BUILD_HASH);
        return false;
    }
    Log("NR: bridge %ls, build %s", path, build);
    return true;
}

bool LoadModel()
{
    wchar_t path[MAX_PATH];
    if (!Join(g_nr.directory, L"nvngx_dlssnr.dll", path, MAX_PATH))
        return false;
    const int found = g_nr.bridge.load(path);
    if (found < 0)
    {
        Log("NR: the model %ls did not load (%lu)", path, GetLastError());
        return false;
    }
    if (found != 63)
    {
        Log("NR: the model %ls lacks entry points (mask 0x%X of 0x3F)", path, unsigned(found));
        return false;
    }
    g_nr.model = ModelInspectFile(path);
    g_nr.modelOwner = g_nr.model.Known() ? GetModuleHandleW(path) : nullptr;
    const ModelCapabilities& caps = g_nr.model;
    Log("NR: model %ls, version %u.%u.%u.%u, its six D3D12 entry points found; %s", path,
        caps.major, caps.minor, caps.build, caps.revision,
        caps.KnownMulti() ? "known 310.9.16.0: presets 1 HT / 2 CC Small FP8, DLL default 2, MaskBlendMode 0..3"
        : caps.Legacy()   ? "known 310.8.0.0: preset 1 HT, DLL default 1, legacy mask behavior"
                          : "unknown version: DLL defaults; controls only from what its content shows");
    if (!caps.Known())
        Log("NR: model content%s: WEIGHTS_HT %s, WEIGHTS_CC_SMALL_FP8 %s, DLSSNR.MaskBlendMode %s -> preset choice %s, "
            "blend mode %s (unverified profile)", caps.probed ? "" : " could not be inspected",
            caps.weightsHt ? "yes" : "no", caps.weightsCcSmall ? "yes" : "no", caps.maskBlendKey ? "yes" : "no",
            caps.MultiPreset() ? "on" : "off", caps.MaskBlend() ? "on" : "off");
    return true;
}

// The model's Init_Ext, our way first, then an older tool's way item by item. Records what worked.
bool InitModel()
{
    wchar_t ourData[MAX_PATH] = {};
    const bool haveOurData = LocalFolder(L"ngx", ourData, MAX_PATH);
    wchar_t temp[MAX_PATH] = {};
    const DWORD tempLength = GetTempPathW(MAX_PATH, temp);
    if (tempLength == 0 || tempLength >= MAX_PATH)
        temp[0] = L'\0';
    if (!haveOurData)
        Log("NR: could not make %%LOCALAPPDATA%%\\Banana-Zero\\ngx; using %ls", temp);
    const wchar_t* ours = haveOurData ? ourData : temp;

    // Zeroed as the header lays it out, plus our log callback so the model's own lines land in dlssnr.log.
    static NVSDK_NGX_FeatureCommonInfo withLog = {};
    withLog.LoggingInfo.LoggingCallback = &OnModelLog;
    withLog.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    withLog.LoggingInfo.DisableOtherLoggingSinks = true;
    static const NVSDK_NGX_FeatureCommonInfo zeroed = {};

    struct Attempt
    {
        const char* name;
        unsigned long long appId;
        const wchar_t* dataPath;
        const void* info;
    };
    const Attempt attempts[] = {
        { "own app id, own data dir, zeroed info with our log callback", kOurAppId, ours, &withLog },
        { "own app id, own data dir, zeroed info", kOurAppId, ours, &zeroed },
        { "old app id, own data dir, zeroed info", kOldAppId, ours, &zeroed },
        { "old app id, %TEMP%, zeroed info", kOldAppId, temp, &zeroed },
        { "old app id, %TEMP%, the core's capability block as the 5th argument", kOldAppId, temp, g_nr.capability },
    };
    for (const Attempt& attempt : attempts)
    {
        if (attempt.info == nullptr || attempt.dataPath[0] == L'\0')
            continue;
        const int result = g_nr.bridge.init(attempt.appId, attempt.dataPath, g_nr.device, kSdkVersion, attempt.info);
        Log("NR: Init_Ext(%s, app id 0x%llX, %ls) -> 0x%08X %s", attempt.name, attempt.appId, attempt.dataPath,
            unsigned(result), ResultName(result));
        if (result == NVSDK_NGX_Result_Success)
        {
            g_nr.initAttempt = attempt.name;
            wcscpy_s(g_nr.dataPath, MAX_PATH, attempt.dataPath);
            return true;
        }
    }
    Log("NR: the model refused every Init_Ext attempt");
    return false;
}

// Our own blocks from the core's AllocateParameters; the capability block if that is not to be had.
bool MakeBlocks(HMODULE core)
{
    const auto allocate = Proc<AllocateParameters>(core, "NVSDK_NGX_D3D12_AllocateParameters");
    NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_NotImplemented;
    if (allocate != nullptr)
    {
        result = allocate(&g_nr.createParams);
        if (result == NVSDK_NGX_Result_Success)
            result = allocate(&g_nr.evalParams);
    }
    if (result == NVSDK_NGX_Result_Success && g_nr.createParams != nullptr && g_nr.evalParams != nullptr)
    {
        g_nr.ownBlocks = true;
        Log("NR: two parameter blocks of our own from the core's AllocateParameters");
    }
    else
    {
        Log("NR: AllocateParameters -> 0x%08X %s; falling back to the core's capability block", unsigned(result),
            allocate != nullptr ? ResultName(int(result)) : "(not exported)");
        if (g_nr.capability == nullptr)
            return false;
        g_nr.createParams = g_nr.capability;
        g_nr.evalParams = g_nr.capability;
        g_nr.ownBlocks = false;
    }
    // The model publishes its own callbacks into a block; both blocks get them.
    const int populated = g_nr.bridge.populate(g_nr.createParams);
    g_nr.populated = populated == NVSDK_NGX_Result_Success;
    const int populatedEval = g_nr.createParams != g_nr.evalParams ? g_nr.bridge.populate(g_nr.evalParams) : populated;
    Log("NR: PopulateParameters_Impl -> 0x%08X %s (create block), 0x%08X %s (evaluate block)", unsigned(populated),
        ResultName(populated), unsigned(populatedEval), ResultName(populatedEval));
    return true;
}

// The stats API reports a model-wide allocation. A second feature changes
// the number on BOTH blocks. Snapshot only on creation, never once per frame.
void SnapshotModelStats(const char* reason)
{
    g_nr.modelStats = {};
    if (!g_nr.ownBlocks || !g_nr.populated || !g_nr.modelOwner) return;
    const auto r = ReadNrStats(g_nr.createParams, g_nr.modelOwner);
    g_nr.modelStats = r;
    Log("NR runtime: %s statsKnown=%d result=0x%08X bytesKnown=%d bytes=%llu opt=%d dev=%d",
        reason, int(r.statsKnown), r.stats, int(r.bytesKnown), r.bytes, r.opt, r.dev);
}

bool MakePipelineState(const void* bytecode, size_t size, ID3D12PipelineState** out, const char* what)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline = {};
    pipeline.pRootSignature = g_nr.rootSignature;
    pipeline.CS.pShaderBytecode = bytecode;
    pipeline.CS.BytecodeLength = size;
    const HRESULT hr = g_nr.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(out));
    if (FAILED(hr))
    {
        Log("NR: CreateComputePipelineState(%s) failed 0x%08lX", what, static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

// One root signature for the three shaders: the constants (b0), then one table of seven SRVs and three UAVs
// (nr_shared.h).
bool MakePipeline()
{
    const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = d3d12 != nullptr ? Proc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(d3d12, "D3D12SerializeRootSignature")
                                            : nullptr;
    if (serialize == nullptr)
    {
        Log("NR: D3D12SerializeRootSignature is not to be had from d3d12.dll");
        return false;
    }

    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kSrvs;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kTable - kSrvs;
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

    // Version 1.0: every descriptor volatile, so a slot a pass does not use may hold a null descriptor, and the
    // table can name a texture that is in another state while the pass that runs does not read it.
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(hr))
    {
        Log("NR: root signature serialisation failed 0x%08lX%s%s", static_cast<unsigned long>(hr),
            error != nullptr ? ": " : "", error != nullptr ? static_cast<const char*>(error->GetBufferPointer()) : "");
        if (error != nullptr)
            error->Release();
        return false;
    }
    hr = g_nr.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&g_nr.rootSignature));
    blob->Release();
    if (FAILED(hr))
    {
        Log("NR: CreateRootSignature failed 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    if (!MakePipelineState(nr_cso, sizeof nr_cso, &g_nr.pipeline, "nr.hlsl") ||
        !MakePipelineState(nr_stats_cso, sizeof nr_stats_cso, &g_nr.statsPipeline, "nr_stats.hlsl") ||
        !MakePipelineState(nr_fit_cso, sizeof nr_fit_cso, &g_nr.fitPipeline, "nr_fit.hlsl"))
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC heap = {};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kRing * kDescriptorsPerFrame;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_nr.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&g_nr.heap));
    if (FAILED(hr))
    {
        Log("NR: CreateDescriptorHeap failed 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    g_nr.descriptorSize = g_nr.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ++g_nr.generation;
    return true;
}

bool Initialise(ID3D12GraphicsCommandList* list)
{
    if (!ModuleDirectory(g_nr.directory, MAX_PATH))
    {
        Log("NR: could not find our own directory (%lu)", GetLastError());
        return false;
    }
    if (g_nr.device == nullptr && FAILED(list->GetDevice(IID_PPV_ARGS(&g_nr.device))))
    {
        Log("NR: the command list has no device");
        return false;
    }
    const HMODULE core = NgxCoreModule();
    if (core == nullptr)
    {
        Log("NR: no patched core");
        return false;
    }
    const auto getCapability = Proc<GetCapabilityParameters>(core, "NVSDK_NGX_D3D12_GetCapabilityParameters");
    if (getCapability != nullptr && getCapability(&g_nr.capability) != NVSDK_NGX_Result_Success)
        g_nr.capability = nullptr;
    const auto caps = ReadNrCaps(g_nr.capability);
    g_nr.driverCaps = caps;
    Log("NR driver registry: available=%d needsUpdate=%d minimum=%d.%d initKnown=%d init=0x%08X (advisory)",
        caps.available, caps.update, caps.major, caps.minor, int(caps.initKnown), caps.init);

    if (!LoadBridge() || !LoadModel() || !InitModel() || !MakeBlocks(core) || !MakePipeline())
        return false;
    if (g_nr.coreGone.load(std::memory_order_acquire))
    {
        Log("NR: the core went away during initialisation");
        return false;
    }
    Log("NR ready: Init_Ext with %s, data dir %ls, %s", g_nr.initAttempt, g_nr.dataPath,
        g_nr.ownBlocks ? "own parameter blocks" : "the core's capability block");
    return true;
}

// Query once on the D3D12 device already owned by this renderer. No probes on
// the game's textures. Drivers without OPTIONS3 stay on the conservative path.
unsigned SupportedDepthViews()
{
    if (!g_nr.device || g_nr.checkedDepth)
        return g_nr.typedDepth;
    g_nr.checkedDepth = true;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    if (SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof options)) &&
        options.CastingFullyTypedFormatSupported)
    {
        for (DXGI_FORMAT d : { DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                               DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D16_UNORM })
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT s{};
            s.Format = DepthView(d, NrNgx::DepthBit(d));
            constexpr unsigned required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
            if (SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s)) &&
                (unsigned(s.Support1) & required) == required)
                g_nr.typedDepth |= NrNgx::DepthBit(d);
        }
    }
    Log("NR: typed depth support mask 0x%x (D32=1 D32S8=2 D24S8=4 D16=8)", g_nr.typedDepth);
    return g_nr.typedDepth;
}

// Whether the GPU can load the Output's format through a UAV, as the in-place composite does. The formats DLSS
// outputs are all in D3D12's optional typed-UAV-load set or queried one by one; the answer is logged once per format.
bool TypedLoadSupported(DXGI_FORMAT view)
{
    if (view != g_nr.checkedFormat)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {};
        support.Format = view;
        g_nr.typedLoad =
            SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
            (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
        g_nr.checkedFormat = view;
        char name[32];
        DescribeFormat(view, name, sizeof name);
        Log("NR: typed UAV loads of %s: %s", name, g_nr.typedLoad ? "supported" : "not supported; NR stands down");
    }
    return g_nr.typedLoad;
}

// ---------------------------------------------------------------------------------------------------------------
// Textures, buffers and the model's feature.

bool MakeTexture(Texture* texture, DXGI_FORMAT format, unsigned width, unsigned height, D3D12_RESOURCE_FLAGS flags,
                 D3D12_RESOURCE_STATES state, const char* what)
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
    desc.Flags = flags;
    ID3D12Resource* resource = nullptr;
    const HRESULT hr =
        g_nr.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr))
    {
        char name[32];
        DescribeFormat(format, name, sizeof name);
        Log("NR: could not create the %s texture (%s %ux%u): 0x%08lX", what, name, width, height,
            static_cast<unsigned long>(hr));
        return false;
    }
    *texture = { resource, format, width, height };
    ++g_nr.generation;
    return true;
}

// A default-heap buffer (UAV, created COMMON) or a readback buffer (created COPY_DEST, mapped for good).
bool MakeBuffer(Buffer* buffer, D3D12_HEAP_TYPE type, uint64_t size, const char* what)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const bool readback = type == D3D12_HEAP_TYPE_READBACK;
    const bool upload = type == D3D12_HEAP_TYPE_UPLOAD;
    desc.Flags = (readback || upload) ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* resource = nullptr;
    HRESULT hr = g_nr.device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, readback ? D3D12_RESOURCE_STATE_COPY_DEST : upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&resource));
    if (FAILED(hr))
    {
        Log("NR: could not create the %s buffer (%llu bytes): 0x%08lX", what, static_cast<unsigned long long>(size),
            static_cast<unsigned long>(hr));
        return false;
    }
    void* mapped = nullptr;
    if (readback || upload)
    {
        const D3D12_RANGE all = { 0, upload?0:SIZE_T(size) };
        hr = resource->Map(0, &all, &mapped);
        if (FAILED(hr))
        {
            Log("NR: could not map the %s buffer: 0x%08lX", what, static_cast<unsigned long>(hr));
            resource->Release();
            return false;
        }
    }
    *buffer = { resource, static_cast<const uint8_t*>(mapped), size };
    ++g_nr.generation;
    return true;
}

void DropBuffer(Buffer* buffer)
{
    if (buffer->resource != nullptr)
    {
        if (buffer->mapped != nullptr)
        {
            const D3D12_RANGE nothingWritten = { 0, 0 };
            buffer->resource->Unmap(0, &nothingWritten);
        }
        buffer->resource->Release();
    }
    *buffer = {};
}

bool Used(const Parked& p)
{
    if (p.handle != nullptr)
        return true;
    for (ID3D12Resource* r : p.resources)
    {
        if (r != nullptr)
            return true;
    }
    return false;
}

void Unpark(Parked* p)
{
    if (p->handle != nullptr)
    {
        const int result = g_nr.bridge.release(p->handle);
        Log("NR: released a retired feature -> 0x%08X %s", unsigned(result), ResultName(result));
    }
    for (ID3D12Resource* r : p->resources)
    {
        if (r != nullptr)
            r->Release();
    }
    *p = {};
}

// Whether the GPU has finished `recording` (see the top): its marker, or a later recording's in the same word, has
// landed. A recording whose list was never executed is counted as finished once one kMarkers later has landed.
bool Landed(uint64_t recording)
{
    if (g_nr.markers.mapped == nullptr)
        return false;
    const uint32_t stamp = uint32_t(recording + 1);
    const uint32_t got = reinterpret_cast<const volatile uint32_t*>(g_nr.markers.mapped)[recording % kMarkers];
    return int32_t(got - stamp) >= 0;
}

// The markers' readback ring, made at the first recording into a game's list: from its device, as the freeze may
// record before NR is initialised. False when it cannot be had; NR then goes off.
bool EnsureMarkers(ID3D12GraphicsCommandList* list)
{
    if (g_nr.markers.resource != nullptr)
        return true;
    if (g_nr.markersFailed)
        return false;
    g_nr.markersFailed = true; // until it is in place
    if (g_nr.device == nullptr && FAILED(list->GetDevice(IID_PPV_ARGS(&g_nr.device))))
        return false;
    if (!MakeBuffer(&g_nr.markers, D3D12_HEAP_TYPE_READBACK, kMarkers * 4, "completion markers"))
        return false;
    g_nr.markersAddress = g_nr.markers.resource->GetGPUVirtualAddress();
    g_nr.markersFailed = false;
    return true;
}

// Ends a recording into the game's list with its marker. False when the list cannot write one.
bool MarkRecording(ID3D12GraphicsCommandList* list)
{
    ID3D12GraphicsCommandList2* two = nullptr;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&two))) || two == nullptr)
        return false;
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker = { g_nr.markersAddress + (g_nr.recordings % kMarkers) * 4,
                                                          uint32_t(g_nr.recordings + 1) };
    const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    two->WriteBufferImmediate(1, &marker, &mode);
    two->Release();
    ++g_nr.recordings;
    return true;
}

// Retires a feature and the resources its recorded commands may still reference, until the recording after this one
// has landed: by then the menu's own list, which may draw the preview at the Present between the two, is done too.
void Park(void* handle, ID3D12Resource* const* resources, unsigned count)
{
    Parked p;
    p.handle = handle;
    for (unsigned i = 0; i < count && i < 4; ++i)
        p.resources[i] = resources[i];
    p.recording = g_nr.recordings;
    if (Used(p))
        g_nr.parked.push_back(p);
}

// The fit's textures, when the frame's size changes.
void DropFit()
{
    if (g_nr.slope.resource == nullptr && g_nr.value.resource == nullptr && g_nr.raw.resource == nullptr)
        return;
    ID3D12Resource* const resources[3] = { g_nr.slope.resource, g_nr.value.resource, g_nr.raw.resource };
    Park(nullptr, resources, 3);
    g_nr.slope = {};
    g_nr.value = {};
    g_nr.raw = {};
}

void CancelFocus();
// Both features and their shared textures, for a new frame size or an uncached rebuild.
void ParkCurrent()
{
    CancelFocus();
    ID3D12Resource* const resources[2] = { g_nr.proxy.resource, g_nr.modelOutput.resource };
    Park(g_nr.handle, resources, 2);
    g_nr.handle = nullptr;
    Park(g_nr.otherPreset, nullptr, 0);
    g_nr.otherPreset = nullptr;
    g_nr.proxy = {};
    g_nr.modelOutput = {};
    g_nr.budget = {};
    g_nr.budgetRejected = 0;
    g_nr.modelWidth = 0;
    g_nr.modelHeight = 0;
    DropFit();
}

void ReleaseParked()
{
    for (size_t i = 0; i < g_nr.parked.size();)
    {
        if (Landed(g_nr.parked[i].recording + 1))
        {
            Unpark(&g_nr.parked[i]);
            g_nr.parked[i] = g_nr.parked.back();
            g_nr.parked.pop_back();
        }
        else
            ++i;
    }
}

// A texture of ours at this format and size: kept while they stay, made again when they change (the old one parked
// for the command lists still in flight). One that cannot be made is not tried again. The depth's textures (the
// dilated motion vectors, the control mask) rest in the UAV state; what wants one that cannot be made does nothing.
bool EnsureGuide(Texture* texture, DXGI_FORMAT format, unsigned width, unsigned height, bool* failed, const char* what,
                 D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
{
    if (texture->resource != nullptr && texture->format == format && texture->width == width &&
        texture->height == height)
        return true;
    if (*failed)
        return false;
    if (texture->resource != nullptr)
    {
        ID3D12Resource* const old[1] = { texture->resource };
        Park(nullptr, old, 1);
        *texture = {};
    }
    if (!MakeTexture(texture, format, width, height, flags, state, what))
    {
        *failed = true;
        return false;
    }
    return true;
}

// The typed clone of a typeless guide, as large as the game's texture: the whole of it is copied (Clone), as a
// depth-stencil texture must be (CopyTextureRegion), and the game's subrect is read where it lies in the clone. A
// typed guide needs none, and a clone it had is parked. Each frame, so that the clone follows the texture when the
// game makes it again at another size (a new render resolution). False when it cannot be made.
bool EnsureClone(Texture* clone, const D3D12_RESOURCE_DESC& guide, const char* what)
{
    const DXGI_FORMAT typed = TypedFormat(guide.Format);
    if (typed == guide.Format)
    {
        if (clone->resource != nullptr)
        {
            ID3D12Resource* const old[1] = { clone->resource };
            Park(nullptr, old, 1);
            *clone = {};
        }
        return true;
    }
    bool failed = false;
    return EnsureGuide(clone, typed, unsigned(guide.Width), guide.Height, &failed, what, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
}

void DescribeFrame(const Frame& f)
{
    char output[32], depth[32], motion[32], exposure[96], render[48], preExposure[32];
    DescribeFormat(f.outputDesc.Format, output, sizeof output);
    DescribeFormat(f.depthDesc.Format, depth, sizeof depth);
    DescribeFormat(f.motionDesc.Format, motion, sizeof motion);
    if (f.exposure != nullptr)
    {
        char format[32];
        DescribeFormat(f.exposureDesc.Format, format, sizeof format);
        snprintf(exposure, sizeof exposure, "%s %ux%u%s", format, unsigned(f.exposureDesc.Width),
                 f.exposureDesc.Height, f.exposureView == DXGI_FORMAT_UNKNOWN ? " (not a readable scalar exposure)" : "");
    }
    else
        snprintf(exposure, sizeof exposure, "absent");
    if (f.renderSubrectGiven)
        snprintf(render, sizeof render, "given, %ux%u", f.inputs.renderWidth, f.inputs.renderHeight);
    else
        snprintf(render, sizeof render, "%s %ux%u", f.inputs.inferredRender ? "inferred" : "creation",
                 f.inputs.renderWidth, f.inputs.renderHeight);
    if (f.havePreExposure)
        snprintf(preExposure, sizeof preExposure, "%.4g", double(f.preExposure));
    else
        snprintf(preExposure, sizeof preExposure, "absent");
    Log("NR frame: Output %s %ux%u, frame %ux%u at %u,%u; Depth %s %ux%u, subrect %ux%u at %u,%u%s; MVec %s %ux%u, "
        "subrect %ux%u at %u,%u%s, scale %.4g %.4g, %s; render subrect %s; %s%s; pre-exposure %s; exposure texture %s",
        output, unsigned(f.outputDesc.Width), f.outputDesc.Height, f.width, f.height, f.baseX, f.baseY, depth,
        unsigned(f.depthDesc.Width), f.depthDesc.Height, f.guideWidth, f.guideHeight, f.depthBaseX, f.depthBaseY,
        TypedFormat(f.depthDesc.Format) != f.depthDesc.Format ? " (typeless: cloned typed)" : "", motion,
        unsigned(f.motionDesc.Width), f.motionDesc.Height, f.motionWidth, f.motionHeight, f.motionBaseX, f.motionBaseY,
        TypedFormat(f.motionDesc.Format) != f.motionDesc.Format ? " (typeless: cloned typed)" : "", double(f.mvScaleX),
        double(f.mvScaleY), f.lowResMotion ? "render resolution" : "display resolution", render, f.hdr ? "HDR" : "SDR",
        f.depthInverted ? ", depth inverted" : "", preExposure, exposure);
}

// Creates the model's feature for this frame's size, and the textures that go with it. Records into the game's
// list, so the frame that creates does not evaluate. False turns NR off.
bool CreateFeature(ID3D12GraphicsCommandList* list, const Frame& f, const ModelSettings& model)
{
    if (g_nr.creates >= kMaxCreates)
    {
        Off("the model's feature has been created 64 times; stopping to protect the driver's feature slots");
        return false;
    }
    if (g_nr.proxy.resource == nullptr &&
        (!MakeTexture(&g_nr.proxy, DXGI_FORMAT_R16G16B16A16_FLOAT, f.width, f.height,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "proxy") ||
         !MakeTexture(&g_nr.modelOutput, DXGI_FORMAT_R16G16B16A16_FLOAT, f.width, f.height,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "model output")))
    {
        Off("a texture could not be created");
        return false;
    }

    ++g_nr.creates;
    ModelFillCreate(g_nr.createParams, f.width, f.height, model);
    void* handle = nullptr;
    int result = g_nr.bridge.create(list, kFeatureNR, g_nr.createParams, &handle);
    Log("NR: CreateFeature(18, %ux%u, %s) -> 0x%08X %s, handle %p, creation %u", f.width, f.height,
        g_nr.ownBlocks ? "own block" : "capability block", unsigned(result), ResultName(result), handle, g_nr.creates);
    if (result != NVSDK_NGX_Result_Success && g_nr.ownBlocks && g_nr.capability != nullptr &&
        g_nr.creates < kMaxCreates)
    {
        // The fallback: the model may want the block it populated the callbacks into to be the core's own.
        const int populated = g_nr.bridge.populate(g_nr.capability);
        ModelFillCreate(g_nr.capability, f.width, f.height, model);
        handle = nullptr;
        ++g_nr.creates;
        result = g_nr.bridge.create(list, kFeatureNR, g_nr.capability, &handle);
        Log("NR: CreateFeature(18, %ux%u, capability block after PopulateParameters_Impl -> 0x%08X) -> 0x%08X %s, "
            "handle %p, creation %u",
            f.width, f.height, unsigned(populated), unsigned(result), ResultName(result), handle, g_nr.creates);
        if (result == NVSDK_NGX_Result_Success)
        {
            // Our two blocks stay allocated: DestroyParameters followed by the core's Shutdown1 (which a game may
            // call at exit) faults inside the core (nrprobe on driver 32.0.16.1714).
            g_nr.createParams = g_nr.capability;
            g_nr.evalParams = g_nr.capability;
            g_nr.ownBlocks = false;
        }
    }
    if (result != NVSDK_NGX_Result_Success || handle == nullptr)
    {
        Off("the model would not create its feature");
        return false;
    }
    g_nr.handle = handle;
    SnapshotModelStats("created");
    g_nr.createdWidth = f.width;
    g_nr.createdHeight = f.height;
    g_nr.createdPreset = ModelRequestedPreset(model);
    Log("NR: created model version %u.%u.%u.%u, preset request %u, resolved %u%s",
        g_nr.model.major, g_nr.model.minor, g_nr.model.build, g_nr.model.revision,
        g_nr.createdPreset, g_nr.model.ResolvePreset(g_nr.createdPreset),
        g_nr.model.Known() ? " (known version profile)" : " (unknown; model decides)");
    g_nr.createdAt = g_nr.evaluatesSeen;
    NoteReset(kResetFeature);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// The preview for the menu: the picture, and what the menu is handed.

float FloatBits(uint32_t bits)
{
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

bool PreviewWanted(const Settings& s)
{
    return s.preview != Preview::Off &&
           LogClock() - g_nr.previewAskedAt.load(std::memory_order_relaxed) < kPreviewHold;
}

// Retires the picture (command lists in flight, the menu's too, may read it for a few more frames) and tells the menu
// there is none.
void DropPreview()
{
    ID3D12Resource* const resources[1] = { g_nr.preview.resource };
    Park(nullptr, resources, 1);
    g_nr.preview = {};
    g_nr.previewSchedule = g_nr.panelStatsSchedule = {}; // the next one at once
    AcquireSRWLockExclusive(&g_previewLock);
    g_preview = {};
    g_preview.generation = ++g_nr.previewGeneration;
    ReleaseSRWLockExclusive(&g_previewLock);
}

// The picture for this frame size: a whole number of frame pixels per picture pixel, so that each picture pixel
// covers a square of its own (the zebra stripes mark the square if any one pixel in it qualifies), about
// kPreviewWidth wide. Made in the state it rests in between frames, the one the menu draws it in.
bool EnsurePreview(const Frame& f)
{
    const unsigned scale = f.width / kPreviewWidth > 1 ? f.width / kPreviewWidth : 1;
    const unsigned width = Groups(f.width, scale);
    const unsigned height = Groups(f.height, scale);
    if (g_nr.preview.resource != nullptr && g_nr.previewScale == scale && g_nr.preview.width == width &&
        g_nr.preview.height == height)
        return true;
    if (g_nr.previewFailed)
        return false;
    if (g_nr.preview.resource != nullptr)
        DropPreview();
    if (!MakeTexture(&g_nr.preview, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height,
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "preview"))
    {
        g_nr.previewFailed = true;
        return false;
    }
    g_nr.previewScale = scale;
    ++g_nr.previewGeneration;
    return true;
}

// After a frame rendered the picture.
void PublishPicture(uint64_t frameIndex)
{
    AcquireSRWLockExclusive(&g_previewLock);
    g_preview.picture = g_nr.preview.resource;
    g_preview.width = g_nr.preview.width;
    g_preview.height = g_nr.preview.height;
    g_preview.scale = g_nr.previewScale;
    g_preview.generation = g_nr.previewGeneration;
    g_preview.pictureFrame = frameIndex;
    ReleaseSRWLockExclusive(&g_previewLock);
}

// A statistics copy that landed while the menu shows the preview: the histogram and the counts it shows.
void PublishStats(const FrameInfo& info, const uint8_t* slot)
{
    uint32_t counts[NR_COUNTS];
    memcpy(counts, slot + NR_S_COUNTS * 4, sizeof counts);
    AcquireSRWLockExclusive(&g_previewLock);
    NrPreviewState& p = g_preview;
    memcpy(p.histogram, slot + NR_S_MAX_HIST * 4, sizeof p.histogram);
    p.haveStats = true;
    p.statsFrame = info.frame;
    p.linearHdr = (info.flags & NR_FLAG_LINEAR_HDR) != 0;
    p.white = FloatBits(counts[NR_C_WHITE]);
    p.shoulder = info.shoulder;
    p.pixels = counts[NR_C_PIXELS];
    p.black = counts[NR_C_BLACK];
    p.below = counts[NR_C_BELOW];
    p.above = counts[NR_C_ABOVE];
    p.inShoulder = counts[NR_C_SHOULDER];
    p.heavy = counts[NR_C_HEAVY];
    p.dark = counts[NR_C_DARK];
    ReleaseSRWLockExclusive(&g_previewLock);
}

// ---------------------------------------------------------------------------------------------------------------
// The statistics and the frame dump: sizes, lazy creation, collection.

bool EnsureStats()
{
    if (g_nr.stats.resource != nullptr)
        return true;
    if (g_nr.statsFailed)
        return false;
    if (MakeBuffer(&g_nr.stats, D3D12_HEAP_TYPE_DEFAULT, NR_S_WORDS * 4, "statistics") &&
        MakeBuffer(&g_nr.statsReadback, D3D12_HEAP_TYPE_READBACK, kStatsSlots * kStatsSlotBytes, "statistics readback"))
        return true;
    DropBuffer(&g_nr.stats);
    DropBuffer(&g_nr.statsReadback);
    g_nr.statsFailed = true;
    return false;
}

// The regional history stays in GPU memory even when logging is disabled.
bool EnsureLighting()
{
    if (g_nr.lighting.resource != nullptr)
        return true;
    if (g_nr.lightingFailed)
        return false;
    if (MakeBuffer(&g_nr.lighting, D3D12_HEAP_TYPE_DEFAULT, NR_STABILITY_BYTES + NR_RANGE_BYTES,
                   "Adaptive history and range samples"))
        return true;
    g_nr.lightingFailed = true;
    Log("NR: no lighting history buffer, bypassing Adaptive");
    return false;
}

// The scene meter's texture and histogram. Should they fail, WhiteSource scene falls back to the game's exposure.
bool EnsureMeter()
{
    if (g_nr.scene.resource != nullptr)
        return true;
    if (g_nr.meterFailed)
        return false;
    if (MakeTexture(&g_nr.scene, DXGI_FORMAT_R32_FLOAT, NR_INPUT_TEXELS, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "scene white point") &&
        MakeBuffer(&g_nr.meter, D3D12_HEAP_TYPE_DEFAULT, NR_METER_WORDS * 4, "scene meter"))
    {
        g_nr.meterFresh = true;
        return true;
    }
    if (g_nr.scene.resource != nullptr)
        g_nr.scene.resource->Release();
    g_nr.scene = {};
    DropBuffer(&g_nr.meter);
    g_nr.meterFailed = true;
    Log("NR: no scene meter, using game exposure when available or the manual white point");
    return false;
}

// Where things lie in the dump block (nr_shared.h; nr.hlsl computes the same).
struct DumpLayout
{
    unsigned reducedWidth, reducedHeight;
    unsigned cropWidth, cropHeight, cropX, cropY;
    uint64_t end;   // the closing word
    uint64_t bytes; // the whole block
};

DumpLayout Layout(unsigned width, unsigned height)
{
    DumpLayout l = {};
    l.reducedWidth = width / NR_DUMP_SCALE;
    l.reducedHeight = height / NR_DUMP_SCALE;
    l.cropWidth = Min(NR_DUMP_CROP, width);
    l.cropHeight = Min(NR_DUMP_CROP, height);
    l.cropX = (width - l.cropWidth) / 2;
    l.cropY = (height - l.cropHeight) / 2;
    l.end = NR_DUMP_HEADER_BYTES + uint64_t(NR_DUMP_PICTURES) *
                                       (uint64_t(l.reducedWidth) * l.reducedHeight + uint64_t(l.cropWidth) * l.cropHeight) *
                                       8;
    l.bytes = l.end + 8;
    return l;
}

// The dump buffers for this frame size. Only called while no dump is in flight (Idle), so the old ones, if the
// size changed, are no longer in use by the GPU or the background thread.
bool EnsureDump(const Frame& f)
{
    if (g_nr.dump.resource != nullptr && g_nr.dumpWidth == f.width && g_nr.dumpHeight == f.height)
        return true;
    if (g_nr.dumpFailed)
        return false;
    DropBuffer(&g_nr.dump);
    DropBuffer(&g_nr.dumpReadback);
    const DumpLayout layout = Layout(f.width, f.height);
    if (layout.reducedWidth == 0 || layout.reducedHeight == 0)
        return false;
    if (MakeBuffer(&g_nr.dump, D3D12_HEAP_TYPE_DEFAULT, layout.bytes, "dump") &&
        MakeBuffer(&g_nr.dumpReadback, D3D12_HEAP_TYPE_READBACK, layout.bytes, "dump readback"))
    {
        g_nr.dumpWidth = f.width;
        g_nr.dumpHeight = f.height;
        return true;
    }
    DropBuffer(&g_nr.dump);
    DropBuffer(&g_nr.dumpReadback);
    g_nr.dumpFailed = true;
    return false;
}

// A statistics copy recorded a few frames ago: once the frame number at both of its ends is right, the copy has
// landed; it goes to the background thread if the log asked for it, and to the menu while it shows the preview.
// Nothing waits: not there yet, it is looked at again next frame. Only one copy is ever in flight, so nothing writes
// the slot while it is read.
void CollectStats(bool previewing)
{
    if (!g_nr.statsPending || g_nr.frame < g_nr.statsInfo.frame + kStatsLatency)
        return;
    if (g_nr.statsForLog && g_sampleState.load(std::memory_order_acquire) != 0)
        return; // the background thread has not logged the previous one yet
    const uint8_t* slot = g_nr.statsReadback.mapped + (g_nr.statsInfo.frame % kStatsSlots) * kStatsSlotBytes;
    uint32_t first = 0, last = 0;
    memcpy(&first, slot + NR_S_TAG_FIRST * 4, 4);
    memcpy(&last, slot + NR_S_TAG_LAST * 4, 4);
    const uint32_t tag = uint32_t(g_nr.statsInfo.frame + 1);
    if (first != tag || last != tag)
    {
        if (g_nr.frame > g_nr.statsInfo.frame + kStatsGiveUp)
            g_nr.statsPending = false; // that frame's commands never ran; the next request starts afresh
        return;
    }
    g_nr.statsPending = false;
    if (g_nr.statsInfo.flags & NR_FLAG_AUTO_INPUT)
    {
        auto& info = g_nr.statsInfo;
        memcpy(&info.whiteEV, slot + NR_S_INPUT_FIT * 4, 4);
        memcpy(&info.shoulder, slot + (NR_S_INPUT_FIT + 1) * 4, 4);
        float game;
        memcpy(&game, slot + (NR_S_COUNTS + NR_C_EXPOSURE) * 4, 4);
        if (!(game > 0)) info.whiteSource = WhiteSource::Scene;
    }
    if (previewing)
        PublishStats(g_nr.statsInfo, slot);
    if (g_nr.statsForLog)
    {
        memcpy(g_sample.words, slot, sizeof g_sample.words);
        if (g_nr.statsInfo.modelRan && (g_nr.statsInfo.flags & NR_FLAG_STABILIZE))
            memcpy(g_sample.sky, slot + sizeof g_sample.words, sizeof g_sample.sky);
        g_sample.info = g_nr.statsInfo;
        g_sampleState.store(1, std::memory_order_release);
    }
}

void CollectDump()
{
    if (g_nr.dumpState.load(std::memory_order_relaxed) != kDumpRecorded ||
        g_nr.frame < g_nr.dumpInfo.frame + kDumpLatency)
        return;
    const DumpLayout layout = Layout(g_nr.dumpInfo.width, g_nr.dumpInfo.height);
    uint32_t first = 0, last = 0;
    memcpy(&first, g_nr.dumpReadback.mapped + NR_D_TAG * 4, 4);
    memcpy(&last, g_nr.dumpReadback.mapped + layout.end, 4);
    const uint32_t tag = uint32_t(g_nr.dumpInfo.frame + 1);
    if (first == tag && last == tag)
        g_nr.dumpState.store(kDumpReady, std::memory_order_release);
    else if (g_nr.frame > g_nr.dumpInfo.frame + kDumpGiveUp)
    {
        g_nr.dumpState.store(kDumpIdle, std::memory_order_release);
        Log("NR: the frame dump of frame %llu never arrived; dropped",
            static_cast<unsigned long long>(g_nr.dumpInfo.frame));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The budget can use a smaller NGX subrect. Only the legacy composite needs a separate fit.

// The fit's three textures, one texel per model texel: made the first time the model works on a smaller copy, at the
// model's size, kept for any model size they hold and parked for a bigger one, and until the frame's size changes
// (ParkCurrent). Ones that cannot be made are not tried again, and the model then works on the whole frame.
bool EnsureFit(unsigned width, unsigned height)
{
    if (g_nr.slope.resource != nullptr && g_nr.slope.width >= width && g_nr.slope.height >= height)
        return true;
    if (g_nr.fitFailed)
        return false;
    DropFit();
    const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (MakeTexture(&g_nr.slope, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, uav,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "fit slope") &&
        MakeTexture(&g_nr.value, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, uav,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "fit value") &&
        MakeTexture(&g_nr.raw, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, uav,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "fit change"))
        return true;
    DropFit();
    g_nr.fitFailed = true;
    Log("NR: ModelScale has no textures for its fit; the model works on the whole frame");
    return false;
}

// A new model size restarts the model's history, which would otherwise blend pictures of two sizes. The size is
// logged once it has held for kModelSizeSettle frames, so that a dragged slider leaves one line rather than one a
// step; a frame at 100% only once a smaller size has been logged.
void NoteModelSize(const Frame& f, unsigned width, unsigned height, uint64_t frameIndex)
{
    if (width != g_nr.modelWidth || height != g_nr.modelHeight)
    {
        if (g_nr.modelWidth != 0)
            NoteReset(kResetModelSize);
        g_nr.modelWidth = width;
        g_nr.modelHeight = height;
        g_nr.modelSizeFrame = frameIndex;
        return;
    }
    if (frameIndex != g_nr.modelSizeFrame + kModelSizeSettle ||
        (width == g_nr.loggedModelWidth && height == g_nr.loggedModelHeight))
        return;
    const bool whole = width == f.width && height == f.height;
    if (whole && g_nr.loggedModelWidth == 0)
        return;
    g_nr.loggedModelWidth = width;
    g_nr.loggedModelHeight = height;
    if (whole)
        Log("NR: ModelScale 100%%: the model works on the whole %ux%u frame", f.width, f.height);
    else
        Log("NR: ModelScale: the model works on %ux%u of the %ux%u frame (%.0f%% of its pixels)", width, height,
            f.width, f.height, 100.0 * double(width) * double(height) / (double(f.width) * double(f.height)));
}

// ---------------------------------------------------------------------------------------------------------------
// The pass's GPU time for the menu (NrStatus): timestamps where the pass begins, around the model and where the
// pass ends, resolved into a readback slot that is looked at when the ring comes round to it again, kRing frames
// later, long after the GPU has run the frame. Every frame, for the log's periodic lines too: four timestamps and a
// small copy a frame (it used to be only while the menu asked).

// The query heap and the readback ring, and the ticks' frequency: the queue's, so a queue of the list's own type,
// made only to ask. Once; should any of it fail, there is no GPU time to show.
bool EnsureTiming(ID3D12GraphicsCommandList* list)
{
    if (g_nr.queries != nullptr)
        return true;
    if (g_nr.timingFailed)
        return false;
    g_nr.timingFailed = true; // until everything below is in place
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    UINT64 frequency = 0;
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
    {
        D3D12_COMMAND_QUEUE_DESC desc = {};
        desc.Type = type;
        ID3D12CommandQueue* queue = nullptr;
        if (SUCCEEDED(g_nr.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))))
        {
            if (FAILED(queue->GetTimestampFrequency(&frequency)))
                frequency = 0;
            queue->Release();
        }
    }
    if (frequency == 0)
    {
        Log("NR: no timestamp frequency for the game's command list (type %d); neither the menu nor the log shows GPU "
            "time",
            int(type));
        return false;
    }
    D3D12_QUERY_HEAP_DESC heap = {};
    heap.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    heap.Count = kRing * (kTimestamps+2) + 4; // encode, P1, P2 and reconstruction, one replay in flight
    const HRESULT hr = g_nr.device->CreateQueryHeap(&heap, IID_PPV_ARGS(&g_nr.queries));
    if (FAILED(hr))
    {
        g_nr.queries = nullptr;
        Log("NR: CreateQueryHeap failed 0x%08lX; neither the menu nor the log shows GPU time",
            static_cast<unsigned long>(hr));
        return false;
    }
    if (!MakeBuffer(&g_nr.timingReadback, D3D12_HEAP_TYPE_READBACK, uint64_t(kRing) * (kTimestamps+2) * 8,
                    "timing readback"))
    {
        g_nr.queries->Release();
        g_nr.queries = nullptr;
        return false;
    }
    g_nr.ticksPerMs = double(frequency) / 1000.0;
    g_nr.timingFailed = false;
    return true;
}

float Median(const float* values, unsigned count)
{
    float sorted[kTimingSamples];
    for (unsigned i = 0; i < count; ++i)
    {
        unsigned j = i;
        for (; j > 0 && sorted[j - 1] > values[i]; --j)
            sorted[j] = sorted[j - 1];
        sorted[j] = values[i];
    }
    return count != 0 ? sorted[count / 2] : 0.0f;
}

// The timestamps a frame kRing back left in `slot`, into the medians the menu is shown. The ticks only ever grow, so
// a slot whose first is not past the last frame measured has not been written yet (or is torn), and is passed over.
void CollectTiming(unsigned slot)
{
    if (!g_nr.timed[slot])
        return;
    g_nr.timed[slot] = false;
    uint64_t t[kTimestamps];
    memcpy(t, g_nr.timingReadback.mapped + uint64_t(slot) * kTimestamps * 8, sizeof t);
    if (t[0] <= g_nr.lastTick || t[1] < t[0] || t[2] < t[1] || t[3] < t[2] || t[4] < t[3])
        return;
    const double pass = double(t[4] - t[0]) / g_nr.ticksPerMs;
    if (pass > 1000.0)
        return;
    g_nr.lastTick = t[4];
    g_nr.extraSamples[g_nr.nextSample] = float(double((t[1]-t[0])+(t[4]-t[3])) / g_nr.ticksPerMs);
    g_nr.passSamples[g_nr.nextSample] = float(pass);
    g_nr.modelSamples[g_nr.nextSample] = float(double(t[2] - t[1]) / g_nr.ticksPerMs);
    g_nr.nextSample = (g_nr.nextSample + 1) % kTimingSamples;
    if (g_nr.samples < kTimingSamples)
        ++g_nr.samples;
    g_nr.passMs = Median(g_nr.passSamples, g_nr.samples);
    g_nr.modelMs = Median(g_nr.modelSamples, g_nr.samples);
}

// The timing could not be set up for a frame: what was measured goes, so that it starts afresh.
void StopTiming()
{
    if (g_nr.samples == 0 && g_nr.nextSample == 0)
    {
        bool any = false;
        for (bool t : g_nr.timed)
            any |= t;
        if (!any)
            return;
    }
    for (bool& t : g_nr.timed)
        t = false;
    g_nr.samples = 0;
    g_nr.nextSample = 0;
    g_nr.passMs = 0.0f;
    g_nr.modelMs = 0.0f;
}

// ---------------------------------------------------------------------------------------------------------------
// The frame.

void Transition(D3D12_RESOURCE_BARRIER* barrier, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after)
{
    barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier->Transition.pResource = resource;
    barrier->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier->Transition.StateBefore = before;
    barrier->Transition.StateAfter = after;
}

void UavBarrier(D3D12_RESOURCE_BARRIER* barrier, ID3D12Resource* resource)
{
    barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier->UAV.pResource = resource;
}

D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(unsigned slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = g_nr.heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(slot) * g_nr.descriptorSize;
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle(unsigned slot)
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = g_nr.heap->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += UINT64(slot) * g_nr.descriptorSize;
    return handle;
}

enum ViewKind : uint8_t
{
    kSrvView = 1,
    kTextureUavView,
    kBufferUavView,
};

// True when `slot` already holds this view, of a texture or buffer of ours or of nothing, made since our last
// texture, buffer or heap was made; else notes it as about to be written. A view of the game's (`game`) is written
// every time: a texture of its made again can come back at the same address. Run writes only a frame's own slots,
// once the GPU is done with them, so a view left alone is the one the frame needs.
bool Unchanged(unsigned slot, ID3D12Resource* resource, DXGI_FORMAT format, ViewKind kind, bool game)
{
    Nr::Written& w = g_nr.written[slot];
    if (game)
    {
        w = {};
        return false;
    }
    if (resource == nullptr)
        format = DXGI_FORMAT_UNKNOWN;
    if (w.kind == kind && w.resource == resource && w.format == format && w.generation == g_nr.generation)
        return true;
    w = { resource, format, uint8_t(kind), g_nr.generation };
    return false;
}

// A texture SRV at `slot`; a null one (reads as zero) when `resource` is null.
void WriteSrv(unsigned slot, ID3D12Resource* resource, DXGI_FORMAT format, bool game = false)
{
    if (Unchanged(slot, resource, format, kSrvView, game))
        return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = resource != nullptr ? format : DXGI_FORMAT_R16G16B16A16_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_nr.device->CreateShaderResourceView(resource, &srv, CpuHandle(slot));
}

void WriteTextureUav(unsigned slot, ID3D12Resource* resource, DXGI_FORMAT format, bool game = false)
{
    if (Unchanged(slot, resource, format, kTextureUavView, game))
        return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = resource != nullptr ? format : DXGI_FORMAT_R16G16B16A16_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_nr.device->CreateUnorderedAccessView(resource, nullptr, &uav, CpuHandle(slot));
}

// A raw (byte address) buffer UAV; a null one when the buffer has no resource.
void WriteBufferUav(unsigned slot, const Buffer* buffer)
{
    if (Unchanged(slot, buffer != nullptr ? buffer->resource : nullptr, DXGI_FORMAT_R32_TYPELESS, kBufferUavView, false))
        return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = buffer != nullptr ? UINT(buffer->size / 4) : 1;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_nr.device->CreateUnorderedAccessView(buffer != nullptr ? buffer->resource : nullptr, nullptr, &uav,
                                           CpuHandle(slot));
}

// One slot of a descriptor table: a texture and the format to view it with; null where the pass reads nothing.
// `game`: the game's texture, whose view is written every frame (Unchanged).
struct View
{
    ID3D12Resource* resource;
    DXGI_FORMAT format;
    bool game = false;
};

// A table of nr.hlsl or nr_stats.hlsl (nr_shared.h): the seven SRVs, the texture in u0, the buffer in u1, nothing in
// u2.
void WriteTable(unsigned table, const View (&srvs)[kSrvs], View target, const Buffer* buffer)
{
    for (unsigned i = 0; i < kSrvs; ++i)
        WriteSrv(table + i, srvs[i].resource, srvs[i].format, srvs[i].game);
    WriteTextureUav(table + kUav0, target.resource, target.format, target.game);
    WriteBufferUav(table + kUav1, buffer);
    WriteTextureUav(table + kUav2, nullptr, DXGI_FORMAT_UNKNOWN);
}

// What our passes have bound on the list Run records into: a run of them sets the descriptor heap and the root
// signature once, and the pipeline only when it changes. Run forgets it at its start and after the model's
// evaluation, which binds its own; nothing else binds on the list in between.
struct Bound
{
    ID3D12GraphicsCommandList* list;
    ID3D12PipelineState* pipeline;
};
Bound g_bound;

void Dispatch(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline, unsigned table,
              const NrConstants& constants, unsigned groupsX, unsigned groupsY)
{
    if (g_bound.list != list)
    {
        ID3D12DescriptorHeap* heaps[] = { g_nr.heap };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(g_nr.rootSignature);
        g_bound = { list, nullptr };
    }
    if (g_bound.pipeline != pipeline)
    {
        list->SetPipelineState(pipeline);
        g_bound.pipeline = pipeline;
    }
    list->SetComputeRoot32BitConstants(0, NR_CONSTANTS_DWORDS, &constants, 0);
    list->SetComputeRootDescriptorTable(1, GpuHandle(table));
    list->Dispatch(groupsX, groupsY, 1);
}

// Both halves of a dump pass: the reduced pictures, then the crop from the centre.
void DumpPasses(ID3D12GraphicsCommandList* list, unsigned table, NrConstants constants, unsigned mode,
                const DumpLayout& layout)
{
    constants.mode = mode;
    constants.part = 0;
    constants.outWidth = layout.reducedWidth;
    constants.outHeight = layout.reducedHeight;
    Dispatch(list, g_nr.pipeline, table, constants, Groups(layout.reducedWidth, 8), Groups(layout.reducedHeight, 8));
    constants.part = 1;
    constants.outWidth = layout.cropWidth;
    constants.outHeight = layout.cropHeight;
    Dispatch(list, g_nr.pipeline, table, constants, Groups(layout.cropWidth, 8), Groups(layout.cropHeight, 8));
}

// A GPU buffer into its readback copy at `offset`. Return to UAV if the composite still needs it.
void CopyOut(ID3D12GraphicsCommandList* list, const Buffer& from, const Buffer& to, uint64_t offset,
             uint64_t start = 0, uint64_t bytes = 0, bool resume = false)
{
    D3D12_RESOURCE_BARRIER barrier;
    Transition(&barrier, from.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(to.resource, offset, from.resource, start, bytes ? bytes : from.size - start);
    Transition(&barrier, from.resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
               resume ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON);
    list->ResourceBarrier(1, &barrier);
}

// Copies a typeless guide, the whole of its first subresource, into its typed clone of the same size (no source box,
// no offset: all a depth-stencil texture allows); the source is back in NPSR when it returns.
void Clone(ID3D12GraphicsCommandList* list, ID3D12Resource* source, const Texture& clone)
{
    D3D12_RESOURCE_BARRIER barriers[2];
    Transition(&barriers[0], source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, barriers);
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = source;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to = from;
    to.pResource = clone.resource;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Transition(&barriers[0], source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(&barriers[1], clone.resource, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(2, barriers);
}

// The evaluation keys. Every value every frame: a shared block would otherwise keep stale ones. The model's picture
// is `modelWidth` x `modelHeight` at the top left of the proxy and of its output (ModelScale; the frame's size at
// 100%); the depth and the motion vectors are the game's whatever its size, MVecScale included (nrprobe's T10).
void FillEvaluate(NVSDK_NGX_Parameter* p, const Frame& f, unsigned modelWidth, unsigned modelHeight,
                  ID3D12Resource* depth, unsigned depthBaseX, unsigned depthBaseY, ID3D12Resource* motion,
                  unsigned motionBaseX, unsigned motionBaseY, unsigned reset)
{
    p->Set("DLSSNR.Color", g_nr.proxy.resource);
    p->Set("DLSSNR.Depth", depth);
    p->Set("DLSSNR.MVec", motion);
    // Guides already match the model's colour coordinates. Clear any inherited
    // field on the shared-block fallback too, so NR cannot correct them twice.
    if (f.lensAligned || !g_nr.ownBlocks) BindNrDistortion(p);
    p->Set("DLSSNR.Output", g_nr.modelOutput.resource);
    p->Set("DLSSNR.Enabled", 1u);
    p->Set("DLSSNR.Width", modelWidth);
    p->Set("DLSSNR.Height", modelHeight);
    p->Set("DLSSNR.DepthInverted", f.depthInverted ? 1u : 0u);
    p->Set("DLSSNR.Reset", reset);
    p->Set("DLSSNR.ColorSubrectBaseX", 0u);
    p->Set("DLSSNR.ColorSubrectBaseY", 0u);
    p->Set("DLSSNR.ColorSubrectWidth", modelWidth);
    p->Set("DLSSNR.ColorSubrectHeight", modelHeight);
    p->Set("DLSSNR.OutputSubrectBaseX", 0u);
    p->Set("DLSSNR.OutputSubrectBaseY", 0u);
    p->Set("DLSSNR.OutputSubrectWidth", modelWidth);
    p->Set("DLSSNR.OutputSubrectHeight", modelHeight);
    p->Set("DLSSNR.DepthSubrectBaseX", depthBaseX);
    p->Set("DLSSNR.DepthSubrectBaseY", depthBaseY);
    p->Set("DLSSNR.DepthSubrectWidth", f.guideWidth);
    p->Set("DLSSNR.DepthSubrectHeight", f.guideHeight);
    p->Set("DLSSNR.MVecSubrectBaseX", motionBaseX);
    p->Set("DLSSNR.MVecSubrectBaseY", motionBaseY);
    p->Set("DLSSNR.MVecSubrectWidth", f.motionWidth);
    p->Set("DLSSNR.MVecSubrectHeight", f.motionHeight);
    p->Set("DLSSNR.MVecScaleX", f.mvScaleX);
    p->Set("DLSSNR.MVecScaleY", f.mvScaleY);
}

// The control mask (the sky sliders), or none. Every frame, like the rest. While it is given, the model leaves its own
// auto mask off (the teardown).
void FillMask(NVSDK_NGX_Parameter* p, const Texture* mask)
{
    ID3D12Resource* const resource = mask != nullptr ? mask->resource : nullptr;
    p->Set("DLSSNR.ControlMask", resource);
    p->Set("DLSSNR.ControlMaskSubrectBaseX", 0u);
    p->Set("DLSSNR.ControlMaskSubrectBaseY", 0u);
    p->Set("DLSSNR.ControlMaskSubrectWidth", mask != nullptr ? mask->width : 0u);
    p->Set("DLSSNR.ControlMaskSubrectHeight", mask != nullptr ? mask->height : 0u);
}

// Whether the sky sliders are in use: either away from 1. At 1 the mask would be 1 everywhere, which is what no mask
// does, so none is made.
bool SkyWanted(const Settings& s) { return s.skyTone != 1.0f || s.skyStructure != 1.0f; }

// Once, the first frame anything of the depth's is wanted: what its passes read, and what counts as sky.
__declspec(noinline) void DescribeDepth(const Frame& f, DXGI_FORMAT depthView, DXGI_FORMAT motionView)
{
    char depth[32], depthAs[32], motion[32], motionAs[32];
    DescribeFormat(f.depthDesc.Format, depth, sizeof depth);
    DescribeFormat(depthView, depthAs, sizeof depthAs);
    DescribeFormat(f.motionDesc.Format, motion, sizeof motion);
    DescribeFormat(motionView, motionAs, sizeof motionAs);
    Log("NR: depth (%s, %ux%u at %u,%u) view %s, %s, sky %s; motion (%s, %ux%u at %u,%u) view %s, %s",
        depth, f.guideWidth, f.guideHeight, f.depthBaseX, f.depthBaseY,
        f.inputs.depth != NrDepth::None ? depthAs : "unavailable", NrDepthName(f.inputs),
        !f.inputs.Sky() ? "off" : f.depthInverted ? "at 0" : "at 1",
        motion, f.motionWidth, f.motionHeight, f.motionBaseX, f.motionBaseY,
        f.inputs.motion != NrMotion::Unreadable ? motionAs : "unavailable", NrMotionName(f.inputs.motion));
}

bool LinearHdr(const Frame& f, const Settings& s)
{
    return s.inputType == InputType::LinearHdr || (s.inputType == InputType::Auto && f.hdr);
}

// Decide once for this frame. A missing optional source never changes the user's setting.
WhiteSource Source(const Frame& f, const Settings& s)
{
    if (!LinearHdr(f, s))
        return WhiteSource::Manual;
    NrInputs inputs = f.inputs;
    if (inputs.White(s.whiteSource) == WhiteSource::Scene)
        inputs.meterFailed = !EnsureMeter();
    return inputs.White(s.whiteSource);
}

// The constants all passes of a frame share (the passes then set mode, part and the picture size): the encode's
// white point and shoulder, output controls and the model's picture.
NrConstants FrameConstants(const Frame& f, const Settings& s, WhiteSource source, uint64_t frameIndex,
                           unsigned modelWidth, unsigned modelHeight)
{
    NrConstants c = {};
    c.width = f.width;
    c.height = f.height;
    c.modelWidth = modelWidth;
    c.modelHeight = modelHeight;
    c.statsScale = NrStatsScale(modelWidth, modelHeight);
    c.stepX = float(f.width) / float(modelWidth);
    c.stepY = float(f.height) / float(modelHeight);
    if (modelWidth != f.width || modelHeight != f.height)
        c.flags |= NR_FLAG_SCALED;
    c.baseX = f.baseX;
    c.baseY = f.baseY;
    c.frame = uint32_t(frameIndex + 1);
    c.shoulder = s.shoulder;
    NrSetOutput(c, s);
    c.whiteScale = 1.0f;
    if (s.compare) // the split screen (M3): the original's share of the width, never the whole of it
        c.splitX = Min(unsigned(float(f.width) * s.compareSplit / 100.0f + 0.5f), f.width - 2) | 1u;
    // What the game's depth adds; Run decides which of its passes run.
    c.guideWidth = f.guideWidth;
    c.guideHeight = f.guideHeight;
    c.depthBaseX = f.depthBaseX;
    c.depthBaseY = f.depthBaseY;
    c.motionBaseX = f.motionBaseX;
    c.motionBaseY = f.motionBaseY;
    c.skyTone = s.skyTone;
    c.skyStructure = s.skyStructure;
    if (f.depthInverted)
        c.flags |= NR_FLAG_DEPTH_INVERTED;
    if (f.inputs.depth == NrDepth::Linear)
        c.flags |= NR_FLAG_LINEAR_DEPTH;
    else if (f.inputs.depth == NrDepth::Relative)
        c.flags |= NR_FLAG_RELATIVE_DEPTH;
    if (!f.inputs.Sky())
        c.flags &= ~NR_FLAG_NR_SKY;
    if (s.showSky && f.inputs.Sky())
        c.flags |= NR_FLAG_SHOW_SKY;
    if (!LinearHdr(f, s))
        return c; // display-encoded already: the encode is a copy, no white point or shoulder
    c.flags |= NR_FLAG_LINEAR_HDR | f.displayFlags;
    // The white point, times 2^WhiteEV: the game's pre-exposure over its exposure value, or the
    // scene meter's, which comes as an exposure texture of our own. Either texture divides on the GPU
    // (nr_common.hlsli), so its value never comes back to the CPU.
    if (source == WhiteSource::Exposure)
    {
        if (f.havePreExposure && std::isfinite(f.preExposure) && f.preExposure > 0.0f)
            c.whiteScale = f.preExposure;
        if (f.exposureView != DXGI_FORMAT_UNKNOWN)
            c.flags |= NR_FLAG_EXPOSURE;
    }
    else if (source == WhiteSource::Scene)
        c.flags |= NR_FLAG_EXPOSURE;
    c.whiteScale *= std::exp2(s.whiteEV);
    return c;
}

FrameInfo Info(const Frame& f, const Settings& s, WhiteSource source, const NrConstants& c, uint64_t frameIndex,
               unsigned feature)
{
    FrameInfo info;
    info.frame = frameIndex;
    info.feature = feature;
    info.width = f.width;
    info.height = f.height;
    info.modelWidth = c.modelWidth;
    info.modelHeight = c.modelHeight;
    info.format = f.outputDesc.Format;
    info.flags = c.flags;
    info.havePreExposure = f.havePreExposure;
    info.preExposure = f.preExposure;
    info.whiteScale = c.whiteScale;
    info.generation = s.generation;
    info.inputType = s.inputType;
    info.whiteSource = source;
    info.whiteEV = s.whiteEV;
    info.shoulder = s.shoulder;
    info.detail = c.detail;
    info.colour = c.colour;
    info.maxGain = c.maxGain;
    info.globalColour = 1.0f - c.castColour;
    info.colourCorrection = (c.flags & (NR_FLAG_GRADE | NR_FLAG_BANDS)) != 0;
    return info;
}

__declspec(noinline) void LogModelFailure(int result)
{
    Log("NR: the model's EvaluateFeature -> 0x%08X %s (frame %llu); the frame is left as DLSS made it", unsigned(result),
        ResultName(result), static_cast<unsigned long long>(g_nr.frames.load(std::memory_order_relaxed)));
}

__declspec(noinline) void LogModelRecovered(uint64_t failures)
{
    Log("NR: the model evaluates again after %llu failures", static_cast<unsigned long long>(failures));
}

struct UIWork
{
    Texture original{}, coverage{}, packed{}, check{};
    bool red{};
    Texture* companion{};
};
#include "material.inl"
#include "second_pass.inl"
#include "focus.inl"
#include "prefg_slots.inl"
#include "comparison.inl"
void Run(ID3D12GraphicsCommandList* list, const Frame& f, const Settings& s, unsigned feature, bool previewing,
         const UIWork* ui=nullptr, const Texture* alignedMask=nullptr)
{
    const uint64_t frameIndex = g_nr.frame++;
    g_bound = {};
    g_nr.ringRecording[frameIndex % kRing] = g_nr.recordings;
    const unsigned base = unsigned(frameIndex % kRing) * kDescriptorsPerFrame;
    const unsigned encodeTable = base;
    const unsigned compositeTable = base + kTable;
    const unsigned dumpTable = base + 2 * kTable;
    const unsigned previewTable = base + 3 * kTable;
    const unsigned meterTable = base + 4 * kTable;
    const unsigned dilateTable = base + 5 * kTable;
    const unsigned skyTable = base + 6 * kTable;
    const unsigned fitTable = base + 7 * kTable;
    const unsigned gainTable = base + 8 * kTable;
    const unsigned uiTable = base + 9 * kTable;
    const unsigned checkTable = base + 10 * kTable;
    const unsigned uiOutputTable = base + 11 * kTable;
    const DXGI_FORMAT outputView = ViewFormat(f.outputDesc.Format);

    // The GPU time: this frame's timestamps go where the frame kRing back left its own, which are looked at first.
    const unsigned timingSlot = unsigned(frameIndex % kRing);
    const bool timing = EnsureTiming(list);
    // Collect only medians from one size, path and preset. Changing the size
    // invalidates pending timestamp slots as well as the model history.
    using Block = NrBudget::Block;
    const unsigned mode = NrBudget::Mode(ui != nullptr,WantsSecond(s));
    if (ui && g_nr.budgetFp16 < 0)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        g_nr.budgetFp16 = SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                                    &support,sizeof support)) &&
                          (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
    }
    const Block reason = ui && !g_nr.budgetFp16 ? Block::TypedLoad :
        (g_nr.budgetRejected & (1u << mode)) ? Block::Rejected :
        !timing ? Block::Timing : !g_nr.model.Known() ? Block::Model :
        f.width < 128 || f.height < 128 ? Block::Size : Block::None;
    auto& budget = g_nr.budget;
    const unsigned route = NrBudget::Route(f.displayFlags, feature == 13, LinearHdr(f,s), mode);
    if (budget.Configure(f.width, f.height, ModelPresetKey(g_nr.model,g_nr.createdPreset),
                         route, reason, g_nr.model.KnownMulti()) || !timing)
        StopTiming();
    const auto lastTick = g_nr.lastTick;
    if (timing)
    {
        CollectTiming(timingSlot);
        list->EndQuery(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps);
    }
    const auto prior = budget.locked;
    const auto priorSecond = budget.second;
    const auto priorModel = budget.secondPreset;
    const float previous = budget.applied;
    const bool measured = budget.Update(s.budgetMs, lastTick != g_nr.lastTick, g_nr.passMs, true);
    if (budget.NativeReference() && budget.good==0 && g_nr.samples==kTimingSamples)
        budget.nativeExtras=Median(g_nr.extraSamples,g_nr.samples);
    FocusControl(s,previous);
#ifdef BZ_PAIR_BENCH
    ProbePair(f,s,lastTick!=g_nr.lastTick);
#endif
    if (measured && s.budgetMs > 0)
        Log("NR budget measured: %ux%u UI=%u passes=%u total=%.3f ms first=%.3f ms",
            prior.w, prior.h, unsigned(ui != nullptr),
            second.active ? 2u : 1u, double(g_nr.passMs), double(g_nr.modelMs));
    const auto [modelWidth,modelHeight] = budget.locked;
    if (prior != budget.locked || priorSecond!=budget.second || priorModel!=budget.secondPreset)
    {
        const auto raw = budget.profile.Raw(budget.profile.tier);
        if (raw != budget.locked && budget.locked == budget.profile.Grid(budget.profile.tier))
            Log("NR budget: avoiding measured outlier %ux%u, using %ux%u (preset %u)",
                raw.w,raw.h,modelWidth,modelHeight,budget.profile.testedPreset);
        Log("NR budget %.2f ms: %ux%u -> %ux%u (prior median %.3f ms)", double(s.budgetMs),
            prior.w,prior.h,modelWidth,modelHeight,double(g_nr.passMs));
        StopTiming();
    }
    const bool scaled = modelWidth != f.width || modelHeight != f.height;
    if (ui && scaled && (modelWidth!=g_nr.modelWidth || modelHeight!=g_nr.modelHeight))
        Log("Budget UI: UICorrection=1 packed=%ux%u HUD=%ux%u source=%s",
            modelWidth,modelHeight,f.width,f.height,ui->red?"UIAlpha":"UI.a");
    NoteModelSize(f, modelWidth, modelHeight, frameIndex);

    const bool linear = LinearHdr(f, s);
    const bool stabilize = s.adaptive && s.detailStrength != 0.0f && EnsureLighting();
    const bool match = stabilize && s.matchRange && f.width >= 32 && f.height >= 16;
    // Feed only early, scene-linear inputs to the adaptive encoder. Display
    // paths have a defined white already, including HDR10 and scRGB.
    const bool autoInput = match && linear && !f.displayFlags && !ui && EnsureMeter();
    const bool gameMeter = autoInput && f.inputs.texture && f.exposure && f.exposureView != DXGI_FORMAT_UNKNOWN;
    const WhiteSource source = autoInput ? (gameMeter ? WhiteSource::Exposure : WhiteSource::Scene) : Source(f, s);
    const bool meter = autoInput || source == WhiteSource::Scene;
    if (!meter)
        g_nr.meterFresh = true;
    NrConstants constants = FrameConstants(f, s, source, frameIndex, modelWidth, modelHeight);
    if(ui)constants.flags|=NR_FLAG_UI_NATIVE|(ui->red?NR_FLAG_UI_RED:0u);
    if (stabilize)
        constants.flags |= NR_FLAG_STABILIZE | NR_FLAG_STABLE_SCENE;
    if (autoInput)
    {
        constants.whiteScale = 1.0f;
        constants.shoulder = 0.70f;
        constants.flags |= NR_FLAG_EXPOSURE | NR_FLAG_AUTO_INPUT;
    }
    ID3D12Resource* exposure = nullptr;
    DXGI_FORMAT exposureView = DXGI_FORMAT_UNKNOWN;
    if (meter)
    {
        exposure = g_nr.scene.resource;
        exposureView = DXGI_FORMAT_R32_FLOAT;
    }
    else if ((constants.flags & NR_FLAG_EXPOSURE) != 0)
    {
        exposure = f.exposure;
        exposureView = f.exposureView;
    }

    // What the model sees changes all at once when the encode's settings do.
    // A smoothly changing curve (or a missing game texture) must not reset NR.
    const EncodeKey key = { s.inputType, autoInput ? WhiteSource::Auto : source,
                            linear && !autoInput ? s.whiteEV : 0.0f, linear && !autoInput ? s.shoulder : 0.0f,
                            linear, f.depthInverted, f.lowResMotion, f.inputs.depth,
                            !autoInput && source == WhiteSource::Exposure && f.inputs.texture };
    if (g_nr.haveEncodeKey && !(key == g_nr.encodeKey))
        NoteReset(kResetEncode);
    g_nr.encodeKey = key;
    g_nr.haveEncodeKey = true;

    // What this frame carries besides the pass itself: the statistics when the log asked for them or the menu's
    // readouts are due (once the last copy has landed), a dump (the request is only taken once the dump is recorded),
    // the preview picture when it is due (kPreviewSeconds, kPanelStatsSeconds).
    const double now = LogClock();
    const unsigned previewKind = 1u + (s.preview == Preview::Output ? 1u : 0u) + (s.zebra ? 2u : 0u);
    if (previewing && previewKind != g_nr.previewKind)
    {
        g_nr.previewSchedule = g_nr.panelStatsSchedule = {};
        g_nr.previewKind = previewKind;
    }
    const bool preview = previewing && g_nr.previewSchedule.Due(now) && EnsurePreview(f);
    const bool logStats = g_nr.statsWanted.load(std::memory_order_relaxed);
    const bool panelStats = previewing && g_nr.panelStatsSchedule.Due(now);
    const bool stats = !g_nr.statsPending && (logStats || panelStats) && EnsureStats();
    if (stats && logStats)
        g_nr.statsWanted.store(false, std::memory_order_relaxed);
    if (stats && panelStats)
        g_nr.panelStatsSchedule.Advance(now, kPanelStatsSeconds);
    const bool dumpDue = g_nr.dumpState.load(std::memory_order_acquire) == kDumpIdle &&
                         g_nr.dumpWanted.load(std::memory_order_relaxed) && EnsureDump(f);
    const DumpLayout layout = dumpDue ? Layout(f.width, f.height) : DumpLayout {};

    // What the game's depth adds: the motion vectors dilated by it (DilateMotion), the control mask that sets the sky
    // apart (the sky sliders), the stripes over the sky (ShowSky, in the constants already). Each needs the depth in
    // a format our passes read, the dilation the motion vectors too.
    const DXGI_FORMAT depthView = DepthView(f.depthDesc.Format, g_nr.typedDepth);
    const DXGI_FORMAT motionView = MotionView(f.motionDesc.Format);
    if (!g_nr.saidDepth && (s.dilateMotion || SkyWanted(s) || s.showSky))
    {
        g_nr.saidDepth = true;
        DescribeDepth(f, depthView, motionView);
    }
    const bool dilate = s.dilateMotion && f.inputs.CanDilate() &&
                        EnsureGuide(&g_nr.dilated, motionView, f.motionWidth, f.motionHeight, &g_nr.dilatedFailed,
                                    "dilated motion vector");
    const bool material = MaterialCurrent(f);
    const Texture& control = material && alignedMask ? *alignedMask : g_nr.mask;
    const bool sky = material || (SkyWanted(s) && f.inputs.Mask() &&
                     EnsureGuide(&g_nr.mask, DXGI_FORMAT_R16G16B16A16_FLOAT, f.guideWidth, f.guideHeight,
                                 &g_nr.maskFailed, "control mask"));
    const bool showSky = (constants.flags & NR_FLAG_SHOW_SKY) != 0;
    const bool stableDepth = stabilize && f.inputs.depth != NrDepth::None;
    const bool stableMotion = stabilize && f.inputs.motion == NrMotion::Scaled;
    if (stableDepth)
        constants.flags |= NR_FLAG_STABLE_DEPTH;
    if (stableMotion)
        constants.flags |= NR_FLAG_STABLE_MOTION;

    // The descriptor tables (nr_shared.h has which pass reads which slot).
    const View none = { nullptr, DXGI_FORMAT_UNKNOWN };
    const View frameView = { f.output, outputView, true };
    const View exposureV = { exposure, exposureView, !meter }; // the game's, or the scene meter's own
    const View proxyV = { g_nr.proxy.resource, g_nr.proxy.format };
    const View modelV = { g_nr.modelOutput.resource, g_nr.modelOutput.format };
    // The packed texture belongs to the model grid. The HUD, metering and
    // final composition always use the original full-resolution coverage.
    const View uiPack = ui ? View{ui->packed.resource,ui->packed.format} : none;
    const View displayMask = ui && scaled ? View{ui->coverage.resource,ui->coverage.format} : uiPack;
    const View depthV = { f.depth, depthView, true };
    const Buffer* const statsBuffer = stats ? &g_nr.stats : nullptr;
    const Buffer* const lightingBuffer = stabilize ? &g_nr.lighting : nullptr;
    WriteTable(encodeTable, { frameView, none, none, exposureV, none, none, none }, proxyV, statsBuffer);
    if (stats)
        WriteTable(gainTable, { none, modelV, proxyV, exposureV, none, none, none }, none, statsBuffer);
    const bool needsFit = scaled && !(constants.flags & NR_FLAG_PURE) && EnsureFit(modelWidth, modelHeight);
    if (needsFit)
    {
        const View slopeV = { g_nr.slope.resource, g_nr.slope.format };
        const View valueV = { g_nr.value.resource, g_nr.value.format };
        const View rawV = { g_nr.raw.resource, g_nr.raw.format };
        WriteTable(compositeTable, { showSky ? depthV : none, modelV, proxyV, exposureV, slopeV, valueV, rawV },
                   frameView, lightingBuffer);
        // The fit's u1 is a texture, not the buffer.
        for (unsigned i = 0; i < kSrvs; ++i)
        {
            const View v = i == 1 ? modelV : i == 2 ? proxyV : none;
            WriteSrv(fitTable + i, v.resource, v.format);
        }
        WriteTextureUav(fitTable + kUav0, g_nr.slope.resource, g_nr.slope.format);
        WriteTextureUav(fitTable + kUav1, g_nr.value.resource, g_nr.value.format);
        WriteTextureUav(fitTable + kUav2, g_nr.raw.resource, g_nr.raw.format);
    }
    else
    {
        const View motionV = stableMotion ? View { f.motion, motionView, true } : none;
        const View shown = ui ? View{ui->original.resource,ui->original.format} : none;
        if(ui)
        {
            const View check{ui->check.resource,ui->check.format};
            const View coverage{ui->coverage.resource,ui->coverage.format};
            WriteTable(uiTable,{shown,coverage,none,exposureV,none,none,none},uiPack,nullptr);
            WriteTable(checkTable,{shown,coverage,frameView,none,none,none,none},check,nullptr);
            WriteTable(uiOutputTable,{(showSky||stableDepth)?depthV:none,modelV,proxyV,exposureV,check,shown,displayMask},
                       frameView,lightingBuffer);
        }
        WriteTable(compositeTable, { (showSky || stableDepth) ? depthV : none, modelV, proxyV, exposureV,
                                     motionV, shown, displayMask }, frameView,lightingBuffer);
    }
    if (dumpDue)
        WriteTable(dumpTable, { frameView, modelV, proxyV, exposureV, none, none, none }, none, &g_nr.dump);
    if (preview)
        WriteTable(previewTable, { none, modelV, proxyV, exposureV, none, none, none },
                   { g_nr.preview.resource, g_nr.preview.format }, nullptr);
    const Buffer& meterBuffer = autoInput ? g_nr.lighting : g_nr.meter;
    if (meter)
    {
        const View game = gameMeter ? View{ f.exposure, f.exposureView, true } : none;
        WriteTable(meterTable, { frameView, none, none, game, none, none, none },
                   { g_nr.scene.resource, DXGI_FORMAT_R32_FLOAT }, &meterBuffer);
    }
    if (dilate)
        WriteTable(dilateTable, { depthV, { f.motion, motionView, true }, none, none, none, none, none },
                   { g_nr.dilated.resource, g_nr.dilated.format }, nullptr);
    if (sky && !material)
        WriteTable(skyTable, { depthV, none, none, none, none, none, none }, { g_nr.mask.resource, g_nr.mask.format },
                   nullptr);
    const unsigned groupsX = Groups(f.width, 8);
    const unsigned groupsY = Groups(f.height, 8);
    const unsigned modelX = Groups(modelWidth, 8); // the encode at the model's size, and the fit (8x8 texels a group)
    const unsigned modelY = Groups(modelHeight, 8);
    const unsigned statsX = Groups(f.width, 32); // nr_stats.hlsl: 16x16 threads, 2x2 pixels each
    const unsigned statsY = Groups(f.height, 32);

    // 1-2: the scene meter, the encode, and the frame's statistics.
    D3D12_RESOURCE_BARRIER barriers[12];
    unsigned count = 0;
    Transition(&barriers[count++], f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (stats)
        Transition(&barriers[count++], g_nr.stats.resource, D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (meter)
        Transition(&barriers[count++], meterBuffer.resource, D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(count, barriers);
    if (meter)
    {
        const double since = now - g_nr.meterClock;
        NrConstants resolve = constants;
        if (autoInput)
        {
            resolve.mode = NR_STATS_INPUT_FIT;
            if (!gameMeter) resolve.flags &= ~NR_FLAG_EXPOSURE;
            if (f.havePreExposure && f.preExposure > 1e-8f && f.preExposure < 1e8f)
                resolve.whiteScale = f.preExposure;
        }
        else
        {
            constants.mode = NR_STATS_METER;
            Dispatch(list, g_nr.statsPipeline, meterTable, constants, Groups(f.width, 16 * NR_METER_STEP),
                     Groups(f.height, 16 * NR_METER_STEP));
            UavBarrier(&barriers[0], meterBuffer.resource);
            list->ResourceBarrier(1, barriers);
            resolve.mode = NR_STATS_RESOLVE;
        }
        resolve.seconds = since > 0.0 ? float(since < 60.0 ? since : 60.0) : 0.0f;
        if (g_nr.meterFresh || f.reset != 0 || g_nr.resetNext)
            resolve.flags |= NR_FLAG_SCENE_RESET;
        g_nr.meterFresh = false;
        g_nr.meterClock = now;
        Dispatch(list, g_nr.statsPipeline, meterTable, resolve, 1, 1);
        Transition(&barriers[0], g_nr.scene.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(&barriers[1], meterBuffer.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(2, barriers);
    }
    if (stats)
    {
        constants.mode = NR_STATS_CLEAR;
        Dispatch(list, g_nr.statsPipeline, encodeTable, constants, 1, 1);
        UavBarrier(&barriers[0], g_nr.stats.resource);
        list->ResourceBarrier(1, barriers);
    }
    constants.mode = NR_MODE_ENCODE;
    Dispatch(list, g_nr.pipeline, encodeTable, constants, modelX, modelY);
    if(ui)
    {
        NrConstants c=constants;
        c.mode=NR_MODE_UI_CHECK;
        Dispatch(list,g_nr.pipeline,checkTable,c,1,1);
        c.mode=NR_MODE_UI_PACK;
        Dispatch(list,g_nr.pipeline,uiTable,c,modelX,modelY);
        Transition(&barriers[0],ui->packed.resource,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(&barriers[1],ui->check.resource,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(2,barriers);
    }
    if (stats)
    {
        constants.mode = NR_STATS_INPUT;
        Dispatch(list, g_nr.statsPipeline, encodeTable, constants, statsX, statsY);
    }

    // 3: the model's inputs. The depth's passes read the game's guides in the NPSR state they come in, before the
    // clones move them.
    if (dilate)
    {
        NrConstants c = constants;
        c.mode = NR_MODE_DILATE;
        c.outWidth = f.motionWidth;
        c.outHeight = f.motionHeight;
        Dispatch(list, g_nr.pipeline, dilateTable, c, Groups(f.motionWidth, 8), Groups(f.motionHeight, 8));
    }
    if (sky && !material)
    {
        NrConstants c = constants;
        c.mode = NR_MODE_SKY;
        c.outWidth = f.guideWidth;
        c.outHeight = f.guideHeight;
        Dispatch(list, g_nr.pipeline, skyTable, c, Groups(f.guideWidth, 8), Groups(f.guideHeight, 8));
    }
    count = 0;
    Transition(&barriers[count++], g_nr.proxy.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (stats)
        UavBarrier(&barriers[count++], g_nr.stats.resource);
    if (dilate)
        Transition(&barriers[count++], g_nr.dilated.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (sky)
        Transition(&barriers[count++], control.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(count, barriers);
    ID3D12Resource* depth = f.depth;
    unsigned depthBaseX = f.depthBaseX, depthBaseY = f.depthBaseY;
    if (!f.lensAligned && g_nr.depthClone.resource != nullptr)
    {
        Clone(list, f.depth, g_nr.depthClone); // the subrect lies where it does in the game's
        depth = g_nr.depthClone.resource;
    }
    ID3D12Resource* motion = f.motion;
    unsigned motionBaseX = f.motionBaseX, motionBaseY = f.motionBaseY;
    if (!f.lensAligned && g_nr.motionClone.resource != nullptr)
    {
        Clone(list, f.motion, g_nr.motionClone);
        motion = g_nr.motionClone.resource;
    }
    if (dilate)
    {
        motion = g_nr.dilated.resource;
        motionBaseX = motionBaseY = 0;
    }

    // 4: do not disturb pass 1 on a pass 2 allocation or capability failure.
    second.active=false;
    const bool runTwo=EnsureSecond(list,f,s,ui && !scaled);
#ifdef BZ_CAPTURE
    proof.paired=false;
    const bool matchHT=ui && stabilize && material && adaptiveState.compareReady && !scaled && !runTwo && WantPair(list,f,frameIndex,s);
#endif
    // 4: the model.
    if (f.reset != 0)
        NoteGameReset(frameIndex);
    const unsigned reset = g_nr.resetNext || f.reset != 0 ? 1u : 0u;
    g_nr.resetNext = false;
    if (reset != 0)
        g_nr.resetsApplied.fetch_add(1, std::memory_order_relaxed);
    FillEvaluate(g_nr.evalParams, f, modelWidth, modelHeight, depth, depthBaseX, depthBaseY, motion, motionBaseX,
                 motionBaseY, reset);
    FillMask(g_nr.evalParams, sky ? &control : nullptr);
    // T13 verifies both direct inputs. For other supported mask formats,
    // supply normalized FP16 alpha in our packed, read-only backbuffer proxy.
    if(ui)
    {
        const auto fmt=ui->coverage.format;
        const bool channel=!scaled && ui->red && (fmt==DXGI_FORMAT_R8_UNORM || fmt==DXGI_FORMAT_R16_FLOAT);
        const bool rgba=!scaled && !ui->red && (fmt==DXGI_FORMAT_R8G8B8A8_UNORM || fmt==DXGI_FORMAT_R16G16B16A16_FLOAT);
        ModelSetUI(g_nr.evalParams,{ui->packed.resource,channel?ui->coverage.resource:nullptr,
                   channel?nullptr:rgba?ui->coverage.resource:ui->packed.resource,modelWidth,modelHeight,true});
    }
    // Follow the actual exported mask. A legacy material fallback or a
    // sky-only dispatch never rescales B, even with the same INI settings.
    const unsigned exported=material ? f.adaptiveFlags : 0;
    const ModelSkyMask skyMask { sky, s.skyStructure,
                                 exported&AD_HALF_B ? 2.f : exported&AD_DOUBLE_B ? .5f : 1.f };
    ModelFillTunables(g_nr.evalParams, g_nr.model, s.model, skyMask);
    if (g_nr.model.MaskBlend())
    {
        const ModelBlendChoice blend = ModelMaskBlendResolve(g_nr.model, s.model, skyMask);
        if (blend.mode != g_nr.blendLogged || skyMask.localScale != g_nr.blendScaleLogged)
        {
            g_nr.blendLogged = blend.mode;
            g_nr.blendScaleLogged = skyMask.localScale;
            Log("NR: MaskBlendMode %d (%s), local scale %.2f, %s", blend.mode, ModelBlendName(blend.mode),double(skyMask.localScale),
                blend.why == ModelBlendWhy::Manual ? "set by hand" : "Auto from the sky and skin sliders");
        }
    }
    if (timing)
        list->EndQuery(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps + 1);
    const int result = g_nr.bridge.evaluate(list, g_nr.handle, g_nr.evalParams, nullptr);
#ifdef BZ_CAPTURE
    if(matchHT && result==NVSDK_NGX_Result_Success)
    {
        auto* ep=g_nr.evalParams;
        ep->Set("DLSSNR.Output",proof.ht.resource);
        if(!proof.control)
        {
            LegacyView(list,true);
            FillMask(ep,&adaptiveState.legacy);
            ModelFillTunables(ep,g_nr.model,s.model,{true,s.skyStructure});
        }
        const int htResult=g_nr.bridge.evaluate(list,proof.handle,ep,nullptr);
        if(!proof.control)LegacyView(list,false);
        ep->Set("DLSSNR.Output",g_nr.modelOutput.resource);
        FillMask(ep,&g_nr.mask);
        ModelFillTunables(ep,g_nr.model,s.model,skyMask);
        proof.paired=htResult==NVSDK_NGX_Result_Success;
        if(!proof.paired){proof.failed=true;Log("Review: HT failed 0x%08X",unsigned(htResult));}
        else proof.warm=reset?1u:proof.warm+1;
    }
#endif
    if(ui) ModelSetUI(g_nr.evalParams,{});
    g_bound = {}; // the model bound its own
    if (timing)
        list->EndQuery(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps + 2);
    const bool delivered = result == NVSDK_NGX_Result_Success;
    if (!delivered && scaled)
    {
        g_nr.budgetRejected |= 1u << mode;
        Log("NR budget: subrect evaluation failed, reverting to native size until the next feature rebuild");
    }
    if (!delivered || !stabilize)
        g_nr.stability = false;
    const bool dump = dumpDue && delivered;
    const bool fit = needsFit && delivered;

    // Recover the clean model image before it is sampled by P2, the
    // stability meters and the four reconstruction taps. Reuse the P1 UAV
    // and the uncover table (P2 uses that table only at native size).
    if (delivered && ui && scaled)
    {
        const unsigned t = base + 12 * kTable;
        WriteTable(t,{none,none,proxyV,none,none,none,uiPack},modelV,nullptr);
        UavBarrier(&barriers[0],g_nr.modelOutput.resource);
        list->ResourceBarrier(1,barriers);
        NrConstants c = constants;
        c.mode = NR_MODE_UNCOVER;
        Dispatch(list,g_nr.pipeline,t,c,modelX,modelY);
    }

    // 5: transition P1 for scene reads.
    count = 0;
    Transition(&barriers[count++], g_nr.modelOutput.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (dump)
        Transition(&barriers[count++], g_nr.dump.resource, D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(count, barriers);
    const bool layered=delivered && runTwo &&
        SecondRun(list,f,s,ui,constants,base,reset!=0,skyMask,frameIndex);
    if (timing)
        list->EndQuery(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps + 3);
    if(delivered && !layered && WantsSecond(s) && budget.second.w &&
       (budget.second!=budget.locked || budget.secondPreset!=budget.preset))
    {
        // A failed alternate must not move a healthy P1 or retry the bad pair
        // every frame. Try the original P2 handle/grid on the next recording.
        budget.Commit(budget.locked);
        second.failed=false;
        second.have=false;
        StopTiming();
        if(focus.status.phase==FocusPhase::Locked || focus.status.phase==FocusPhase::NoFit)
            focus.status.phase=FocusPhase::Failed;
        Log("NR budget: alternate P2 unavailable, keeping P1 and returning P2 to the shared grid");
    }
    else if (scaled && delivered && runTwo && !layered)
    {
        g_nr.budgetRejected |= 1u << mode;
        Log("NR budget: second pass rejected the subrect, retrying at full size");
    }
    if (delivered && focus.status.phase==NrBudget::Phase::Waiting)
        FocusCapture(list,base,f,s,constants,frameView,exposureV,depth,sky ? &control : nullptr,skyMask,layered);
    if (fit)
    {
        Dispatch(list, g_nr.fitPipeline, fitTable, constants, modelX, modelY);
        Transition(&barriers[0], g_nr.slope.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(&barriers[1], g_nr.value.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(&barriers[2], g_nr.raw.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(3, barriers);
    }

    // 6: the composite, only if the model delivered. The statistics of its change (over the model's picture) and the
    // dump's first half read the Output before it, while it is still in NPSR.
    if (delivered)
    {
        if (stats)
        {
            NrConstants c = constants;
            c.mode = NR_STATS_GAIN;
            c.width = modelWidth;
            c.height = modelHeight;
            Dispatch(list, g_nr.statsPipeline, gainTable, c, Groups(modelWidth, 32), Groups(modelHeight, 32));
            // The fit's spread around the means the gain pass just summed, for the log's white balance.
            UavBarrier(&barriers[0], g_nr.stats.resource);
            list->ResourceBarrier(1, barriers);
            c.mode = NR_STATS_SPREAD;
            Dispatch(list, g_nr.statsPipeline, gainTable, c, Groups(modelWidth, 32), Groups(modelHeight, 32));
        }
        if (dump)
            DumpPasses(list, dumpTable, constants, NR_MODE_DUMP_BEFORE, layout);
        count = 0;
        Transition(&barriers[count++], f.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (lightingBuffer)
            Transition(&barriers[count++], g_nr.lighting.resource, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(count, barriers);
        float rangeSeconds = 0.0f;
        if (stabilize)
        {
            // Use this frame's proxy and model before compositing. Never sample a periodic log readback.
            NrConstants c = constants;
            c.mode = NR_STATS_STABILIZE;
            c.outWidth = f.motionWidth;
            c.outHeight = f.motionHeight;
            c.stepX = f.inputs.StepX(f.mvScaleX);
            c.stepY = f.inputs.StepY(f.mvScaleY);
            const double dt = now - g_nr.stabilityClock;
            const bool restart = reset != 0 || !g_nr.stability || dt <= 0.0 || dt > 0.5 ||
                                 g_nr.adaptiveDepth != stableDepth || g_nr.adaptiveMotion != stableMotion ||
                                 g_nr.renderScale != f.inputs.renderScale;
            c.seconds = restart ? 0.0f : float(dt);
            rangeSeconds = c.seconds;
            g_nr.stabilityClock = now;
            g_nr.stability = true;
            g_nr.adaptiveDepth = stableDepth;
            g_nr.adaptiveMotion = stableMotion;
            g_nr.renderScale = f.inputs.renderScale;
#ifdef BZ_CAPTURE
            if(proof.paired)
            {
                constexpr auto uavHT=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                constexpr auto srvHT=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                LayerBarrier(list,proof.ht.resource,uavHT,srvHT);
                LayerBarrier(list,proof.lighting.resource,D3D12_RESOURCE_STATE_COMMON,uavHT);
                const View mvHT=stableMotion?View{f.motion,motionView,true}:none;
                const View shownHT{ui->original.resource,ui->original.format};
                const View packedHT{ui->packed.resource,ui->packed.format};
                const View checkHT{ui->check.resource,ui->check.format};
                const View outHT{proof.ht.resource,proof.ht.format};
                const View depthHT=(showSky||stableDepth)?depthV:none;
                const unsigned statsHT=base+17*kTable;
                proof.altTable=base+18*kTable;
                proof.maskTable=base+19*kTable;
                WriteTable(statsHT,{depthHT,outHT,proxyV,exposureV,mvHT,shownHT,packedHT},frameView,&proof.lighting);
                WriteTable(proof.altTable,{depthHT,outHT,proxyV,exposureV,checkHT,shownHT,packedHT},frameView,&proof.lighting);
                NrConstants ch=c;
                Dispatch(list,g_nr.statsPipeline,statsHT,ch,1,1);
                UavBarrier(&barriers[0],proof.lighting.resource);
                list->ResourceBarrier(1,barriers);
                ch.mode=NR_STATS_REGIONS;
                Dispatch(list,g_nr.statsPipeline,statsHT,ch,ch.lightCols,ch.lightRows);
                list->ResourceBarrier(1,barriers);
            }
#endif
            Dispatch(list, g_nr.statsPipeline, compositeTable, c, 1, 1);
            UavBarrier(&barriers[0], g_nr.lighting.resource);
            list->ResourceBarrier(1, barriers);
            c.mode = NR_STATS_REGIONS;
            Dispatch(list, g_nr.statsPipeline, compositeTable, c, c.lightCols, c.lightRows);
            list->ResourceBarrier(1, barriers);
        }
        if (g_nr.frames.load(std::memory_order_relaxed) == 0)
        {
            const float seconds = s.badgeSeconds;
            g_nr.badgeUntil = seconds > 0.0f ? LogClock() + double(seconds) : 0.0;
            g_nr.badgeSize = f.height / 40 > 8 ? f.height / 40 : 8;
        }
        constants.mode = NR_MODE_COMPOSITE;
        constants.badgeSize = LogClock() < g_nr.badgeUntil ? g_nr.badgeSize : 0;
        unsigned finalTable=ui ? uiOutputTable : compositeTable;
        if (layered)
        {
            finalTable=base+14*kTable;
            const View bands={second.layers.resource,second.layers.format};
            const View check=ui ? View{ui->check.resource,ui->check.format}:none;
            const View shown=ui ? View{ui->original.resource,ui->original.format}:none;
            WriteTable(finalTable,{(showSky||stableDepth)?depthV:none,modelV,proxyV,ui?bands:exposureV,
                check,shown,ui?displayMask:bands},frameView,lightingBuffer);
            SetLayerMix(constants,s.passDetail,s.passLight);
        }
        if (ui && ui->companion)
        {
            constants.reserved|=NR_SHARE_SCENE;
            WriteTextureUav(finalTable+kUav2,ui->companion->resource,ui->companion->format);
        }
        RenderComparisons(list,ui,f,constants,finalTable,groupsX,groupsY);
#ifdef BZ_CAPTURE
        if(proof.paired)
        {
            LayerBarrier(list,proof.ht.resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            LayerBarrier(list,proof.lighting.resource,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
        }
#endif
        if (match)
        {
            // Measure the same scene as the composite, including pass weights,
            // without the split, grade or any writes to the companion image.
            auto r = NrWhite::RangeProbe(constants);
            r.seconds = rangeSeconds;
            const unsigned cols = NrRangeCols(f.width), rows = NrRangeRows(f.height);
            Dispatch(list, g_nr.pipeline, finalTable, r, Groups(2 * cols, 8), Groups(rows, 8));
            UavBarrier(&barriers[0], g_nr.lighting.resource);
            UavBarrier(&barriers[1], f.output);
            list->ResourceBarrier(2, barriers);
            r.mode = NR_STATS_RANGE;
            Dispatch(list, g_nr.statsPipeline, finalTable, r, 1, 1);
            list->ResourceBarrier(1, barriers);
            constants.reserved |= NR_MATCH_RANGE;
        }
        Dispatch(list, g_nr.pipeline, finalTable, constants, groupsX, groupsY);
        if (layered)
            LayerBarrier(list,second.layers.resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        constants.badgeSize = 0;
        if (stabilize && stats && logStats)
        {
            // Copy only the sky and regional summaries ahead of the main tagged statistics copy. No extra per-frame readback.
            CopyOut(list, g_nr.lighting, g_nr.statsReadback,
                    (frameIndex % kStatsSlots) * kStatsSlotBytes + NR_S_WORDS * 4, NR_SKY_OFFSET, NR_SKY_WORDS * 4);
        }
        else if (lightingBuffer)
        {
            Transition(&barriers[0], g_nr.lighting.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COMMON);
            list->ResourceBarrier(1, barriers);
        }
        if (dump)
        {
            Transition(&barriers[0], f.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, barriers);
            DumpPasses(list, dumpTable, constants, NR_MODE_DUMP_AFTER, layout);
            Transition(&barriers[0], f.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, barriers);
        }
        g_nr.frames.fetch_add(1, std::memory_order_relaxed);
        if (g_nr.failRun != 0)
        {
            LogModelRecovered(g_nr.failRun);
            g_nr.failRun = 0;
        }
    }
    else
    {
        Transition(&barriers[0], f.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, barriers);
        g_nr.failed.fetch_add(1, std::memory_order_relaxed);
        if (g_nr.failRun++ == 0)
            LogModelFailure(result);
        else if (g_nr.failRun >= kFailuresBeforeOff)
            Off("the model failed 600 evaluations in a row");
    }

    // The preview picture for the menu, from the proxy or the model's output while both are still readable. A frame
    // the model did not deliver renders none, so the menu keeps the last.
    if (preview && delivered)
    {
        NrConstants c = constants;
        c.mode = NR_MODE_PREVIEW;
        c.scale = g_nr.previewScale;
        c.outWidth = g_nr.preview.width;
        c.outHeight = g_nr.preview.height;
        if (s.zebra)
            c.flags |= NR_FLAG_ZEBRA;
        if (s.preview == Preview::Output)
            c.flags |= NR_FLAG_PREVIEW_OUTPUT;
        Transition(&barriers[0], g_nr.preview.resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, barriers);
        Dispatch(list, g_nr.pipeline, previewTable, c, Groups(c.outWidth, 8), Groups(c.outHeight, 8));
        Transition(&barriers[0], g_nr.preview.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, barriers);
        PublishPicture(frameIndex);
        g_nr.previewSchedule.Advance(now, kPreviewSeconds);
    }

    // The copies the CPU reads a few frames from now.
    if (stats)
    {
        CopyOut(list, g_nr.stats, g_nr.statsReadback, (frameIndex % kStatsSlots) * kStatsSlotBytes);
        g_nr.statsInfo = Info(f, s, source, constants, frameIndex, feature);
        g_nr.statsInfo.modelRan = delivered;
        g_nr.statsForLog = logStats;
        g_nr.statsPending = true;
    }
    if (dump)
    {
        CopyOut(list, g_nr.dump, g_nr.dumpReadback, 0);
        g_nr.dumpInfo = Info(f, s, source, constants, frameIndex, feature);
        g_nr.dumpInfo.modelRan = true;
        g_nr.dumpWanted.store(false, std::memory_order_relaxed);
        g_nr.dumpState.store(kDumpRecorded, std::memory_order_relaxed);
    }

    // 7: back to how they arrived (Output already is).
    count = 0;
    if(ui)
        Transition(&barriers[count++],ui->check.resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if(ui)
        Transition(&barriers[count++],ui->packed.resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(&barriers[count++], g_nr.proxy.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(&barriers[count++], g_nr.modelOutput.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!f.lensAligned && g_nr.depthClone.resource != nullptr)
        Transition(&barriers[count++], g_nr.depthClone.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
    if (!f.lensAligned && g_nr.motionClone.resource != nullptr)
        Transition(&barriers[count++], g_nr.motionClone.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COPY_DEST);
    if (meter)
        Transition(&barriers[count++], g_nr.scene.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (dilate)
        Transition(&barriers[count++], g_nr.dilated.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (sky)
        Transition(&barriers[count++], control.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (fit)
    {
        Transition(&barriers[count++], g_nr.slope.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(&barriers[count++], g_nr.value.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(&barriers[count++], g_nr.raw.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    list->ResourceBarrier(count, barriers);
    if (timing)
    {
        list->EndQuery(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps + 4);
        list->ResolveQueryData(g_nr.queries, D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimestamps, kTimestamps,
                               g_nr.timingReadback.resource, uint64_t(timingSlot) * kTimestamps * 8);
        g_nr.timed[timingSlot] = delivered && (!WantsSecond(s) || layered) && !focus.capturedNow;
    }
    if (delivered && focus.status.phase==NrBudget::Phase::Testing)
        FocusReplay(list,base);
}

// ---------------------------------------------------------------------------------------------------------------
// The background thread: reads dlssnr.ini again when it changes, asks the render thread for a
// frame's statistics every StatsLog seconds and logs them, asks for a frame dump every DumpEvery seconds and writes
// it. It never takes g_lock and never touches the GPU.

// The value below which `fraction` of the pixels lie, from a histogram of `bins` bins of 1/perEv EV from lowEv, as
// text: EV, or "black" / "<-16" / ">+8" when it falls outside the bins. `black`, `below` and `above` count the pixels
// under everything, under the first bin and over the last.
void Percentile(const uint32_t* hist, unsigned bins, int lowEv, int perEv, uint64_t black, uint64_t below,
                uint64_t above, double fraction, char* out, size_t size)
{
    uint64_t total = black + below + above;
    for (unsigned i = 0; i < bins; ++i)
        total += hist[i];
    if (total == 0)
    {
        snprintf(out, size, "-");
        return;
    }
    const double target = fraction * double(total);
    double seen = double(black);
    if (target < seen)
    {
        snprintf(out, size, "black");
        return;
    }
    seen += double(below);
    if (target < seen)
    {
        snprintf(out, size, "<%+d", lowEv);
        return;
    }
    for (unsigned i = 0; i < bins; ++i)
    {
        if (hist[i] != 0 && target < seen + double(hist[i]))
        {
            const double within = (target - seen) / double(hist[i]);
            snprintf(out, size, "%+.2f", double(lowEv) + (double(i) + within) / double(perEv));
            return;
        }
        seen += double(hist[i]);
    }
    snprintf(out, size, ">%+d", lowEv + int(bins) / perEv);
}

double Share(uint32_t part, uint32_t whole) { return whole != 0 ? 100.0 * double(part) / double(whole) : 0.0; }

const char* const kWhiteSourceText[] = { "exposure", "manual", "scene", "auto" };

void LogSample(const Sample& sample)
{
    const FrameInfo& info = sample.info;
    const uint32_t* w = sample.words;
    const uint32_t* c = w + NR_S_COUNTS;
    const bool linear = (info.flags & NR_FLAG_LINEAR_HDR) != 0;
    const float white = FloatBits(c[NR_C_WHITE]);
    const float largest = FloatBits(c[NR_C_MAX_BITS]);
    const uint32_t pixels = c[NR_C_PIXELS];
    const uint32_t finite = pixels - c[NR_C_NONFINITE];
    // Black pixels are not in the histograms; the ones below and above their range are counted apart.
    const uint64_t black = c[NR_C_BLACK];
    char p[6][16], lum[2][16], gain[3][16];
    const double points[6] = { 0.01, 0.10, 0.50, 0.90, 0.99, 0.999 };
    for (int i = 0; i < 6; ++i)
        Percentile(w + NR_S_MAX_HIST, NR_HIST_BINS, NR_HIST_EV_MIN, NR_HIST_PER_EV, black, c[NR_C_BELOW],
                   c[NR_C_ABOVE], points[i], p[i], sizeof p[i]);
    // The luminance histogram has no counts of its own below and above its range: what is outside it is left out.
    uint32_t lumCounted = 0;
    for (unsigned i = 0; i < NR_HIST_BINS; ++i)
        lumCounted += w[NR_S_LUM_HIST + i];
    const uint64_t lumOutside = finite > lumCounted ? finite - lumCounted : 0;
    Percentile(w + NR_S_LUM_HIST, NR_HIST_BINS, NR_HIST_EV_MIN, NR_HIST_PER_EV, lumOutside, 0, 0, 0.50, lum[0],
               sizeof lum[0]);
    Percentile(w + NR_S_LUM_HIST, NR_HIST_BINS, NR_HIST_EV_MIN, NR_HIST_PER_EV, lumOutside, 0, 0, 0.99, lum[1],
               sizeof lum[1]);
    const double gainPoints[3] = { 0.01, 0.50, 0.99 };
    for (int i = 0; i < 3; ++i)
        Percentile(w + NR_S_GAIN_HIST, NR_GAIN_BINS, NR_GAIN_EV_MIN, NR_GAIN_PER_EV, 0, 0, 0, gainPoints[i], gain[i],
                   sizeof gain[i]);

    char line[1400];
    size_t length = 0;
    auto add = [&](const char* format, auto... args) {
        if (length + 1 < sizeof line)
        {
            const int written = snprintf(line + length, sizeof line - length, format, args...);
            if (written > 0)
                length += size_t(written) < sizeof line - length ? size_t(written) : sizeof line - length - 1;
        }
    };
    add("stats: frame %llu, %s %ux%u, %s", static_cast<unsigned long long>(info.frame),
        info.feature == 13 ? "RR" : "SR", info.width, info.height, linear ? "linear HDR" : "tonemapped");
    if (linear)
    {
        char preExposure[24], exposure[24];
        snprintf(preExposure, sizeof preExposure, info.havePreExposure ? "%.4g" : "absent", double(info.preExposure));
        // "exposure" is the game's exposure texture; with the scene white point, t3 holds our own instead.
        const bool gameExposure = (info.flags & NR_FLAG_EXPOSURE) != 0 && info.whiteSource == WhiteSource::Exposure;
        snprintf(exposure, sizeof exposure, gameExposure ? "%.4g" : "-", double(FloatBits(c[NR_C_EXPOSURE])));
        add(": W %.4g (WhiteSource %s, pre-exposure %s, exposure %s, WhiteEV %+.2f)", double(white),
            kWhiteSourceText[unsigned(info.whiteSource) % 4], preExposure, exposure, double(info.whiteEV));
    }
    add("; largest channel / W in EV: p1 %s, p10 %s, p50 %s, p90 %s, p99 %s, p99.9 %s, max %+.2f (value %.4g); "
        "luminance / W: p50 %s, p99 %s",
        p[0], p[1], p[2], p[3], p[4], p[5], largest > 0.0f && white > 0.0f ? std::log2(double(largest / white)) : -99.0,
        double(largest), lum[0], lum[1]);
    if (linear)
    {
        if (info.flags & NR_FLAG_AUTO_INPUT) add(" [auto HDR input]");
        add("; Shoulder %.2f: in it %.2f%%, compressed >3 EV %.2f%%", double(info.shoulder),
            Share(c[NR_C_SHOULDER], pixels), Share(c[NR_C_HEAVY], pixels));
    }
    add("; 0 in 8 bits %.2f%%, black %.2f%%, negative %.2f%%, not finite %u", Share(c[NR_C_DARK], pixels),
        Share(c[NR_C_BLACK], pixels), Share(c[NR_C_NEGATIVE], pixels), c[NR_C_NONFINITE]);
    const bool pure = (info.flags & NR_FLAG_PURE) != 0;
    if ((info.flags & NR_FLAG_PROTECT) != 0)
    {
        add("; Pure NR+ (exposure stability %s%s%s, proxy gain for reference only)",
            (info.flags & NR_FLAG_STABILIZE) ? "adaptive" : "off",
            (info.flags & NR_FLAG_STABLE_DEPTH) ? " + depth" : "",
            (info.flags & NR_FLAG_STABLE_MOTION) ? " + motion" : "");
        const uint32_t* sky = sample.sky;
        if (info.modelRan && (info.flags & NR_FLAG_STABILIZE) && sky[27] == uint32_t(info.frame + 1))
        {
            add("; regions (valid, tracked, active) %u, %u, %u, peak %.4f EV",
                sky[28], sky[29], sky[30], double(sky[31]) / 4096.0);
            if (info.flags & NR_FLAG_STABLE_DEPTH)
                add(", layers %u/%u/%u, multi %u", sky[32], sky[33], sky[34], sky[35]);
            if ((info.flags & NR_FLAG_RELATIVE_DEPTH) && sky[19] == uint32_t(info.frame + 1))
                add(", relative depth (%s)", sky[18] == 1 ? "high end" : sky[18] == 2 ? "low end" : "symmetric");
            else if (info.flags & NR_FLAG_LINEAR_DEPTH)
                add(", linear depth");
        }
        if (info.modelRan && (info.flags & NR_FLAG_STABILIZE) && (info.flags & NR_FLAG_STABLE_DEPTH) &&
            !(info.flags & NR_DEPTH_NO_SKY) && sky[0] == uint32_t(info.frame + 1) &&
            sky[7] == sky[0] && sky[15] == sky[0])
        {
            add("; sky %s %.2f%%", (info.flags & NR_FLAG_NR_SKY) ? "NR" : "bypass",
                Share(sky[1], NR_STABLE_SAMPLES));
            if (info.flags & NR_FLAG_NR_SKY)
                add(", correction EV (dim, bright) %+.4f, %+.4f (%u samples)",
                    double(FloatBits(sky[12])), double(FloatBits(sky[13])), sky[14]);
            if (sky[2] >= 32)
                add(", sky mean abs step EV/frame (input, NR gain) %.4f, %.4f",
                    double(FloatBits(sky[5])), double(FloatBits(sky[6])));
        }
    }
    if (info.modelRan)
        add("; model change x DetailStrength %.2f in EV: p1 %s, p50 %s, p99 %s, beyond MaxGainEV %.2f: %.2f%% / %.2f%%, "
            "colour changed %.2f%%",
            double(info.detail), gain[0], gain[1], gain[2], double(info.maxGain), Share(c[NR_C_GAIN_LOW], c[NR_C_GAIN_PIXELS]),
            Share(c[NR_C_GAIN_HIGH], c[NR_C_GAIN_PIXELS]), Share(c[NR_C_COLOUR], c[NR_C_GAIN_PIXELS]));
    else
        add("; the model did not deliver this frame");
    add("; settings #%u", info.generation);
    if ((info.flags & NR_FLAG_SCALED) != 0)
        add("; ModelScale: model input %ux%u", info.modelWidth, info.modelHeight);
    if (info.modelRan && !pure)
    {
        // The frame as a whole (NR_S_GLOBAL): the model's white balance, fitted on the greyish parts of its picture as
        // nr.hlsl's CastTint does (with the greyish pixels' mean tint beside it, which their changes of saturation pull
        // away from it), and what it turns a grey into at DetailStrength x ColourStrength; its brightness change,
        // weighted by luminance; then a prediction of a grey below the shoulder after the composite, from those
        // numbers alone: no pixel of the result is looked at (tools/nrloop.py measures the result itself).
        double global[NR_GLOBALS];
        const double statsScale = NrStatsScale(info.modelWidth, info.modelHeight);
        for (unsigned i = 0; i < NR_GLOBALS; ++i)
            global[i] = double(int32_t(w[NR_S_GLOBAL + i])) / statsScale;
        const double weight = global[NR_G_WEIGHT];
        if (weight > 0.0 && global[NR_G_IN_G] > 0.0)
        {
            const double k = double(info.detail) * double(info.colour);
            const double grey = global[NR_G_GREY];
            const double meanR = grey > 0.0 ? global[NR_G_TINT_R] / grey : 0.0;
            const double meanB = grey > 0.0 ? global[NR_G_TINT_B] / grey : 0.0;
            // CastTint's white balance, before its shrink: the intercept, its slope's share weighed by how far the fit
            // reaches to grey (d^2). With less grey than the sums' rounding uncertainty, both use the mean alone.
            double tr = meanR, tb = meanB, reach = 0.0;
            const double groups = double((info.modelWidth + 31) / 32) * double((info.modelHeight + 31) / 32);
            if (grey * statsScale > 0.5 * groups)
            {
                const double cr = global[NR_G_CHROMA_R] / grey, cb = global[NR_G_CHROMA_B] / grey;
                const double ridge = NR_GREY_SPREAD * NR_GREY_SPREAD + 0.5 * groups / (grey * statsScale);
                const double rr = global[NR_G_RR] / grey + ridge, rb = global[NR_G_RB] / grey;
                const double bb = global[NR_G_BB] / grey + ridge;
                const double det = rr * bb - rb * rb;
                if (det > 0.0)
                {
                    const double mr = (bb * cr - rb * cb) / det, mb = (rr * cb - rb * cr) / det;
                    reach = std::max(mr * cr + mb * cb, 0.0);
                    const double trust = NR_GREY_REACH / (NR_GREY_REACH + reach);
                    tr -= trust * (mr * global[NR_G_R_TINT_R] / grey + mb * global[NR_G_B_TINT_R] / grey);
                    tb -= trust * (mr * global[NR_G_R_TINT_B] / grey + mb * global[NR_G_B_TINT_B] / grey);
                }
            }
            // What TakeCastOff divides out: 1 - GlobalColour of it, less where little grey was found (NR_GREY_PRIOR).
            const double found = grey > 0.0 ? grey / (grey + NR_GREY_PRIOR * double(c[NR_C_GAIN_PIXELS])) : 0.0;
            const double taken = (1.0 - double(info.globalColour)) * found;
            // A grey under a share of the tint: its colour (2^tr, 1, 2^tb) over its luminance, then k of the change.
            auto shown = [k](double share, double tR, double tB, double* rg, double* bg) {
                const double r = std::exp2(share * tR), b = std::exp2(share * tB);
                const double y = 0.2126 * r + 0.7152 + 0.0722 * b;
                const double gr = 1.0 + k * (1.0 / y - 1.0);
                *rg = (1.0 + k * (r / y - 1.0)) / gr;
                *bg = (1.0 + k * (b / y - 1.0)) / gr;
            };
            double rg, bg, keptRg, keptBg;
            shown(1.0, tr, tb, &rg, &bg);
            shown(1.0 - taken, tr, tb, &keptRg, &keptBg);
            const double brightness = double(info.detail) * global[NR_G_GAIN] / weight;
            add("; frame: input R/G %.4f B/G %.4f; the model's cast at DetailStrength x ColourStrength %.2f: grey R/G "
                "x%.4f B/G x%.4f (white balance R/G x%.4f B/G x%.4f, fitted on %.1f%% of its picture in greys, d^2 %.1f, "
                "whose mean tint is R/G x%.4f B/G x%.4f); its mean brightness change %+.3f EV; predicted %s "
                "(effective GlobalColour %.2f, %.0f%% of the white balance taken off): grey R/G x%.4f B/G x%.4f",
                global[NR_G_IN_R] / global[NR_G_IN_G], global[NR_G_IN_B] / global[NR_G_IN_G], k, rg, bg, std::exp2(tr),
                std::exp2(tb), Share(uint32_t(grey), c[NR_C_GAIN_PIXELS]), reach, std::exp2(meanR), std::exp2(meanB),
                brightness, info.colourCorrection ? "before colour correction" : "after the composite",
                double(info.globalColour), 100.0 * taken, keptRg, keptBg);
        }
    }
    Log("%s", line);
}

// The .bzdump file (tools/bzdump.py reads it): this header, then the GPU's block exactly as nr.hlsl wrote it.
struct DumpHeader
{
    char magic[8];          // "BZDUMP1"
    uint32_t headerBytes;   // sizeof(DumpHeader)
    uint32_t blockBytes;    // the GPU block that follows
    uint64_t frame;         // our frame counter
    uint32_t width, height; // the frame
    uint32_t scale, reducedWidth, reducedHeight;
    uint32_t cropWidth, cropHeight, cropX, cropY;
    uint32_t pictures; // NR_DUMP_PICTURES
    uint32_t flags;    // NrConstants.flags
    uint32_t outputFormat; // DXGI_FORMAT
    uint32_t feature;      // 1 SR, 13 RR
    uint32_t generation;   // the settings snapshot
    uint32_t inputType, whiteSource;
    float preExposure; // NaN when the game gave none
    float whiteScale;  // pre-exposure (or 1) x 2^WhiteEV, before the exposure texture divides it
    float whiteEV, shoulder, detail, colour, maxGain, highlight;
    char exe[64]; // the game's executable, without .exe, UTF-8
};
static_assert(sizeof(DumpHeader) == 184, "tools/bzdump.py reads this layout");

// "witcher3" for the file name and the header.
void ExeName(wchar_t* out, size_t size)
{
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* name = L"game";
    if (length != 0 && length < MAX_PATH)
    {
        const wchar_t* slash = wcsrchr(path, L'\\');
        name = slash != nullptr ? slash + 1 : path;
        wchar_t* dot = wcsrchr(path, L'.');
        if (dot != nullptr && dot > name)
            *dot = L'\0';
    }
    wcsncpy_s(out, size, name, _TRUNCATE);
}

void WriteDump(unsigned index)
{
    FrameInfo info = g_nr.dumpInfo;
    if (info.flags & NR_FLAG_AUTO_INPUT)
    {
        const auto* data = g_nr.dumpReadback.mapped;
        memcpy(&info.whiteEV, data + NR_D_INPUT_FIT * 4, 4);
        memcpy(&info.shoulder, data + (NR_D_INPUT_FIT + 1) * 4, 4);
        float w, game;
        memcpy(&w, data + NR_D_WHITE * 4, 4);
        memcpy(&game, data + NR_D_EXPOSURE * 4, 4);
        info.whiteScale = w * (game > 0 ? game : 1.0f);
        if (!(game > 0)) info.whiteSource = WhiteSource::Scene;
    }
    const DumpLayout layout = Layout(info.width, info.height);
    wchar_t folder[MAX_PATH];
    if (!LocalFolder(L"dumps", folder, MAX_PATH))
    {
        Log("NR: no folder for frame dumps under %%LOCALAPPDATA%%\\Banana-Zero; dump dropped");
        return;
    }
    wchar_t exe[64];
    ExeName(exe, 64);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%ls\\%ls-%04u%02u%02u-%02u%02u%02u-f%llu.bzdump", folder, exe, unsigned(now.wYear),
               unsigned(now.wMonth), unsigned(now.wDay), unsigned(now.wHour), unsigned(now.wMinute),
               unsigned(now.wSecond), static_cast<unsigned long long>(info.frame));

    DumpHeader header = {};
    memcpy(header.magic, "BZDUMP1", 8);
    header.headerBytes = sizeof header;
    header.blockBytes = uint32_t(layout.bytes);
    header.frame = info.frame;
    header.width = info.width;
    header.height = info.height;
    header.scale = NR_DUMP_SCALE;
    header.reducedWidth = layout.reducedWidth;
    header.reducedHeight = layout.reducedHeight;
    header.cropWidth = layout.cropWidth;
    header.cropHeight = layout.cropHeight;
    header.cropX = layout.cropX;
    header.cropY = layout.cropY;
    header.pictures = NR_DUMP_PICTURES;
    header.flags = info.flags;
    header.outputFormat = uint32_t(info.format);
    header.feature = info.feature;
    header.generation = info.generation;
    header.inputType = unsigned(info.inputType);
    header.whiteSource = unsigned(info.whiteSource);
    header.preExposure = info.havePreExposure ? info.preExposure : std::nanf("");
    header.whiteScale = info.whiteScale;
    header.whiteEV = info.whiteEV;
    header.shoulder = info.shoulder;
    header.detail = info.detail;
    header.colour = info.colour;
    header.maxGain = info.maxGain;
    header.highlight = 0.0f; // HighlightRestore, retired in v0.3.0: the field stays so that older dumps still read
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, header.exe, int(sizeof header.exe) - 1, nullptr, nullptr);

    const HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        Log("NR: frame dump %ls not written (%lu)", path, GetLastError());
        return;
    }
    DWORD written = 0;
    bool ok = WriteFile(file, &header, sizeof header, &written, nullptr) && written == sizeof header;
    const uint8_t* data = g_nr.dumpReadback.mapped;
    uint64_t left = layout.bytes;
    while (ok && left != 0)
    {
        const DWORD chunk = DWORD(left < (16u << 20) ? left : (16u << 20));
        ok = WriteFile(file, data, chunk, &written, nullptr) && written == chunk;
        data += chunk;
        left -= chunk;
    }
    CloseHandle(file);
    Log("NR: frame dump %u of at most %u, frame %llu: %ls (%.1f MB)%s", index, kMaxDumps,
        static_cast<unsigned long long>(info.frame), path, double(layout.bytes + sizeof header) / 1048576.0,
        ok ? "" : "; writing it failed");
}

DWORD WINAPI Worker(void*)
{
    double nextStats = 0.0;
    double nextDump = 0.0;
    unsigned dumps = 0;
    bool dumpLimitSaid = false;
    while (!g_nr.off.load(std::memory_order_acquire) || g_nr.dumpState.load(std::memory_order_acquire) == kDumpReady)
    {
        Sleep(250);
        SettingsReloadIfChanged();
        const Settings s = SettingsCurrent();
        const double now = LogClock();

        if (g_sampleState.load(std::memory_order_acquire) == 1)
        {
            LogSample(g_sample);
            g_sampleState.store(0, std::memory_order_release);
        }
        if (s.statsSeconds > 0.0f)
        {
            if (now >= nextStats)
            {
                g_nr.statsWanted.store(true, std::memory_order_relaxed);
                nextStats = now + double(s.statsSeconds);
            }
        }
        else
        {
            g_nr.statsWanted.store(false, std::memory_order_relaxed);
            nextStats = 0.0;
        }

        int ready = kDumpReady;
        if (g_nr.dumpState.compare_exchange_strong(ready, kDumpWriting, std::memory_order_acquire))
        {
            WriteDump(++dumps);
            g_nr.dumpState.store(kDumpIdle, std::memory_order_release);
        }
        if (s.dumpSeconds > 0.0f && dumps < kMaxDumps)
        {
            // The first a little after dumps are switched on (or NR starts), then every DumpEvery seconds.
            if (nextDump == 0.0)
                nextDump = now + (s.dumpSeconds < 20.0f ? double(s.dumpSeconds) : 20.0);
            if (now >= nextDump)
            {
                g_nr.dumpWanted.store(true, std::memory_order_relaxed);
                nextDump = now + double(s.dumpSeconds);
            }
        }
        else
        {
            g_nr.dumpWanted.store(false, std::memory_order_relaxed);
            nextDump = 0.0;
            if (dumps >= kMaxDumps && !dumpLimitSaid)
            {
                dumpLimitSaid = true;
                Log("NR: %u frame dumps written; no more in this process", dumps);
            }
        }
    }
    return 0;
}

void StartWorker()
{
    if (g_nr.workerStarted)
        return;
    g_nr.workerStarted = true;
    const HANDLE thread = CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr);
    if (thread != nullptr)
        CloseHandle(thread);
    else
        Log("NR: the background thread did not start (%lu): dlssnr.ini is not read again, no statistics, no dumps",
            GetLastError());
}

// What the menu is told (NrStatus). The render thread writes it under g_statusLock (after g_lock, never the other
// way round); the menu holds the lock only to copy it out.
SRWLOCK g_statusLock = SRWLOCK_INIT;
NrStatusState g_status = {};
// Written only under g_lock. These are observations, never authority to write.
struct LateObservation
{
    double when{-10};
    unsigned candidate{};
    uint64_t owner{};
    const char* reason{};
} lateInfo;
// The observer rejects unrelated recordings before taking the render lock.
// Carry a diagnostic only. No hint returned here grants access to a resource.
std::atomic<const char*> rejectedHud{};
std::atomic<bool> fgObserved{};
unsigned fgSeenUntil{};
LateObservation uiInfo;

struct Evaluation
{
    Frame frame;
    NrBlock block = NrBlock::None;
    unsigned lateStage{};
    unsigned uiRole{};
    bool paired{};
    Settings settings;
};

// Report the inputs even before the first usable frame. Do not give the UI
// stale capabilities from a successful evaluation after a source/format switch.
void PublishStatus(const Evaluation& current, unsigned feature, Skip skip)
{
    const Frame& f = current.frame;
    const Settings& s = current.settings;
    NrBlock block = current.block;
    if (skip == kSkipTypedLoad)
        block = NrBlock::Writable;
    // Single misses of list state are common during loading. Do not disable
    // the controls on a transient miss, or keep displaying a stale success.
    if (skip == kSkipState)
    {
        if (g_nr.missingStates < 3)
            ++g_nr.missingStates;
        if (g_nr.missingStates == 3)
            block = NrBlock::State;
    }
    else
        g_nr.missingStates = 0;
    if (skip == kSkipNone && g_nr.failRun)
        block = NrBlock::Model;
    if (block != NrBlock::None)
    {
        if (g_nr.haveEncodeKey)
            g_nr.guideGap = true;
        g_nr.stability = false;
    }

    NrInputs inputs = f.inputs;
    if (s.inputType != InputType::Auto)
        inputs.range = NrRange::Override;
    inputs.meterFailed = g_nr.meterFailed;
    inputs.maskFailed = g_nr.maskFailed;
    inputs.dilateFailed = g_nr.dilatedFailed;
    inputs.lightingFailed = g_nr.lightingFailed;
    inputs.previewFailed = g_nr.previewFailed;
    const bool linear = LinearHdr(f, s);
    const bool autoInput = s.adaptive && s.matchRange && !f.displayFlags && !inputs.meterFailed && !inputs.lightingFailed;
    const auto white = linear ? inputs.White(autoInput ? WhiteSource::Auto : s.whiteSource) : WhiteSource::Manual;
    const bool live = skip == kSkipNone && block == NrBlock::None;

    // Rate-limit changes (e.g. a game alternates exposure textures in two views).
    // No pixel readback, timing wait or settings write for the capability display.
    static unsigned changes = 0;
    const double now = LogClock();
    AcquireSRWLockExclusive(&g_statusLock);
    const bool changed = !g_status.observed || g_status.block != block || g_status.feature != feature ||
                         g_status.inputs.depth != inputs.depth || g_status.inputs.motion != inputs.motion ||
                         g_status.inputs.projection != inputs.projection || g_status.inputs.inverted != inputs.inverted ||
                         g_status.inputs.highResDepth != inputs.highResDepth || g_status.white != white ||
                         g_status.inputs.range != inputs.range || g_status.linear != linear ||
                         g_status.inputs.renderScale != inputs.renderScale || g_status.inputs.flags != inputs.flags ||
                         g_status.inputs.inferredMotion != inputs.inferredMotion || g_status.inputs.preExposure != inputs.preExposure ||
                         g_status.inputs.texture != inputs.texture || g_status.inputs.badTexture != inputs.badTexture;
    g_status.observed = true;
    const bool recent = now - lateInfo.when < 0.5 && lateInfo.owner == g_nr.sourceId.load();
    g_status.lateStage = live ? current.lateStage : 0;
    g_status.paired = live && current.paired;
    g_status.lensAligned = g_status.lateStage && f.lensAligned;
    g_status.uiRole = live ? current.uiRole : 0;
    g_status.materialAvailable=f.materialAvailable;
    g_status.adaptiveFlags=live && MaterialCurrent(f)?f.adaptiveFlags:0;
    g_status.adaptiveFX=f.adaptiveFX;
    g_status.materialUsed=live && MaterialCurrent(f)?f.materialUsed:0;
    g_status.secondActive=live && second.active;
    g_status.secondPreset=g_status.secondActive ? second.preset : 0;
    g_status.secondWidth=g_status.secondActive ? second.lastWidth : 0;
    g_status.secondHeight=g_status.secondActive ? second.lastHeight : 0;
    g_status.secondFailed=second.failed;
    const auto& cal=layerMeter.Current();
    g_status.layerSamples=cal.count;
    g_status.layerLocked=cal.locked;
    g_status.layerFallback=cal.fallback;
    g_status.preFGSeen=fg.recent || fgSeenUntil>0;
    g_status.preFGUsed=g_status.uiRole && s.preFG && !fg.failed && !s.compare && !s.showSky &&
                       fg.recent && fg.current && fg.lastUsed && fg.lastUsed+1>=fg.current;
    g_status.lateCandidate = recent ? lateInfo.candidate : 0;
    g_status.stageNote = recent && lateInfo.reason ? lateInfo.reason : "No matching HUD-less tag";
    if (g_status.lateStage && !g_status.uiRole)
        g_status.stageNote=uiInfo.owner==g_nr.sourceId.load() && now-uiInfo.when<0.75 && uiInfo.reason ?
                           uiInfo.reason : "No verified UI mask";
    else if (!g_status.lateStage && !s.lateNR)
        g_status.stageNote="Pinned to DLSS output";
    static unsigned reports{};
    static const char* lastNote{};
    static unsigned lastRoute=~0u;
    const unsigned route=!live ? 0u : !g_status.lateStage ? 1u : g_status.uiRole ? 4u : g_status.paired ? 3u : 2u;
    if (reports<60 && (lastRoute!=route || (route==1 && lastNote!=g_status.stageNote)))
    {
        const char* paths[]={"idle","SR/RR","pre-UI","paired","native UI"};
        Log("NR stage: request=%u active=%s transfer=%u reason=%s",s.lateNR,paths[route],g_status.lateStage,
            route && route!=4 ? g_status.stageNote : "-");
        ++reports;lastRoute=route;lastNote=g_status.stageNote;
    }
    g_status.pending = skip == kSkipCreated || skip == kSkipWaiting || skip == kSkipInFlight || skip == kSkipState;
    g_status.inputs = inputs;
    g_status.block = block;
    g_status.white = white;
    g_status.width = f.width;
    g_status.height = f.height;
    g_status.feature = feature;
    g_status.format = int(f.outputDesc.Format);
    g_status.hdr = f.hdr;
    g_status.linear = linear;
    g_status.havePreExposure = f.havePreExposure;
    g_status.exposureTexture = inputs.texture;
    g_status.lastEvaluateAt = now;
    g_status.attempted = g_nr.attempted.load(std::memory_order_relaxed);
    g_status.off = g_nr.off.load(std::memory_order_relaxed);
    g_status.offReason = g_nr.offReason.load(std::memory_order_relaxed);
    g_status.ready = g_nr.ready;
    g_status.haveFeature = g_nr.handle != nullptr;
    g_status.creates = g_nr.creates;
    g_status.model = g_nr.model;
    g_status.driverCaps = g_nr.driverCaps;
    g_status.modelStats = g_nr.modelStats;
    g_status.requestedPreset = g_nr.requestedPreset;
    g_status.activePreset = g_nr.handle ? g_nr.model.ResolvePreset(g_nr.createdPreset) : 0;
    g_status.presetPending = g_nr.handle && ModelPresetKey(g_nr.model, g_nr.createdPreset) !=
                                                ModelPresetKey(g_nr.model, g_nr.requestedPreset);
    g_status.frames = g_nr.frames.load(std::memory_order_relaxed);
    g_status.failed = g_nr.failed.load(std::memory_order_relaxed);
    g_status.evaluatesSeen = g_nr.evaluatesSeen;
    g_status.sinceCreate = g_nr.evaluatesSeen - g_nr.createdAt;
    g_status.budget = g_nr.budget.profile;
    g_status.focus = focus.status;
    g_status.modelWidth = g_nr.modelWidth;
    g_status.modelHeight = g_nr.modelHeight;
    g_status.adaptive = live && g_nr.stability && !g_status.off && g_status.haveFeature;
    g_status.adaptiveDepth = g_status.adaptive && g_nr.adaptiveDepth;
    g_status.adaptiveMotion = g_status.adaptive && g_nr.adaptiveMotion;
    g_status.haveTiming = live && g_nr.samples != 0;
    g_status.gpuMs = g_nr.passMs;
    g_status.modelMs = g_nr.modelMs;
    ReleaseSRWLockExclusive(&g_statusLock);
    if (changed && Logged(++changes))
    {
        if (block != NrBlock::None)
            Log("NR inputs: %s bypass, %s", feature == 13 ? "RR" : "SR", NrBlockReason(block));
        else
            Log("NR inputs: %s %ux%u%s, %s, flags %s, depth %s%s %ux%u, motion %s %ux%u%s, white %s%s",
                feature == 13 ? "RR" : "SR", f.width, f.height, inputs.inferredOutput ? " inferred" : "",
                linear ? "linear HDR" : "display encoded", inputs.flags == NrFlags::Creation ? "create" :
                inputs.flags == NrFlags::Evaluation ? "evaluate" : "missing", NrDepthName(inputs),
                inputs.highResDepth ? " (display depth)" : "", f.guideWidth, f.guideHeight,
                NrMotionName(inputs.motion), f.motionWidth, f.motionHeight,
                inputs.renderScale ? " render-pixel scale" : inputs.inferredMotion ? " inferred" : "",
                linear ? NrWhiteName(inputs, white) : "n/a", inputs.badTexture ? " (exposure discarded)" : "");
    }
}

// A zero-strength composite still draws aids. Keep the model running for those frames, and until any
// diagnostic readback has landed. Periodic stats do not need it between samples.
bool IdleAtZero(const Settings& s, bool previewing)
{
    if (s.detailStrength != 0.0f || previewing || s.compare || s.showSky)
        return false;
    const bool badge = g_nr.frames.load(std::memory_order_relaxed) == 0 ? s.badgeSeconds > 0.0f
                                                                       : LogClock() < g_nr.badgeUntil;
    return !badge && !g_nr.statsPending && !g_nr.statsWanted.load(std::memory_order_relaxed) &&
           g_nr.dumpState.load(std::memory_order_relaxed) != kDumpRecorded &&
           !g_nr.dumpWanted.load(std::memory_order_relaxed);
}

#include "late_impl.inl"

// Under the lock: everything after the cheap checks.
// `game` is filled with what the game has bound on `list` before anything is recorded into it, and `*captured` set;
// the caller then ends the recording with a marker, and binds the game's state again if `*bound` (we or the model
// bound our own).
Skip Evaluate(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const NrSource& source, ListState* game,
              bool* captured, bool* bound, const char** detail, Evaluation& current)
{
    if (g_nr.off.load(std::memory_order_relaxed))
        return kSkipOff; // turned off between the caller's check and its lock (the game shutting the core down)
    // Another handle must not touch the frozen picture, change the readouts or advance the rebuild cooldown.
    const uint64_t owner = g_nr.sourceId.load(std::memory_order_relaxed);
    if (owner != kNoSource && owner != source.id)
        return kSkipOtherSource;
    observers.Clear();
    if (owner == kNoSource && FreezeActive())
        FreezeRelease(); // the old source was released, even a same-sized replacement needs its own picture
    if (!g_nr.settingsLoaded)
    {
        g_nr.settingsLoaded = true;
        wchar_t ini[MAX_PATH];
        if (IniPath(ini, MAX_PATH))
            SettingsLoad(ini);
        StartWorker(); // after the first load: from here on only that thread reads the file
    }
    current.settings = SettingsCurrent(); // one snapshot for the whole frame
    const Settings& s = current.settings;
    g_nr.requestedPreset = ModelRequestedPreset(s.model);
    // The preview lives only while the menu asks for it: closing the menu frees the picture.
    const bool previewing = PreviewWanted(s);
    if (g_nr.preview.resource != nullptr && !previewing)
        DropPreview();
    Frame& frame = current.frame;
    current.block = NrNgx::Read(params, source, frame, [](ID3D12Resource* resource) { return resource->GetDesc(); },
                                SupportedDepthViews());
    switch (current.block)
    {
    case NrBlock::None: break;
    case NrBlock::Params: return kSkipNoParams;
    case NrBlock::Output: return kSkipNoOutput;
    case NrBlock::Depth: return kSkipNoDepth;
    case NrBlock::Motion: return kSkipNoMotion;
    default:
        if (!g_nr.said[kSkipGeometry].load(std::memory_order_relaxed))
            DescribeFrame(frame);
        return kSkipGeometry;
    }
    const DXGI_FORMAT outputView = ViewFormat(frame.outputDesc.Format);
    // NR off with nothing frozen and nothing retired waiting for a recording to land: nothing to record, so the
    // game's list is left alone (no capture, no restore, no marker).
    const Skip bypass = !s.enabled ? kSkipDisabled : IdleAtZero(s, previewing) ? kSkipZero : kSkipNone;
    if (bypass != kSkipNone)
    {
        g_nr.wasDisabled = true;
        if (!FreezeWanted() && !FreezeActive() && g_nr.parked.empty())
            return bypass;
    }
    // Everything below may record into the game's list and bind state of its own (ours, the model's).
    if (!ListStateCapture(list, game, detail))
        return kSkipState;
    *captured = true;
    if (!EnsureMarkers(list))
    {
        Off("no completion markers: what the GPU has finished cannot be told");
        return kSkipOff;
    }
    ReleaseParked();
    if (bypass == kSkipNone)
    {
        g_nr.attempted.store(true, std::memory_order_relaxed);
        ++g_nr.evaluatesSeen;
        if (!g_nr.ready)
        {
            *bound = true; // the calls below bind our own state, or the model's, on the list
            if (!Initialise(list))
            {
                Off("initialisation failed, see above");
                return kSkipOff;
            }
            g_nr.ready = true;
        }
        if (!TypedLoadSupported(outputView))
            return kSkipTypedLoad;
    }
    // A/B needs the frozen output even while bypassed. A successful capture also claims its source.
    const bool frozen = FreezeApply(list, &frame);
    if (owner == kNoSource && (frozen || bypass == kSkipNone))
    {
        g_nr.sourceId.store(source.id, std::memory_order_relaxed);
        // Retry optional resources once on a new DLSS source. A failure on
        // the previous source should not disable the controls for this one.
        g_nr.maskFailed = g_nr.dilatedFailed = g_nr.previewFailed = false;
        g_nr.meterFailed = g_nr.lightingFailed = false;
        NoteReset(kResetHandle);
    }
    if (bypass != kSkipNone)
        return bypass;
    if (g_nr.wasDisabled)
    {
        g_nr.wasDisabled = false;
        NoteReset(kResetBackOn);
    }

    CollectStats(previewing);
    CollectDump();
    const ModelCreationKey active { g_nr.createdWidth, g_nr.createdHeight,
                                    ModelPresetKey(g_nr.model, g_nr.createdPreset) };
    const ModelCreationKey requested = ModelCreateKey(g_nr.model, frame.width, frame.height, s.model);
    if (g_nr.handle != nullptr)
    {
        const ModelRebuild plan = ModelPlanRebuild(g_nr.model, active, requested, g_nr.evaluatesSeen - g_nr.createdAt,
                                                   kEvaluatesBetweenCreates, g_nr.otherPreset != nullptr);
        if (plan == ModelRebuild::WaitForGeometry)
            return kSkipWaiting;
        if (plan == ModelRebuild::SwitchPreset)
        {
            // On the first switch the other slot is empty. Create just that feature below.
            std::swap(g_nr.handle, g_nr.otherPreset);
            if (g_nr.handle != nullptr)
            {
                g_nr.createdPreset = g_nr.requestedPreset;
                NoteReset(kResetFeature);
                Log("NR: reused cached %ux%u preset %u", frame.width, frame.height, requested.preset);
            }
        }
        else if (plan == ModelRebuild::Recreate)
        {
            Log("NR: rebuilding %ux%u preset request %u -> %ux%u preset request %u", g_nr.createdWidth,
                g_nr.createdHeight, g_nr.createdPreset, frame.width, frame.height, g_nr.requestedPreset);
            ParkCurrent(); // keep old handles/textures alive for command lists in flight
        }
        // Keep includes a preset-only request waiting for the throttle: continue rendering with the old feature.
    }
    if (g_nr.handle == nullptr)
    {
        if (!g_nr.describedFrame)
        {
            g_nr.describedFrame = true;
            DescribeFrame(frame);
        }
        *bound = true;
        if (!CreateFeature(list, frame, s.model))
            return kSkipOff;
        return kSkipCreated;
    }
    if (!EnsureClone(&g_nr.depthClone, frame.depthDesc, "depth clone") ||
        !EnsureClone(&g_nr.motionClone, frame.motionDesc, "motion vector clone"))
    {
        Off("a typed clone of the game's depth or motion vectors could not be created");
        return kSkipOff;
    }
    // This frame's descriptors and timestamps go where the frame kRing back left its own: not before the GPU is done
    // with them.
    if (g_nr.frame >= kRing && !Landed(g_nr.ringRecording[g_nr.frame % kRing]))
        return kSkipInFlight;
    *bound = true;
    if (g_nr.guideGap)
    {
        g_nr.guideGap = false;
        NoteReset(kResetBackOn);
    }
    MaterialPrepare(list,params,source,frame,s,frozen);
    if (LatePrepare(list, *game, current, source, previewing))
        return kSkipNone;
    Run(list, frame, s, source.feature, previewing);
    return kSkipNone;
}
} // namespace

#include "ui_entry.inl"
#include "prefg_entry.inl"
void NrSampleDirect(const SlInputSample& sample)
{
    if (!sample.command || (!sample.hud && !sample.back) || !observers.Direct(GetCurrentThreadId()) ||
        !TryAcquireSRWLockExclusive(&g_lock)) return;
    if (g_nr.device && g_nr.ready && !g_nr.off.load() && direct.serial)
    {
        static unsigned n{}, b{}, oldFrame{}, oldSerial{}, oldView{}, consecutive{}, sameRecording{}, tracked{};
        const bool hud = sample.hud != nullptr;
        const unsigned count = hud ? ++n : ++b;
        const bool same = direct.command == reinterpret_cast<uintptr_t>(sample.command);
        const auto epoch = ListStateEpochIfTracked(static_cast<ID3D12GraphicsCommandList*>(sample.command));
        const bool sameRecord = same && epoch && epoch == direct.epoch;
        if (hud)
        {
            if (n > 1 && sample.frame == oldFrame + 1u && sample.viewport == oldView &&
                direct.serial == oldSerial + 1u) ++consecutive;
            if (sameRecord) ++sameRecording;
            if (epoch) ++tracked;
            oldFrame = sample.frame;
            oldView = sample.viewport;
            oldSerial = direct.serial;
            if (!currentSL.valid && !pair.eligible)
                lateInfo = { LogClock(), 0, g_nr.sourceId.load(), "HUD-less tag lacks a verified SR/RR recording" };
        }
        PairProcess(sample,epoch);
        if (count <= 5 || count % 600 == 0)
        {
            D3D12_RESOURCE_DESC d{};
            // Only query the public D3D12 texture interface on a known D3D12
            // recording, synchronously, and release all references immediately.
            if (epoch)
            {
                ID3D12Resource* image{};
                auto* r = static_cast<IUnknown*>(hud ? sample.hud : sample.back);
                if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&image))) && image)
                {
                    ID3D12Device* device{};
                    if (SUCCEEDED(image->GetDevice(IID_PPV_ARGS(&device))) && device)
                    {
                        if (device == g_nr.device) d = image->GetDesc();
                        device->Release();
                    }
                    image->Release();
                }
            }
            Log("SL direct %s: n=%u frame=%u vp=%u tags=%u rr=%u extent=%ux%u state=%u tracked=%u sameList=%u sameRecording=%u sameThread=%u depthMatch=%u mvMatch=%u outputMatch=%u backMatch=%u",
                hud ? "hud" : "back", count, sample.frame, sample.viewport, sample.count, direct.serial,
                sample.width, sample.height, sample.state, unsigned(epoch != 0), unsigned(same), unsigned(sameRecord),
                unsigned(direct.thread == GetCurrentThreadId()), unsigned(sample.depth && sample.depth == direct.depth),
                unsigned(sample.motion && sample.motion == direct.motion), unsigned(reinterpret_cast<uintptr_t>(sample.hud) == direct.output),
                unsigned(sample.back && sample.hud == sample.back));
            Log("SL direct texture: kind=%s DXGI=%u size=%ux%u flags=%u samples=%u SR=%ux%u hudTotal=%u consecutive=%u tracked=%u sameRecording=%u",
                hud ? "hud" : "back", unsigned(d.Format), unsigned(d.Width), d.Height, unsigned(d.Flags),
                d.SampleDesc.Count, direct.width, direct.height, n, consecutive, tracked, sameRecording);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void NrBeforeHudless(const LateTag& tag)
{
    static std::atomic<unsigned> seen{};
    const auto n = ++seen;
    if (n <= 3 || n % 600 == 0)
        Log("Late NR: HUDLessColor #%u frame-tag %d viewport %u extent %ux%u state %u volatile %d cmd %d same-backbuffer %d UI %d",
            n, tag.numbered, tag.viewport, tag.width, tag.height, tag.state, tag.volatileNow, tag.command != nullptr,
            tag.backbuffer, tag.ui);
    if (!observers.Tag(uintptr_t(tag.command), tag.frame, tag.viewport, tag.numbered))
    {
        rejectedHud.store(!tag.command ? "HUD-less image has no command list" :
                          !tag.volatileNow ? "No writable HUD-less target" : "Frame, viewport or list mismatch");
        return;
    }
    if (!TryAcquireSRWLockExclusive(&g_lock)) return;
    if (!uic.on && !pair.prepared && (late.deferred || !pair.eligible || !tag.numbered || pair.lastHud!=direct.serial || tag.frame!=pair.frame || tag.viewport!=pair.view))
        LateRecord(tag);
    ReleaseSRWLockExclusive(&g_lock);
}
void NrNativeRendering()
{
    if (!nativeNR.exchange(true)) Log("Late NR: native DLSS NR already applied; standing down");
}
void NrAfterEvaluate(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const NrSource& source)
{
    if (nativeNR.load()) return;
    if (g_nr.off.load(std::memory_order_acquire))
    {
        g_nr.skipped[kSkipOff].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!TryAcquireSRWLockExclusive(&g_lock))
    {
        CountSkip(kSkipBusy, source);
        return;
    }
    static ListState game; // under g_lock
    bool captured = false, bound = false;
    const char* detail = nullptr; // why the list's state is not known, when that is the reason
    Evaluation current = {};
    const Skip skip = Evaluate(list, params, source, &game, &captured, &bound, &detail, current);
    if (captured)
    {
        if (bound)
            ListStateRestore(list, game);
        if (g_nr.markers.resource != nullptr && !MarkRecording(list) && !g_nr.off.load(std::memory_order_relaxed))
            Off("the game's command list cannot write a completion marker (no ID3D12GraphicsCommandList2)");
    }
    if (skip != kSkipOtherSource && skip != kSkipNone)
    {
        if(uic.watching || uic.ready || uic.on) UIInvalidate("SR/RR unavailable");
        LatePair::Begin();
        if (pair.eligible) { PairLose(nullptr); pair.eligible=false; }
        late.valid = late.deferred = false;
        late.run = 0;
        if (late.previous) { late.previous = false; g_nr.guideGap = true; }
    }
    if (skip==kSkipNone && (late.deferred || pair.prepared || uic.on))
    {
        // Until the later callback actually delivers, never show the last
        // frame's green node. The write point can go missing mid-frame.
        AcquireSRWLockExclusive(&g_statusLock);
        g_status.pending=true;
        g_status.uiRole=g_status.lateStage=0;
        g_status.paired=g_status.preFGUsed=g_status.lensAligned=false;
        ReleaseSRWLockExclusive(&g_statusLock);
    }
    else if (skip!=kSkipOtherSource)
        PublishStatus(current, source.feature, skip);
    ReleaseSRWLockExclusive(&g_lock);
    if (skip != kSkipNone)
        CountSkip(skip, source, list, skip == kSkipState ? detail : nullptr);
}

void NrSourceReleased(unsigned id)
{
    // Never wait for the render thread during a source release.
    uint64_t expected = id;
    if (!g_nr.sourceId.compare_exchange_strong(expected, kNoSource, std::memory_order_relaxed))
        return;
    FreezeRequest(false);
    if (TryAcquireSRWLockShared(&g_lock))
    {
        if (pair.owner==id && pair.total)
            Log("SL pair summary: matched=%u applied=%u drops=%u samples=%u exact=%u peakCode=%u protected=%u changedPeaks=%u alphaError=%u",
                pair.total,pair.applied,pair.drops,pair.tests,pair.exact,pair.peakCode,pair.protectedPixels,pair.changedPeaks,pair.alphaErrors);
        ReleaseSRWLockShared(&g_lock);
    }
    Log("NR: the DLSS handle it followed (#%u) was released; the next SR/RR handle takes over", id);
}

namespace
{
// Every feature, live and parked, and every texture. For the game's shutdown of the core: by then it has idled its
// GPU for its own features, and nothing of ours is in flight either, since our commands ride its command lists.
unsigned ReleaseEverything()
{
    observers.Clear();
    unsigned released = 0;
    Log("Pass2 totals: %llu successful evaluations, errors=%u",second.calls,second.errors);
    CancelFocus();
    RetireSecond();
    CloseFG();
    CloseComparisons();
    AdaptiveClose();
    for (void* feature : { g_nr.handle, g_nr.otherPreset })
    {
        if (feature != nullptr)
        {
            g_nr.bridge.release(feature);
            ++released;
        }
    }
    g_nr.handle = g_nr.otherPreset = nullptr;
    FreezeRelease(); // parks its copies, released with the rest just below
    for (Parked& p : g_nr.parked)
    {
        if (p.handle != nullptr)
            ++released;
        Unpark(&p);
    }
    g_nr.parked.clear();
    Texture* const textures[] = { &g_nr.proxy, &g_nr.modelOutput, &g_nr.depthClone, &g_nr.motionClone, &g_nr.preview,
                                  &g_nr.scene, &g_nr.dilated,     &g_nr.mask,       &g_nr.slope,       &g_nr.value,
                                  &g_nr.raw, &late.colour, &late.depth, &late.motion,
                                  &late.alignedDepth, &late.alignedMotion, &late.alignedMask, &late.previousField,
                                  &uic.scene,&uic.depth,&uic.motion,&uic.work.original,&uic.work.coverage,
                                  &uic.work.packed,&uic.work.check };
    for (Texture* t : textures)
    {
        if (t->resource != nullptr)
            t->resource->Release();
        *t = {};
    }
    AcquireSRWLockExclusive(&g_previewLock);
    g_preview = {};
    g_preview.generation = ++g_nr.previewGeneration;
    ReleaseSRWLockExclusive(&g_previewLock);
    return released;
}

// The meter's, the statistics', the timing's and the dump's buffers. A dump the background thread is writing out
// keeps its buffers: they are left allocated for the rest of the process rather than pulled from under it.
void ReleaseBuffers()
{
    DropBuffer(&g_nr.lighting);
    DropBuffer(&g_nr.meter);
    DropBuffer(&g_nr.stats);
    DropBuffer(&g_nr.statsReadback);
    DropBuffer(&layerMeter.samples);
    DropBuffer(&layerMeter.read);
    DropBuffer(&focus.samples);
    DropBuffer(&focus.read);
    focus={};
    layerMeter={};
    DropBuffer(&g_nr.timingReadback);
    DropBuffer(&pair.trial.read);
    UIShutdown();
    pair={};
    LatePair::Begin();
    DropBuffer(&g_nr.markers);
    g_nr.statsPending = false;
    int state = kDumpReady;
    g_nr.dumpState.compare_exchange_strong(state, kDumpIdle);
    state = kDumpRecorded;
    g_nr.dumpState.compare_exchange_strong(state, kDumpIdle);
    if (g_nr.dumpState.load() == kDumpIdle) // stays Idle: only the render thread leaves Idle, and NR is ending
    {
        DropBuffer(&g_nr.dump);
        DropBuffer(&g_nr.dumpReadback);
    }
}

template <typename Object> void Drop(Object** object)
{
    if (*object != nullptr)
        (*object)->Release();
    *object = nullptr;
}
} // namespace

void NrBeforeCoreShutdown()
{
    AcquireSRWLockExclusive(&g_lock);
    if (g_nr.device == nullptr) // even a freeze without a model needs a device for its markers
    {
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    // A freeze while bypassed can own copies and markers before the first model evaluation.
    const unsigned released = ReleaseEverything();
    if (g_nr.initAttempt != nullptr)
    {
        // The model was initialised: its features first, then its own shutdown, while the core, NvAPI and the device
        // are all still there. Our two parameter blocks stay allocated.
        const int result = g_nr.bridge.shutdown(g_nr.device);
        Log("NR: the game is shutting the NGX core down; %u feature%s released, model Shutdown1 -> 0x%08X %s",
            released, released == 1 ? "" : "s", unsigned(result), ResultName(result));
    }
    // Off before the buffers go, so that the background thread stops asking for statistics and dumps.
    if (!g_nr.off.load(std::memory_order_relaxed))
        Off("the game shut the NGX core down");
    ReleaseBuffers();
    Drop(&g_nr.queries);
    Drop(&g_nr.pipeline);
    Drop(&g_nr.statsPipeline);
    Drop(&g_nr.fitPipeline);
    Drop(&g_nr.warpPipeline);
    Drop(&g_nr.rootSignature);
    Drop(&g_nr.heap);
    Drop(&g_nr.device);
    g_nr.ready = false;
    ReleaseSRWLockExclusive(&g_lock);
}

void NrRetire(ID3D12Resource* const* resources, unsigned count) { Park(nullptr, resources, count); }

void NrCoreGone()
{
    // Under the loader lock, so nothing here waits on g_lock or calls the model; the flags are read on the next frame.
    g_nr.coreGone.store(true, std::memory_order_release);
    if (g_nr.attempted.load(std::memory_order_relaxed) && !g_nr.off.load(std::memory_order_relaxed))
        Off("the NGX core was unloaded; its parameter blocks went with it");
}

size_t NrDescribe(char* out, size_t size)
{
    // Not attempted, but frames whose textures were all there skipped for the list's state: those are counted too.
    if (!g_nr.attempted.load(std::memory_order_relaxed) &&
        g_nr.skipped[kSkipState].load(std::memory_order_relaxed) == 0 &&
        g_nr.skipped[kSkipZero].load(std::memory_order_relaxed) == 0)
    {
        const uint64_t disabled = g_nr.skipped[kSkipDisabled].load(std::memory_order_relaxed);
        if (disabled == 0)
            return 0;
        const int written = snprintf(out, size, "NR disabled (Enabled=0), %llu evaluations passed by",
                                     static_cast<unsigned long long>(disabled));
        return written > 0 ? (size_t(written) < size ? size_t(written) : size - 1) : 0;
    }
    uint64_t skipped = 0;
    char reasons[320] = "";
    int at = 0;
    for (unsigned i = 1; i < kSkipCount; ++i)
    {
        const uint64_t count = g_nr.skipped[i].load(std::memory_order_relaxed);
        skipped += count;
        if (count != 0 && at >= 0 && size_t(at) < sizeof reasons)
            at += snprintf(reasons + at, sizeof reasons - size_t(at), "%s%llu %s", at != 0 ? ", " : " (",
                           static_cast<unsigned long long>(count), kSkipShort[i]);
    }
    const char* reason = g_nr.offReason.load(std::memory_order_relaxed);
    const int written = snprintf(out, size, "NR %llu frames, %llu skipped%s%s, %llu failed%s%s",
                                 static_cast<unsigned long long>(g_nr.frames.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(skipped), reasons, at != 0 ? ")" : "",
                                 static_cast<unsigned long long>(g_nr.failed.load(std::memory_order_relaxed)),
                                 reason != nullptr ? "; off: " : "", reason != nullptr ? reason : "");
    return written > 0 ? (size_t(written) < size ? size_t(written) : size - 1) : 0;
}

size_t NrDescribeInterval(char* out, size_t size)
{
    if (size == 0 || (!g_nr.attempted.load(std::memory_order_relaxed) &&
                      g_nr.skipped[kSkipState].load(std::memory_order_relaxed) == 0))
        return 0;
    // Only the reporter thread calls this: what it counted at its last call.
    static uint64_t lastFrames = 0;
    static uint64_t lastSkipped[kSkipCount] = {};
    static uint64_t lastApplied = 0;
    static uint64_t lastGameResets = 0;
    static uint64_t lastListResets = 0;
    static uint64_t lastMade = 0;
    size_t length = 0;
    auto add = [&](const char* format, auto... args) {
        if (length + 1 < size)
        {
            const int written = snprintf(out + length, size - length, format, args...);
            if (written > 0)
                length += size_t(written) < size - length ? size_t(written) : size - length - 1;
        }
    };
    const uint64_t frames = g_nr.frames.load(std::memory_order_relaxed);
    uint64_t skipped = 0;
    uint64_t now[kSkipCount] = {};
    for (unsigned i = 1; i < kSkipCount; ++i)
    {
        now[i] = g_nr.skipped[i].load(std::memory_order_relaxed);
        skipped += now[i] - lastSkipped[i];
    }
    add("NR in that time: %llu frames, %llu skipped", static_cast<unsigned long long>(frames - lastFrames),
        static_cast<unsigned long long>(skipped));
    bool first = true;
    for (unsigned i = 1; i < kSkipCount; ++i)
    {
        if (now[i] == lastSkipped[i])
            continue;
        add("%s%llu %s", first ? " (" : ", ", static_cast<unsigned long long>(now[i] - lastSkipped[i]), kSkipShort[i]);
        first = false;
        lastSkipped[i] = now[i];
    }
    if (!first)
        add(")");
    const auto tags = observers.rejectedTags.load(std::memory_order_relaxed);
    const auto fgMiss = observers.unpairedFG.load(std::memory_order_relaxed);
    if (tags || fgMiss)
        add(", ignored before lock (total tags %llu, unpaired FG %llu)", tags, fgMiss);
    const uint64_t applied = g_nr.resetsApplied.load(std::memory_order_relaxed);
    const uint64_t gameResets = g_nr.gameResets.load(std::memory_order_relaxed);
    add(", the model's history reset %llu times (%llu at the game's request)",
        static_cast<unsigned long long>(applied - lastApplied),
        static_cast<unsigned long long>(gameResets - lastGameResets));
    NrStatusState status;
    NrStatus(&status);
    if (status.haveTiming && frames != lastFrames)
        add(", the pass %.2f ms on the GPU, the median of its last 16 (first model pass %.2f ms)", double(status.gpuMs),
            double(status.modelMs));
    ListStateCounts lists = {};
    ListStateCount(&lists);
    add(", %u command lists followed, %llu Resets through us, %llu lists made", lists.lists,
        static_cast<unsigned long long>(lists.resets - lastListResets),
        static_cast<unsigned long long>(lists.made - lastMade));
    lastFrames = frames;
    lastApplied = applied;
    lastMade = lists.made;
    lastGameResets = gameResets;
    lastListResets = lists.resets;
    return length;
}

bool NrStatus(NrStatusState* out)
{
    AcquireSRWLockShared(&g_statusLock);
    *out = g_status;
    // ReleaseFeature cannot wait on the renderer. The menu may still be
    // visible between the release and the next tracked SR/RR call.
    if (out->haveFeature && !out->Blocked() && g_nr.sourceId.load(std::memory_order_relaxed) == kNoSource)
    {
        out->block = NrBlock::Source;
        out->inputs = {};
        out->uiRole = out->lateStage = out->lateCandidate = 0;
        out->lensAligned = false;
        out->stageNote = nullptr;
        out->adaptive = out->adaptiveDepth = out->adaptiveMotion = out->haveTiming = false;
    }
    ReleaseSRWLockShared(&g_statusLock);
    out->nativeNR=nativeNR.load();
    if (out->nativeNR || (out->observed && LogClock()-out->lastEvaluateAt>1.5))
    {
        out->pending=true;
        out->uiRole=out->lateStage=out->lateCandidate=0;
        out->lensAligned=out->paired=out->preFGUsed=false;
        out->stageNote=out->nativeNR ? "Game is rendering native NR" : "Waiting for fresh SR/RR input";
    }
    return out->observed;
}


bool NrPreview(NrPreviewState* out)
{
    g_nr.previewAskedAt.store(LogClock(), std::memory_order_relaxed);
    AcquireSRWLockShared(&g_previewLock);
    *out = g_preview;
    ReleaseSRWLockShared(&g_previewLock);
    return out->picture != nullptr;
}
