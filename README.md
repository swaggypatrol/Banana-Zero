# ![Banana-Zero · DLSS Neural Rendering for DirectX 12](docs/banana-zero.svg)

**[Download v1.0.1 (two-file plug-in)](https://github.com/swaggypatrol/Banana-Zero/releases/tag/v1.0.1)** · [Installation](GUIDE.md#installation) · [Tested games](GUIDE.md#tested-games) · [Troubleshooting](GUIDE.md#troubleshooting) · [中文调整指南](docs/Manual-Colour-zh.md)

Banana-Zero runs NVIDIA **DLSS Neural Rendering** (NR) in DirectX 12 games that already use DLSS Super Resolution or Ray Reconstruction. Set a GPU time target, calibrate once on a scene you care about and keep the selected resolution as the workload changes.

> **Requirements** · RTX 50 series, a compatible DX12 game and an unmodified copy of NVIDIA's `nvngx_dlssnr.dll`, supplied separately. Use offline and avoid [anti-cheat environments](GUIDE.md#anti-cheat).

## First run

1. **Install the plug-in.** Close the game and check for [other DXGI plug-ins](GUIDE.md#installation). This source tree builds a single game plug-in, `dxgi.dll`. Place it beside the [game executable](GUIDE.md#tested-games) with your own `nvngx_dlssnr.dll`. Keep `dlssnr.ini` and all NVIDIA files. When switching to this build, you can remove the old Banana-Zero bridge `banana.nvngx.dll`. If you downloaded v1.0.1, keep both plug-in DLLs from that ZIP together.
2. **Enable DLSS in the game and press End.** Leave the pipeline on **Auto**. The green **NR** marker shows where processing actually ran. The text beside it explains any fallback.
3. **Check the difference.** Use **A/B original** for a temporary comparison, **Split** for a side-by-side view or **NR on** to switch the effect off. Assign a comparison key in **Settings → Shortcuts**.

## Tune the picture

| Goal | In the menu |
| --- | --- |
| Switch models | **Model → Weights** selects HT or CC Small FP8 on 310.9.16. The DLL defaults to FP8. Version 310.8 offers HT only. |
| Spend less GPU time | Enable **Model → NR time budget**, lower **Target cost** in milliseconds and leave **Auto calibrate** on. Full resolution is the default with budgeting off. |
| Bring out texture without a second lighting change | Enable **Model → Pass 2**. Start at **Texture 1.00** and **Lighting 0.00**. Raise Lighting only if you want broader shading changes. |
| Keep the game's brightness range | **Pure NR+ → Match game range** matches the original frame's brightness range and limits extreme highlights added by NR in HDR or SDR. |
| Reduce lighting flicker | **Adaptive** tracks regional changes in NR lighting. With usable depth, sky and ground have separate histories. [Lighting controls](GUIDE.md#adaptive-lighting) |

### Calibrate once, then play

Aim at a view with leaves, stone or fine lettering. Release **Target cost** and wait for **Locked**. Like single-shot autofocus, the search works on one view. On supported 310.9.16 presets it compares **2,304 patches** against full-resolution NR, measuring colour, edge detail and variation between repeated renders. The search keeps the live picture on its previous grid until it commits a choice.

With **Pass 2**, the target covers both passes together. You choose the first model. Calibration can select a different second model and a separate resolution for each pass. A heavier scene can run over budget without shifting the texture grid. Use **Recalibrate** to sample a new view. The target covers NR work only, so actual game FPS will vary.

[How the search works](docs/NR_BUDGET.md) · [HUD protection and frame generation](GUIDE.md#display-stage-and-second-pass) · [Material masks](GUIDE.md#adaptive-material-mask) · [All controls](GUIDE.md#the-in-game-menu)

### What's smaller in v1.0.1

The two DX12 DLLs shipped in v1.0.1 were **about 54% smaller** together than in v1.0.0. That release removed an unused startup shader and unused rendering paths, with no runtime unpacking. It also kept decimal points consistent when saving settings and restored automatic HDR input statistics in `bzstats.py`. [Build details](docs/LEAN_BUILD.md) · [Version history](GUIDE.md#version-history)

---

## Inside Banana-Zero

**Engineering report · v0.4.3** · [Read the 10-page PDF](docs/report-v0.4.3/Banana-Zero-v0.4.3-Engineering-Report.pdf) · [Download the measurement data](docs/report-v0.4.3/block-luminance.csv)

A second neural pass can bring out cracks in a rock and relight the entire hillside. We wanted to keep the cracks. We measured the second pass’s contribution and gave fine contrast and broad lighting separate controls.

![Change in block brightness from pass 1. With fine detail alone the map is mostly neutral. Adding the broad band darkens the top and brightens the bottom.](docs/report-v0.4.3/pass-2-map.svg)

Each cell shows the signed luminance change in a 16 × 16 pixel block. Both maps use the same scale. We measured 3,500 blocks in one synthetic scene with the real HT model. See the [measurement protocol](#how-we-measured-it).

On this HDR10 frame, enabling **fine detail only** changed block brightness by **0.0061 EV** on average, compared with **0.0460 EV** when the second pass also applied full broad lighting. That is an **87% smaller** mean absolute change from pass 1. This comparison measures spatial brightness differences in a single frame. We tested flicker separately over time.

### How the rest of the system protects that result

We select one verified scene per frame, protect the interface, and adapt model controls to the material information the game provides. A separate stabilizer measures changes introduced by NR so a swinging lantern can brighten the ground without repeatedly relighting the clouds.

> **Scope.** Banana-Zero is a DX12 integration and compositor. NVIDIA supplies the neural model. Our contribution is the selection, measurement and reconstruction around it. Release v0.4.3 was published on 1 January 2027 UTC from commit [`5bcf295`](https://github.com/swaggypatrol/Banana-Zero/tree/5bcf295360aeb97b8a49b58d1e834b3ecf89ca61).

**In this report**

- **Integration** — [DLL discovery](#what-the-nvidia-dll-gives-us) · [Auto routing](#automatic-frame-selection) · [HUD and lens alignment](#hud-protection-and-lens-alignment)
- **Image quality** — [Material masks](#adaptive-material-controls) · [Flicker control](#keeping-the-sky-steady-when-a-lamp-moves) · [HDR and SDR](#hdr-and-sdr-range-matching)
- **Evidence** — [Second-pass design](#keeping-detail-from-the-second-pass) · [Measurements](#what-the-second-pass-changed) · [Public comparisons](#where-banana-zero-differs)

## What the NVIDIA DLL gives us

We identified candidate inputs in the file, then changed one input at a time on a real GPU to find out which ones affected the picture.

The game calls NVIDIA NGX for DLSS Super Resolution (SR) or Ray Reconstruction (RR). Our `dxgi.dll` observes that work and assembles a separate NR evaluation. In the v0.4.3 build measured here, the companion `banana.nvngx.dll` forwarded six D3D12 entry points. The user supplies the unmodified `nvngx_dlssnr.dll`.

| Surface | What Banana-Zero uses | What it establishes |
| --- | --- | --- |
| Feature lifetime | Init_Ext, PopulateParameters_Impl, CreateFeature, EvaluateFeature, ReleaseFeature, Shutdown1 | Start the runtime, create model state, submit work and release it in order. |
| Image and guides | Color, Output, Depth, MVec, MVecScaleX/Y, DepthInverted, subrectangles and Reset | Which pixels belong to this view and how to follow them across frames. |
| Model controls | Hint.Render.Preset at creation. Intensity, Style, LocalToneStrength and LocalStructureStrength per evaluation. | Select weights and steer the model. We rewrite defaults to clear stale settings in reused parameter blocks. |
| Spatial controls | ControlMask, UseAutoMask, SkinStructureStrength and MaskBlendMode | Combine game evidence with the model’s own skin handling. See [material controls](#adaptive-material-controls). |
| Interface | UICorrection, Backbuffer, UI or UIAlpha and their rectangles | Protect a verified HUD while applying a change to the scene behind it. |
| Diagnostics | Available, NeedsUpdatedDriver, minimum driver version, FeatureInitResult and guarded statistics | Report missing values as unknown. A successful live evaluation carries more weight than a registry flag. |

### How we distinguished a weight from a working preset

We inspected resources and read-only data without executing the DLL. Version 310.8.0.0 has HT. Version 310.9.16.0 adds CC Small FP8. On that version, T12 found that requests 0 and 2 produced the same FP8 result. Request 1 selected HT. We can cache both at a fixed resolution. Switching resets history and keeping both consumes extra VRAM.

> **Two identifiers, two interfaces.** The observed NGX feature ID is 18. [Streamline declares feature 1004 and Uplift buffer IDs 70–72](https://github.com/NVIDIA-RTX/Streamline/blob/main/include/sl_core_types.h#L207-L249). Those declarations describe available labels. A game must still supply usable resources.

**References** · [D3D12 bridge](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/bridge/bridge.cpp#L55-L65) · [File inspection](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/model_config.cpp) · [Frame bindings](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_dx12.cpp#L2132-L2174) · [Probe suite](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/nrprobe.cpp)

## Automatic frame selection

The cleanest input is usually a tone-mapped scene before the heads-up display (HUD). An injector has to prove that a candidate image is current, correctly encoded and safe to update.

**Scene → SR / RR → Tone map → Clean scene → HUD → Frame generation → Display**

Conceptual order. Frame generation is optional. The point where we read scene colour can differ from where we apply the correction.

### Auto tests these routes in order

1. **Native UI.** Match a clean scene to alpha coverage and the final display buffer over several frames. Use the model’s UI correction on the verified pair. An eligible frame-generation input can receive the corrected clean scene.
2. **Pre-UI pair.** When the engine has a writable scene and a matching HUD-less copy, update both with the same result. The second destination requires no extra inference.
3. **Pre-UI.** Use one writable target on the same command recording when frame, viewport and resource identity agree. Let the game draw the interface later.
4. **After SR or RR.** When later candidates are missing or still being checked, use the upscaler output. Handle scene-linear HDR here when the input evidence calls for it.

### Why a 10-bit texture can still be SDR

Auto follows the display chain that actually presented the scene. A successful PQ colour-space declaration qualifies HDR10. Ten bits alone cannot establish the transfer function. Multiple native swap-chain implementations are tracked separately. A valid 8-bit or floating-point chain can qualify as SDR or scRGB.

Only one route owns the edit for a frame. Higher-priority candidates can qualify in the background. If a late target disappears after the early opportunity has passed, that frame can stay unchanged. A lost route waits at least 90 rendered frames before reuse. A successful native game NR evaluation takes precedence.

> **In the game.** Press End. The selector shows your requested policy. The green NR marker shows the route that actually ran. The panel explains a fallback and leaves the marker off when no pass ran.

**References** · [Auto policy](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/README.md#display-stage-and-second-pass) · [Display observer](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/display_observer.inl) · [Late checks](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/late_impl.inl) · [Route tests](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/replay_late.py)

## HUD protection and lens alignment

Two resources can have identical dimensions and still describe different things. We check the scene behind the HUD and the coordinate system behind each depth or motion sample.

### Recover the scene contribution at a translucent edge

In probe T13 we varied backbuffer colour and coverage independently. We tried a single-channel alpha texture and alpha in an RGBA texture, with clear, half-covered and opaque pixels. The measured result followed this expression in bounded model space.

```text
corrected = clamp(backbuffer + (1 − alpha) × (NR − input), 0, 1)
```

If NR adds 0.12 and a menu covers 75% of a pixel, the visible correction is 0.03. At full coverage it vanishes. We also sample the scene, HUD and display across frames. Passing the equation test alone cannot establish that a game supplied the right three textures.

Recovering the scene under a 99% opaque edge would amplify error by 100×. We taper recovery between 2% and 20% visibility and bound the divisor. Pass 2 uses the same recovery. Pre-FG shares the clean result only when the live DLSS-G input matches. Native UI can still work without that match.

### Move the guides when a lens moves the picture

The [Streamline lens-field definition](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md#54-bidirectional-distortion-field-buffer-generation-code-sample) describes a mapping in both directions. We tested `BidirectionalDistortionField` directly in NR. T14 compared a zero field, a sinusoidal shear and an alternating field. On the tested 310.9.16 HT run at 1080p, the shear produced zero mean absolute RGB difference. Changing motion vectors produced 0.003021.

```text
q = p + current forward offset at displayed position p
u = q + motion at q × signed scale
aligned motion = (u + previous inverse offset at u − p) / scale
```

On the eligible pre-UI route we resample copies of depth and material controls at q. Motion uses both endpoints. Scene colour stays on its original grid. We check the round trip and reject incompatible fields. Within four field texels of a verified border, depth and masks clamp to the edge and motion falls back to zero.

T14 establishes behaviour for these inputs and builds. Other sequences or runtimes may respond differently.

**References** · [T13 controls](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/native_ui_test.inl) · [Pixel agreement](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/ui_flow.inl) · [Pre-FG](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/prefg_entry.inl) · [Guide alignment](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_warp.hlsl) · [T14 evidence](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/docs/DLSSNR_COMPATIBILITY.md#lens-alignment)

## Adaptive material controls

The model combines two requests for structure. A rule that protects skin can also erase an intended increase on a rough rock. We can preserve both requests under the conditions below.

Probe T8 compared a constant `ControlMask` with equivalent slider changes. Red scaled intensity, green local tone and blue local structure. The RGB errors rounded to zero at six decimals. We leave the unverified global-tone channel unused.

### Build controls from the evidence the engine supplies

We check RR material data and same-frame Streamline tags for diffuse colour, normals, roughness, reflections, transparency and effects. SR can contribute valid hints. A textured, rough surface can receive more structure. Reflections, particles and smooth surfaces can receive less. Reprojection rejects inconsistent history before interpolation. Partial guides narrow the adjustment. With effects alone, the panel shows Effects only. With no usable guides, it disables the mask and keeps ordinary NR.

### Find the combination rule, then test the algebra

We read the 310.9.16 PTX kernels and tested 16 `MaskBlendMode` combinations per preset in T11. Mode 0 lets an external mask override `UseAutoMask`. With both active, Auto selects minimum (2) for neutral or lowered skin and sky requests, maximum (3) for increases, and average (1) when they conflict.

```text
Example    Local strength L = 1.00, material B = 1.40
Direct minimum       min(1.40 × 1.00, 1.00) = 1.00
Compensated minimum  min(0.70 × 2.00, 2.00) = 1.40
```

We multiply L by a fixed factor and divide B by the same factor. Minimum uses 2 and maximum uses 0.5. The product stays fixed and skin keeps its absolute target. The factor follows the configuration, so a moving object cannot change it every frame.

This applies to automatic blending on 310.9.16.0 with eligible material data and L from 0.5 to 2. Both passes must agree. Manual modes, conflicting requests and untested runtimes keep their usual behaviour.

> **120 controlled comparisons.** Two presets × two modes × five local strengths × six B values. T11b measured zero RGB mean absolute error against the equivalent reference in every case. This validates control transfer. Perceived material quality still depends on the scene.

**References** · [Guide selection](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/adaptive_inputs.h) · [Reprojection](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/adaptive.hlsl#L290-L349) · [Blend logic](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/model_config.h#L139-L204) · [T11b methodology](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/docs/DLSSNR_COMPATIBILITY.md#bidirectional-material-structure)

## Keeping the sky steady when a lamp moves

A lantern should light the character as it swings. The problem starts when NR turns that nearby movement into a repeating change across distant hills, vegetation and clouds.

### Measure what the model added

We compare NR luminance with the same frame’s input in exposure stops (EV). One EV doubles linear light. A 4,096-point meter helps identify cuts and reference changes. Across up to 20 × 12 overlapping regions, we fit both the average NR change and its dependence on input brightness. The slope catches shadows and highlights moving in opposite directions.

With usable depth, ten overlapping depth bands separate near and far surfaces. Without it, each region has one estimate. Scaled motion can locate prior samples. Depth, coverage, colour and brightness checks reject stale matches. The stabilizer carries measurements across frames. The texture and colour it outputs come from the current frame.

### Distinguish a pulse from a real transition

The fast and slow filters use time constants of 60 ms and 380 ms. We track recent total movement and net drift. A steady ramp makes those values similar. Repeated reversals pull them apart. The filter corrects sudden errors and responds for longer if reversals continue. Weak matches reduce its influence. Cuts restart the history.

![Injected and residual pulses. Surface 0.800 to 0.130 EV. Sky signals 0.500 to 0.073 EV and 0.325 to 0.037 EV.](docs/report-v0.4.3/stability.svg)

Controlled shader inputs. Grey shows the injected change and teal shows the residual. A separate one-stop change in the game input passed through at 0.999 EV. A static 0.85 EV surface gradient stayed bit-exact.

### Separate cloud lighting from the foreground

Where depth identifies sky, we track dim and bright sky separately and bypass the surface range curve. Current NR cloud detail survives. Saturated sunlight fades toward the game value. Without reliable sky depth, regional stabilization remains available.

> **RTX 5090 lamp replay.** Over the final 24 frames of a 96-frame synthetic sequence, the largest adjacent sky gain step was **0.01078 EV**. The bright and dim lamp phases differed by **0.01167 EV**. Rapid intentional NR lighting changes can still be damped.

**References** · [Regional fit](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_stats.hlsl#L517-L674) · [Sky and surfaces](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr.hlsl#L254-L370) · [Lamp replay](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/replay_sky.py) · [Controls](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/README.md#adaptive-lighting)

## HDR and SDR range matching

Infer the usable light range at the selected stage. Preserve room for NR to change midtone shading, and prevent a few bright pixels from setting exposure for the entire image.

### Three decisions behind Match game range

1. **Fit the input.** For a scene-linear HDR buffer, estimate white and shoulder from the game image and valid exposure data. The inverse curve returns NR output to scene light. If the texture disappears, preserve the last relation to mid-grey until a cut. A broad NR highlight excess can request up to 0.18 EV of extra headroom on the next frame. Late display inputs skip this fit.
2. **Match the output.** Compare up to 10,368 samples with the same frame’s original. A four-point curve follows the shadow floor, shoulder and bright tail more closely than midtones. The correction is limited to 0.95 EV. Display SDR is compared in linear light. Manual Hue, Warmth and Colour are applied outside the feedback loop.
3. **Protect isolated highlights.** For each pixel, the knee uses the higher of the scene threshold and 135% of the original peak channel. Above it we roll off excess energy with one RGB scale. A flat or invalid scene skips the fit and uses a fixed local fallback.

### A saturated sign can cross the Rec.709 boundary

A legal HDR colour can acquire a negative RGB channel in linear Rec.709. Using a different reference in the final range fit caused a visible seam. We now keep the model’s nonnegative reference for the fit and retain the signed original for reconstruction.

On late HDR10 and scRGB paths, increasing excursion outside Rec.709 shifts the result toward a bounded luminance adjustment on the original colour. Opposing neighbours must support texture. Sampling at one texel and a scaled radius keeps fine patterns visible at 4K and 8K. The gain fades from 203 to 406 nits. Flat, deeply saturated areas can stay unchanged.

| Synthetic boundary test | Earlier build 973409f | v0.4.3 |
| --- | ---: | ---: |
| Model output × 0.65 | 0.5201 EV | 0.0026 EV |
| Model output × 1.32 | 0.3308 EV | 0.0021 EV |

Largest spatial gain step across green = 0. These figures measure a colour boundary. The [lamp replay](#keeping-the-sky-steady-when-a-lamp-moves) measures changes over time. Later game tone mapping can still alter the displayed image.

**References** · [Range fit](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_stats.hlsl) · [HDR reconstruction](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/late_colour.hlsli) · [Boundary tests](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/docs/DLSSNR_COMPATIBILITY.md#wide-colours-on-hdr-display-paths) · [Manual grading](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/README.md#filters)

## Keeping detail from the second pass

We run the same preset again with independent history. Then we decide how much of the second result belongs in the final image.

**Clean pass 1 → Pass 2 → Luminance difference → Fine + broad bands → Apply to pass 1**

### Two evaluations, one scene

In the v0.4.3 measurements, both passes used the same resolution, weights, geometry, motion scale and mask. The [v1.0 calibration](docs/NR_BUDGET.md#native-ui-and-pass-2) can choose different sizes and weights. When Native UI is active, we recover a clean first-pass image before the second evaluation. A missing frame, reset or changed model setting breaks the second history. Failure leaves pass 1 available.

### What “detail only” means

Let Y₁ and Y₂ be the luminances of the two bounded model outputs. We measure the extra change in log space. Depth, luminance similarity and UI visibility weight neighbouring samples. A small ring estimates the local mean m. Wider rings estimate a broad component b.

```text
e      = clamp(log₂((0.018 + Y₂) / (0.018 + Y₁)), −0.7, 0.7)
fine   = (e − m) + 0.86 × (m − b)
gain   = clamp(PassDetail × F + PassLight × B, −0.23, +0.20) EV
```

F and B are the guarded fine and broad bands. We limit outliers and reduce weight near highlights, deep shadows, UI coverage and rapid motion. A common RGB multiplier applies the gain to pass 1, subject to available headroom.

If the entire neighbourhood gains 0.10 EV in this representation, e, m and b all equal 0.10. Fine detail is zero. A narrow texture change can survive and will still change pixel brightness.

| Control | Default | Role |
| --- | --- | --- |
| SecondPass | Off | Opt in to another inference and history. |
| PassDetail / PassLight | 1.00 / 0.00 | Texture and Lighting. Keep fine contrast and discard the broad band by default. |
| PassTone / PassStructure | 0.70 / 1.10 | INI baselines for second-pass tone and structure. |
| PassIntensity | 1.00 | INI baseline for second-pass model strength. |

The menu exposes **Texture** and **Lighting**. During [one-time calibration](GUIDE.md#display-stage-and-second-pass), pass 1 stays visible while the second pass measures its own changes. The result locks for the session per preset. The numerical comparisons below describe the original v0.4.3 measurements.

> **Cost and limits.** Zero broad lighting changes the composite. It does not switch off tone processing inside NVIDIA’s network or eliminate the cost of a second inference.

**References** · [Pass lifecycle](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/second_pass.inl) · [Band extraction](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_layers.hlsli) · [Defaults](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/settings.h#L80-L90) · [Final mix](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr.hlsl#L914-L952)

## What the second pass changed

On this frame, enabling fine detail alone produced measurable pixel adjustments while keeping the average brightness of small areas much closer to pass 1.

![Absolute change in block luminance by percentile. At P95, fine detail alone measures 0.0215 EV versus 0.1153 EV with full broad lighting.](docs/report-v0.4.3/pass-2-percentiles.svg)

Each line ranks the 3,500 blocks by absolute change. At the 95th percentile the changes were 0.0215 EV and 0.1153 EV. The horizontal axis shows rank across blocks.

| Output | Mean (nits) | Frame Δ (EV) | Mean absolute Δ per block | Mean absolute Δ per pixel |
| --- | ---: | ---: | ---: | ---: |
| Pass 1 reference | 61.264 | 0.0000 | 0.0000 EV | 0.0000 EV |
| Fine detail only | 61.128 | −0.0032 | 0.0061 EV | 0.0285 EV |
| Fine + lighting | 60.840 | −0.0100 | 0.0460 EV | 0.0624 EV |

### How we measured it

We ran the released v0.4.3 DLL pair on an RTX 5090 with HT preset 1 from 310.9.16.0. The 1280 × 720 synthetic image combines textured surfaces with a bright lamp. Auto selected pre-UI HDR10 using Streamline tags. We disabled adaptive exposure, set Warmth to zero and captured frame 39 of 40 at a requested 45 fps.

We decoded 10-bit PQ to linear nits and computed BT.2020 luminance. Frame Δ is the log₂ ratio of full-frame means. For local measurements, we divided the scene into 3,600 blocks. We retained 3,500 whose reference means were 5 to below 150 nits. We used the same limits for reference pixels. Both two-pass modes used PassDetail = 1. Only PassLight changed, from 0 to 1.

> **Repeatability.** All four runs had identical input bytes. Repeating fine-only mode reproduced identical output bytes. This is one static input and one preset. It measures spatial change and cannot establish motion quality, universal preference or a frame-rate advantage.

**References** · [Scene generator](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/replay_late.py#L15-L48) · [Capture planes](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/tests/check_late.py) · [Mixer implementation](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/src/nr_layers.hlsli)

## Where Banana-Zero differs

Our contribution is a general DX12 adapter that verifies the scene, uses material evidence, stabilizes sky and surfaces separately, and lets the second pass add texture without taking over broad lighting.

### Where other public implementations overlap

The [NVIDIA sample renderer](https://github.com/nvpro-samples/vk_gltf_renderer/blob/main/docs/denoising.md#dlss-nr-neural-rendering) documents post-tonemap NR and authored material masks. [GrimsVerk’s runtime research](https://grimsverk.github.io/nr-runtime-research/controlmask.html) describes a dynamic ControlMask and MaskBlendMode. [Janblade’s OptiScaler fork](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/blob/main/INSTALL-DLSSNR.md) exposes multiple passes with per-pass settings. Those publications establish overlap. Worldwide priority for our combination remains unverified.

### What changed in v0.4.3

Earlier Banana-Zero releases already included optional late stages and pass 2. Version 0.4.2 added automatic range matching and separate sky handling. Version 0.4.3 makes stage selection automatic by default, displays the active route, compensates material blending, refines wide-gamut reconstruction and calibrates matte response for CC Small FP8.

### FP8 calibration on held-out regions

| Material B | Selected B | Blocks | Brightness drift ×255 | High-band change |
| --- | ---: | ---: | ---: | ---: |
| 1.1875 | 1.09375 | 283 | 4.61 → 1.71 | +4.60% → +1.60% |
| 1.40625 | 1.1875 | 247 | 9.10 → 5.37 | +3.86% → +3.63% |

The [calibration record](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/docs/DLSSNR_COMPATIBILITY.md#cc-small-fp8-material-response) covers three disjoint groups of 12 crops from The Witcher 3 and PRAGMATA. Lower mean brightness drift costs some high-frequency contrast, especially at the first setting. The FP8 curve requires diffuse and roughness guides. Analytic rules remain available with less evidence.

### How we verified the release

The release build passed 823 shader, 562 menu and 100 model checks, plus DXGI and NGX tests. Real-runtime replays covered 19 UI cases, 12 display cases, 22 material cases, six dual-pass lens cases and a lamp sequence. We verified both downloaded DLLs against the Windows build. The replay tests use generated scenes and cannot certify every game.

> **Scope.** These measurements used the matching v0.4.3 plug-in pair in DirectX 12 with supported DLSS inputs on RTX 50 series hardware. Users supply NVIDIA’s unmodified model. Avoid anti-cheat environments.

**References** · [Release](https://github.com/swaggypatrol/Banana-Zero/releases/tag/v0.4.3) · [Version history](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/README.md) · [FP8 data](https://github.com/swaggypatrol/Banana-Zero/blob/v0.4.3/docs/cc-response.json) · [Publication check](https://github.com/swaggypatrol/Banana-Zero/actions/runs/53072497329)

## Project resources

[Full guide](GUIDE.md) · [Configuration reference](GUIDE.md#dlssnrini) · [Building](GUIDE.md#building) · [Tests](GUIDE.md#tests) · [Version history](GUIDE.md#version-history) · [Changes since v1.0.0](https://github.com/swaggypatrol/Banana-Zero/compare/v1.0.0...v1.0.1)

Banana-Zero is an independent [MIT-licensed](LICENSE) project. NVIDIA does not endorse or support it. NVIDIA, GeForce, RTX and DLSS are trademarks of NVIDIA Corporation. The NVIDIA model is supplied separately. See the [third-party notices](THIRD_PARTY_NOTICES.txt) and [code signing policy](docs/CODE_SIGNING_POLICY.md).
