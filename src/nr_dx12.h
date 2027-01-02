#pragma once

// The Neural Rendering pass: after the game's own DLSS evaluation
// succeeded, on the same command list, run NVIDIA's NR model over the DLSS output and write the result back into it.
// The first call with usable textures creates private NR features on the game's initialized NGX core.
// A missing feature leaves the game running with its own rendering.

#include <windows.h>

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

#include "model_config.h"
#include "nr_inputs.h"
#include "nr_budget.h"

struct NVSDK_NGX_Parameter;

// What ngx_hook.cpp knows about the DLSS feature whose evaluation just succeeded.
struct NrSource
{
    unsigned feature;     // 1 SR or 13 RR
    unsigned id;          // the handle's Id, for the log
    unsigned outWidth;    // its creation parameters; 0 when the game did not say
    unsigned outHeight;
    unsigned renderWidth;
    unsigned renderHeight;
    int createFlags = -1; // -1 absent. An explicit 0 is meaningful.
    int depthType = -1;   // RR DLSS.Use.HW.Depth, -1 absent, 0 linear, 1 device
    int roughnessMode = -1; // DLSS.Roughness.Mode: separate or normal.w
};

// The evaluate path. `params` is the game's block: read, never written. Returns without doing anything when NR is
// off, disabled, busy, or the parameters lack a texture; whatever happens, the caller returns the core's result.
void NrAfterEvaluate(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const NrSource& source);

// A DLSS handle was released: if NR followed it, the next SR/RR handle takes over.
void NrSourceReleased(unsigned id);
// A nonempty token borrows one prepared clean frame strictly for the duration of a DLSS-G evaluation.
struct NrFGToken
{
    ID3D12Resource* original{};
    unsigned slot{};
    uint64_t serial{};
    ID3D12GraphicsCommandList2* completion{};
};
NrFGToken NrBeforeFG(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter*);
void NrAfterFG(NVSDK_NGX_Parameter*, NrFGToken, bool ok);
void NrCollectRetiredFG();

// During exclusive host shutdown, pause late callbacks for a different device
// until we know whether the driver kept the shared NGX instance alive.
bool NrPauseOtherDevice(ID3D12Device* device);
HMODULE NrResumeOtherDevice(bool verify);

// Release our features and parameter blocks before the host shuts down the matching device.
// Transfer the module reference to the caller through the real Shutdown.
HMODULE NrBeforeCoreShutdown(ID3D12Device* device = nullptr);

// The core is unloading. Our parameter blocks and the model's feature go with it; NR stays off afterwards.
void NrCoreGone();

// What the menu shows about the pass (M3): copied out of the render thread's state after each evaluation.
struct NrStatusState
{
    bool observed;         // includes incomplete input and a bypassed pass
    unsigned lateStage{}, lateCandidate{}; // actual display pass vs a format that the user may confirm
    bool lensAligned{}, paired{}, nativeNR{};
    unsigned materialAvailable{}, materialUsed{}, adaptiveFlags{}, adaptiveFX{};
    bool secondActive{}, secondFailed{}, preFGSeen{}, preFGUsed{};
    unsigned secondPreset{}, secondWidth{}, secondHeight{}; // resolved model and actual input of the delivered second pass
    unsigned layerSamples{};
    bool layerLocked{}, layerFallback{};
    unsigned uiRole{}; // verified SL coverage channel, zero when not using native UICorrection
    const char* stageNote{};
    NrInputs inputs;
    NrBlock block;         // hard input failures and persistent dispatch failures
    WhiteSource white;     // effective source for the current linear input
    bool pending;          // rebuild, first evaluation or transient list/GPU wait
    bool attempted;        // an SR/RR evaluation with textures has reached the pass
    bool off;              // NR is off for the rest of the process: `offReason` says why
    const char* offReason;
    bool ready;            // private NGX parameter blocks and the pipeline are ready
    bool haveFeature;      // the model's feature exists
    unsigned creates;      // CreateFeature calls so far (at most 64)
    ModelCapabilities model;
    NrRuntime driverCaps{}, modelStats{};
    unsigned requestedPreset, activePreset; // request and known resolved preset; 0 resolved means unknown
    bool presetPending;
    uint64_t frames;       // frames the model delivered
    uint64_t failed;
    uint64_t evaluatesSeen;
    uint64_t sinceCreate;  // evaluations since the last creation (a new frame size waits until 30)
    unsigned width, height; // the frame
    unsigned feature;       // 1 SR or 13 RR
    int format;             // the Output's DXGI_FORMAT
    bool hdr;               // application input range before a user override
    bool linear;            // the encode treated the last frame as linear HDR
    bool havePreExposure;
    bool exposureTexture;
    bool adaptive;       // last successful NR dispatch used the stabilizer
    bool adaptiveDepth;  // depth bands active, sky is separate (inputs.Sky())
    bool adaptiveMotion; // reprojection actually available
    double lastEvaluateAt;  // LogClock() of the last evaluation that reached the pass
    unsigned modelWidth, modelHeight; // the model's picture (ModelScale): the frame's size, or smaller; 0 until the
                                      // model's first evaluation
    NrBudget::Profile budget;
    NrBudget::FocusStatus focus;
    bool haveTiming;                  // gpuMs and modelMs hold a measurement
    float gpuMs;            // the whole pass on the GPU, encode to composite: the median of the last 16 frames
    float modelMs;          // of which the model itself

    bool Blocked() const { return off || block != NrBlock::None; }
    bool CanFreeze(bool frozen) const { return frozen || !Blocked(); }
    bool CanCompare(bool enabled, bool original) const { return original || (enabled && !Blocked()); }
};

// Copies the latest state out; false (and zeroes) while nothing has reached the pass yet. Any thread; waits at most
// for the render thread's copy in. The pass times itself on the GPU at every frame, for haveTiming.
bool NrStatus(NrStatusState* out);

// "NR 1200 frames, 3 skipped (3 list state unknown), 0 failed" or the reason it is off, for the reporter's line and
// the totals at exit. Returns 0, writing nothing, while NR has never been attempted and no frame with its textures was
// skipped for its command list's state (so a game without DLSS textures logs nothing new); with Enabled=0 only,
// "NR disabled (Enabled=0), N evaluations passed by".
size_t NrDescribe(char* out, size_t size);

// What changed since the last call: "NR in that time: 598 frames, 2 skipped (2 list state unknown), the model's
// history reset 0 times (0 at the game's request), the pass 3.21 ms on the GPU, the median of its last 16 (the model
// 2.87 ms), 1043 command lists followed, 1180 Resets through us, 0 lists made". The GPU time only when NR ran in that
// time. For the reporter's line; only its thread calls it. 0 under the same conditions as NrDescribe.
size_t NrDescribeInterval(char* out, size_t size);

// The preview for the menu to show: what the model sees (Preview = input: the proxy, with
// the zebra stripes when Zebra is on) or what it made (Preview = output: its output, before the composite), reduced to
// about a fifth of a 4K frame's width, and the statistics the menu shows beside it.
constexpr unsigned kNrPreviewBins = 192;     // the histogram: largest channel / white point, in 1/8 EV bins from -16 EV
constexpr int kNrPreviewEvMin = -16;
constexpr unsigned kNrPreviewBinsPerEv = 8;

struct NrPreviewState
{
    // The picture: R16G16B16A16_FLOAT, display-encoded (sRGB) values from 0 to 1 with alpha 1, to be shown as they are
    // on an SDR target. It rests in D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE between frames: draw it in that state,
    // on the queue the game's DLSS command lists run on, and leave it in that state. nullptr while there is none.
    ID3D12Resource* picture;
    unsigned width;
    unsigned height;
    unsigned scale;        // frame pixels per picture pixel along each axis
    unsigned generation;   // changes whenever `picture` does (a new texture, or none): make the view of it again
    uint64_t pictureFrame; // the NR frame that last rendered it

    // The statistics of every pixel of a frame a few frames back (a readback ring; nothing waits for the GPU).
    bool haveStats;        // false until the first has arrived since the preview was last dropped
    uint64_t statsFrame;
    bool linearHdr;        // false: the frame was display-encoded already, so the white point, the shoulder, the stripes
                           // and the histogram mean nothing (the menu greys them out)
    float white;           // the white point W, in the frame's own units
    float shoulder;        // Shoulder, as a fraction of W
    uint32_t histogram[kNrPreviewBins]; // pixels by largest channel / W
    uint32_t pixels;       // pixels looked at
    uint32_t black;        // largest channel <= 0: in no bin
    uint32_t below;        // under the first bin
    uint32_t above;        // over the last bin
    uint32_t inShoulder;   // largest channel / W above Shoulder: compressed by the encode
    uint32_t heavy;        // compressed by more than 3 EV (the curve's slope below 1/8)
    uint32_t dark;         // the proxy's largest channel below 0.5/255: 0 in 8 bits
};

// Called by the menu on every frame it shows the preview, which is only while the menu is open: copies out
// the latest state and returns true when there is a picture. The NR pass renders the picture and gathers the
// statistics as long as these calls keep coming and Preview is not off, and drops the picture half a second after
// they stop. Frames NR does not run, or the model does not deliver, render nothing, so the last picture stays. A
// picture that stops being returned (a new frame size, the preview dropped) is kept alive a few frames longer for
// command lists still in flight; the one exception is the game shutting NGX down, which frees it at once, so never
// draw a picture the latest call did not return. Waits at most for the render thread to copy the state in; any thread.
bool NrPreview(NrPreviewState* out);
