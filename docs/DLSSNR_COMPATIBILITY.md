# DLSSNR 310.9 compatibility

This report describes the builds tested at the time. The D3D12 bridge mentioned below
belonged to those builds. The [current build](../GUIDE.md#building) ships only `dxgi.dll`.

This adaptation keeps support for model 310.8.0.0 and adds a known-version profile for 310.9.16.0. It does not ship
NVIDIA's model DLL, modify it, replace DLSS Super Resolution, or enable other GPU architectures.

## Selecting weights

| DLL | Request 0 / default | Request 1 | Request 2 | Other requests |
|---|---|---|---|---|
| 310.8.0.0 | HT (1) | HT (1) | falls back to HT (1) | falls back to HT (1) |
| 310.9.16.0 | CC Small FP8 (2) | HT (1) | CC Small FP8 (2) | falls back to CC Small FP8 (2) |

The new DLL retains the old `WEIGHTS_HT` resource byte-for-byte and adds `WEIGHTS_CC_SMALL_FP8`. This does not promise
that HT produces identical pictures across DLL versions, since its execution code also changed. The internal name
`hnet-crazy-cuckoo-small-fp8` has a separate display alias; neither name is treated as a verified parameter count.

Open the dedicated **Model** tab for the weights dropdown, automatic-mask choice, skin/strength sliders,
and a Reset model controls button. No pre-supplied or hand-edited INI is needed: menu choices apply immediately and
are saved automatically. The new controls are no longer hidden under Advanced. DLLs without the matching content
(310.8, or an unknown build lacking the weight resources/key) show those choices disabled with explanations.
The INI `Preset` key selects the same weights. On 310.9.16.0 the first switch creates a second feature sharing the
same input and output textures. Both features occupy VRAM until the output size changes or NGX shuts down. A cache
hit switches immediately and resets temporal history. A resize retires both features once their GPU work has landed.
Unverified DLLs continue to rebuild on preset changes. Only actual creations use the 30-evaluation cooldown and
the 64-creation safety budget. While waiting, the old feature keeps running if its size still fits.

Removing `Preset` or right-clicking Model weights explicitly sends 0 at the next creation: it no longer leaves a
previous preset retained in a reused parameter block. Log/status resolution is based on the known version profile,
not a new runtime query claiming to inspect the actual active neural network.

## MaskBlendMode

`MaskBlendMode` is a per-evaluation setting in the new DLL. It is sent with the NGX `int` overload, valid values 0..3,
and written every frame, so a previous value never lingers in the parameter block. Invalid INI values are rejected
without changing a previous valid setting.

In the menu, **Model → Depth and sky → Mask blend** selects the rule. Not set (the default, also `MaskBlendMode = auto`)
is **Auto**: Banana-Zero picks the mode each frame from the sliders (`ModelMaskBlendResolve` in `src/model_config.h`):

| Sky local structure vs 1 / Skin structure vs Local structure | Auto sends | Why |
|---|---|---|
| no sky mask, or Auto mask off | 0 | nothing to combine; every mode gives the same picture (T11) |
| both at normal | 2 | nothing to resolve; nonzero so Auto mask stays on |
| down / normal in any mix, nothing up | 2 (keep the lower) | off the sky the sky mask gives Local structure, so only min keeps a lowered Skin structure; on the sky only min keeps a lowered Sky structure |
| up / normal in any mix, nothing down | 3 (keep the higher) | the same with max |
| one up, one down | 1 (average) | no mode keeps both; each gets half |

A line under the dropdown says what is in use and why, with the numbers. A mode chosen by hand (Sky mask only / Average /
Keep the lower / Keep the higher = 0..3) wins over Auto. A log line is written whenever the mode sent changes.

- Mode 0 preserves the legacy rule: an external control mask disables the model's automatic mask. Auto never sends 0
  while the auto mask is on with a sky mask, so it never takes the auto mask away.
- Modes 1..3 no longer force automatic mask off solely because an external mask exists. AutoMask must still be enabled
  for Skin structure to act.
- What the modes do (pre-block kernels `cc_tinlayout_fused_pre_block_swin_1h_32_1[_ds]_fp8`, parameter block 264 -> 272
  bytes, read from the PTX the DLL carries): with an external mask, a nonzero mode and the automatic mask on, the
  two structure strengths handed to the network (skin, and everything else; both -1 with the automatic mask off) become
  `avg` (1), `min` (2) or `max` (3) of themselves and the external mask's `B x LocalStructure`. Banana-Zero's sky mask
  puts Sky structure in B, so: 1 averages, 2 lets the sky mask only lower structure, 3 only raise it. The menu names
  them Average / Keep the lower / Keep the higher. This is a change to the network's input mask, not a blend of
  finished pixels.
- Confirmed on an RTX 5090 with `nrprobe --mask-tests` for both presets: with the automatic mask off or without an
  external mask, modes 1..3 give mode 0's picture exactly (0.000000); with both, each mode differs from mode 0 and min
  differs from max.
- The new DLL detects control/mode changes itself and resets temporal history. These controls never rebuild the feature.
- The parameter is not sent to DLLs without the key (310.8), and their UI retains the legacy mask restriction.

### Bidirectional material structure

The adaptive material mask can both raise and lower B. With AutoMask on, a simple minimum cuts off
enhancement on non-skin pixels and a maximum cuts off protection. On 310.9.16.0, Auto moves a fixed
power of two between the external B channel and LocalStructure. The factor is 2 for minimum and
0.5 for maximum. The product stays unchanged. An inherited skin slider uses the original local value.
Temporal keys, sky tone, lighting factors and the exposure fit use their original units.

This applies to the adaptive mask with local strength 0.5 through 2. It leaves manual blend modes,
average, sky-only and legacy masks alone. Both passes must accept the same factor because they share
one mask. A future DLL must be measured before enabling this policy.

T11b in `nrprobe --mask-tests` uses three-frame runs with a history reset and compares against B=1
with the equivalent local strength in the same automatic mode. On an RTX 5090 at 1280×720, the 60
combinations per preset (two modes, five local strengths, six B values) had zero measured RGB MAE for
both HT and CC Small FP8. This checks the control transfer on synthetic frames. It cannot measure
whether the game's materials or faces look better.

## CC Small FP8 material response

The 310.9.16.0 default and explicit preset 2 use the [same measured curve](cc-response.json).
It needs diffuse and roughness guides, including packed roughness. Each pixel still needs valid
values. Texture support, matte confidence and the existing effect guards limit the change to the
positive structure gain. The tone and intensity factors, glossy reductions and sky controls retain
their original values. HT retains its own table. Other versions use the analytic rules.

The lab uses three groups of twelve 384×384 crops from The Witcher 3 and PRAGMATA, with no overlap
between the sampled regions. A 58-setting sweep resets history for each constant mask, evaluates
eight static frames, and repeats the neutral mask as a control. The first group chooses candidates.
The second screens them. The last measures the selected values on different regions of the same
two games. The comparison holds R and G fixed. Each class uses the nearest sampled baseline B.

| Nominal B | Baseline → selected | Confirmation blocks | Mean brightness drift ×255 | High-frequency change |
|---|---|---:|---:|---:|
| 1.18 | 1.1875 → 1.09375 | 283 | 4.61 → 1.71 | +4.60% → +1.60% |
| 1.40 | 1.40625 → 1.1875 | 247 | 9.10 → 5.37 | +3.86% → +3.63% |

Drift is the absolute change in each 24×24 block's mean display-encoded brightness relative to the
neutral NR output. The high band uses a 3×3 low-pass residual. Both statistics use 5th and 95th
percentile winsorization. Lower drift costs some contrast enhancement, particularly at the first
knot. These numbers cannot measure temporal stability or establish a preference in motion.

To repeat locally, use a fresh directory beneath `lab/` and the matching four-plane captures
expected by `tools/atlas.py`. Prepare with `python tools/fit_cc.py --prepare <captures>`. For each
of `fit`, `holdout` and `confirm`, run `nrprobe.exe --model <path> --preset 2 --size 1536x1152
--response-dir lab/cc/<group>`. Run `python tools/fit_cc.py` after all three sweeps finish.
Only the aggregate report and the two shader constants are tracked.

## Wide colours on HDR display paths

Only a late HDR10 or scRGB scene has a known display transform here. Sending a new gamut-compressed
proxy to the network affected other pixels in the frame. The composite therefore keeps the
existing proxy. In the composite, the range fit, GameLight, SkyLighting, sky-only grading and
isolated unchanged pixels use the same nonnegative reference that the network saw. The meter keeps
its original signed input and excludes out-of-range samples.

As the negative channel grows from zero to 2.5% of the peak, the colour result fades to a luminance
change on the original signed RGB. Below the highlight transition, the relative change `d`
is limited by `d / (1 + 4 abs(d))`.
Opposing neighbours at 1 texel or the scaled display radius must support texture, so fine 2px
patterns at 4K/8K do not alias away. At high component peaks, the original light carries the
same bounded local contrast as a scene-linear HDR input, including on a bright sky. There is
no scene cutoff at 406 cd/m². The manual grade fades out between 203 and 406 cd/m². Once
the fade to luminance is complete, flat patches and scRGB values outside BT.2020 retain the
game value. Native UI validation requires covered bright HUD pixels to stay identical while
allowing the bounded change in uncovered light.

`shadertest` compares equal ramps just either side of zero green with range matching active. On an
RTX 5090, the largest gain step at that boundary fell from 0.5201 to 0.0026 EV for a synthetic
0.65× model output and from 0.3308 to 0.0021 EV at 1.32×, compared with the 973409f composite.
The native UI and pre-UI replays also check chromaticity, alpha, flat patches and 600/1000-nit lights.

For an optional local replay, set `BZ_TEST_DISPLAY=hdr10` and `BZ_TEST_PQ_REPLAY=1` in a dedicated
`nrhost` fixture. Supply one tightly packed R10G10B10A2 PQ frame as `scene.pq10` beside
`nrhost.exe`, at the SR frame dimensions. The test replaces the display scene before HUD drawing.
Streamline and the model run live. The depth, motion and HUD are synthetic. With adaptation off,
four saved 3840×2160 displays from the same two games and both presets gave an absolute change in
whole-frame mean luminance of at most 0.00025 EV vs 973409f. These static tests cannot establish
the absence of flicker in gameplay.

## Runtime diagnostics

The DXGI observer accepts up to four distinct native vtables per observed method. A composition
chain can appear before the game's HWND chain. Each successful colour-space declaration still
belongs to its own chain. A full table, a foreign entry point or a failed installation supplies no
new evidence. In Auto, an unconfirmed 10-bit transfer stays ineligible. The local composition and
HWND chains shared a table. The separate forwarding targets and capacity limit are tested with
synthetic tables in `dxgitest`.

The driver registry and a locally loaded model can disagree. The same machine reported
`DLSSNR.Available=0` in a standalone probe and `1` through Streamline. Both runs produced valid NR
frames. The menu therefore separates the registry's minimum driver, update flag and initialization
result from the live feature state. Missing values stay unknown.

An optional stats call runs on feature creation only. It requires a private parameter block populated
by the model, a tested DLL version, and an executable callback address inside that loaded image.
Shared blocks and unknown versions skip this query. A failed query leaves rendering enabled.
The snapshot may include all features and cached allocations. A release did not immediately lower
the reported value in the probe. Use a GPU profiler for physical residency and frame costs.

### Using the host's D3D12 core

For a non-null device, the Windows x64 SDK wrapper for `Shutdown1(device)` passes **two** arguments
to the underlying `_nvngx.dll` export. The second is a pointer to a 32-bit output which the wrapper
checks after the call. The adapter forwards the caller's pointer and provides scratch storage if
it is null. For a null device the SDK uses the separate, no-argument `Shutdown` export when present.
The adapter follows that dispatch. Directly passing a null device to the raw device export faulted
in a separate test process on 621.47.
This distinction matters even when NR is disabled. In a local test a one-argument declaration
sometimes completed and sometimes faulted inside shutdown when the wrapper code changed.
The corrected call completed with normal feature release and `DestroyParameters` still enabled.
The test core verifies the exact output pointer, a nonzero write and both adjacent words.

The plug-in holds a module reference while its NGX objects are alive. A failed initialization
unwinds its parameter blocks and partially created pipelines before dropping that reference
outside the recorder lock. A host operation includes
restoring an FG parameter before shutdown can proceed. Private NGX calls exclude the host
entry points the adapter observes. The adapter cannot synchronize operations it never sees.
Scene reuse and disposal require a completed producer, a returned CPU borrow and, if borrowed,
the current consumer stamp. A delayed compute-list test checks these conditions independently.

Each extended search path snapshot survives a nonzero shutdown output. A successful zero-output
or global shutdown drains deferred snapshots. New initialization on a reused device pointer keeps
its own storage. The output is opaque. Two successful initializations on the same device gave
zero on the first shutdown in a local test.
Only common-info layouts `0x12` through `0x15` are extended. The first successful NR creation
gets one more capability query if the original block did not identify the stats owner. For a
renamed model, both a callback in the loaded image and a recognized weight resource are required.
These checks identify capabilities. File selection and trust remain with NGX.

RTX 5090, driver 621.47, windowless 1280×720 HDR, separate application and plug-in folders.
Each row ran through both `Init_Ext` and `Init_ProjectID`. Counts are per invocation.

| Signed NVIDIA model | Host frames | NR frames | Second passes | Evaluation errors | Shutdown1 |
| --- | ---: | ---: | ---: | ---: | --- |
| 310.8.0.0 | 144 | 142 | 48 | 0 | Success |
| 310.9.16.0 | 128 | 125 | 32 | 0 | Success |

The 310.8 run switched the second pass on and off with default weights. The 310.9 run also
switched FP8 to HT. Initial list tracking and feature creation account for the skipped frames.
This checks these signed files on one driver. It does not establish a minimum driver or cover
modified models, in-game streaming load, or the game's own frame-generation scheduling.

Two more 310.9.16 runs used distinct D3D12 devices on the same 5090. With either initialization
entry point, closing the secondary device unloaded the NR image. A fresh capability query returned
`FAIL_NotInitialized`. The adapter then stopped NR for that process and discarded stale NGX pointers
without releasing them through the closed runtime. The main device's subsequent shutdown also
returned `FAIL_NotInitialized`. The game receives the original result. Closing an unrelated device
leaves the main menu alone, including when the overlay has never opened.

## Lens alignment

The [Streamline DLSS-G guide](https://github.com/NVIDIAGameWorks/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md#54-bidirectional-distortion-field-buffer-generation-code-sample)
defines signed UV offsets from the displayed image to undistorted guides in RG, with the inverse in BA.
That definition alone cannot establish how NR uses the resource. T14 submits a zero field and an
invertible sinusoidal shear directly to NR using the same colour, depth and motion. A third sequence
alternates between zero and shear. Each sequence starts with a history reset and runs for six
evaluations. The motion control changes the input vectors.

| Model | Input | Allocation after first creation (MiB) | RGB MAE, motion control | RGB MAE, shear vs zero |
|---|---|---:|---:|---:|
| 310.8.0.0 HT | 1280×720 | 381.75 | 0.003328 | 0 |
| 310.9.16.0 HT | 1280×720 | 355.17 | 0.003328 | 0 |
| 310.9.16.0 CC Small FP8 | 1280×720 | 290.56 | 0.001451 | 0 |
| 310.9.16.0 HT | 1920×1080 | 441.73 | 0.003021 | 0 |

Alternating the field also gave zero difference in all four cases. These are local synthetic results.
Other input sequences or versions could behave differently.
Run `nrprobe.exe --model <path> --preset 1 --size 1280x720 --runtime-tests` to reproduce the
HT case. The test reports field response without assuming future builds will also give zero.

T14b in the same command tests the separate question of border motion. A textured plane pans
1–4 pixels in each direction. Two histories differ only at the exposed edge. The current colour
is identical. The metric is the mean absolute RGB difference at that edge between those histories.
Lower values indicate less sensitivity to that perturbation. Across 310.9.16.0 HT and CC Small FP8
at 1280×720 and 1920×1080, preserving outward motion gave a smaller difference in 28 of 64 cases.
All four group means were slightly higher with outward motion. Repeated runs from reset agreed.
This does not establish the model's history-rejection rule or visible ghosting in a game. The
bounded border fallback stays at zero motion.

The optional pre-UI path aligns copies of the guides in a compute pass before NR. For a displayed UV
`p`, compute `q = p + field_now.rg(p)`. Sample depth and the material mask at the nearest texel to
`q`. For motion, compute `u = q + motion(q) * step`. The new vector in the game's units is
`(u + field_previous.ba(u) - p) / step`. The shader keeps the original signed scale and handles
different guide sizes and subrect bases. It checks both mappings for finite round trips.
An invertible offset up to four field texels outside the image uses the closest border depth and mask
with zero motion. Invalid or larger excursions retain the unwarped guides.
After a discontinuity it resets history and uses the current field for both endpoints. A private GPU
copy keeps the preceding field alive. No game resource is held past the callback.

The scope is a numbered, same-recording, same-batch, writable HUD-less target with scaled, unjittered
motion. Only shader-readable RGBA16F or RGBA32F fields at full or half display resolution with no
custom encoding or offset are accepted. A detected incompatible field prevents the late write.
An absent field uses the standard path. Native UI and Pre-FG keep their existing conservative checks.
No content classifier or lens effect is added. The extra GPU pass and field copy run before the
existing NR timing interval and are excluded from that timing.

## What stays unchanged

The six-entry D3D12 bridge and its no-tail-call behavior remain intact. Per-frame controls go directly into NGX parameter
objects, not the old runtime callback that the new model no longer polls. ModelScale still uses smaller Color/Output
subrects and Banana-Zero's own guided fit. It does not depend on the DLL's internal ScalingRatio/guided-upsample branch.

Weight and blend controls still come from file inspection alone. The PE fixed file version picks the two tested
profiles (310.8.0.0, 310.9.16.0). For any other version the file is mapped as an image resource and checked for the
`RT_RCDATA` weight resources `WEIGHTS_HT` / `WEIGHTS_CC_SMALL_FP8` and for the key string `DLSSNR.MaskBlendMode` in its
read-only data. A later build that still carries them (say 310.9.20) gets the weights choice and Combine, marked
unverified in the menu and log, instead of silently losing them because its version number moved; one that does not
falls back to the DLL defaults. The 310.8 profile is never widened by content. This is capability selection, not
signature verification or a security boundary. Tested by patching only the version resource of a 310.9.16.0 copy to
310.9.17.0: detected from content, `--mask-tests` and `--preset-tests` pass. No
new requirement to change the caller's app ID or SDK version was found or needed in the local standalone tests.

## Fixes included

- Preset changes are included in the feature creation key; ordinary tunables are not. For a known build the key is the
  resolved preset, so requests that pick the same weights (310.9.16.0: 0 and 2; 310.8: all) neither rebuild nor spend
  one of the 64 creations.
- Explicit preset/default and blend/default writes avoid stale NGX parameter values.
- Slider values use readable shortest-round-trip float formatting, rather than four significant digits that could
  change values such as 1.0625 after a restart.
- Invalid Style values no longer mutate the published settings snapshot before validation fails.
- Tunable combo indexing no longer wraps a large unsigned INI value into a negative signed index.
- The capability-block creation fallback cannot exceed the 64-create safety limit.
- Menu tests use a process-specific temporary directory so simultaneous Debug/Release runs cannot corrupt each other's INI/log fixtures.
- `nrprobe` now fails for nonfinite/unreadable basic output and failed release/shutdown results. T9 subrect violations,
  nonfinite output and auxiliary-feature comparison failures also affect its exit code instead of being informational only.

## Reproducing the tests

Build the solution in Release or Debug x64, then run from the repository root:

```text
build\Release\modeltest.exe
build\Release\ngxtest.exe
build\Release\menutest.exe --no-input
build\Release\dxgitest.exe
build\Release\shadertest.exe
```

Optional `modeltest old-dll new-dll` reads both fixture versions without executing the model DLLs. The `--no-input` menu
suite does not send keyboard/mouse events; omit it to run the original two device-input suites as well.

Real-model tests (supply your own paths):

```text
build\Release\nrprobe.exe --model <old-dll> --preset 1 --size 512x512 --evaluates 5
build\Release\nrprobe.exe --model <new-dll> --preset 1 --size 512x512 --evaluates 5 --mask-tests --preset-tests
build\Release\nrprobe.exe --model <new-dll> --preset 2 --size 1920x1080 --tuning --subrects --mask-tests
```

`--preset-tests` (T12) creates a feature per request 0, 1 and 2 against the main one: on 310.9.16.0 request 0 and 2
give the identical picture and 1 differs (mean 0.0118 at 512x512), so the `int` preset key demonstrably reaches the
model. All auxiliary features use the same requested preset, including the capability fallback and the features used
for subrect comparisons. `--mask-blend N` selects a baseline mode; `--mask-tests` checks all four modes with AutoMask on/off
and with/without an external mask, 16 combinations per preset. They check finite output for all 16, then the modes' behaviour as above. Basic and T9 checks use exit status as well as printed output; inspect both the final
verdict and teardown.

## Local validation and remaining gaps

The latest Release and Debug no-input menu suites each pass 226 checks, including opening the actual dropdowns,
selecting every preset and Combine option (Auto and the four by hand), starting without an INI, automatic file creation, closing/reloading, exact slider
value persistence and the reset-model button. These are headless interactions with the actual panel, not assignments
standing in for dropdown clicks.

Initial local runs on an RTX 5090 with driver 621.01 passed the CPU/model/bridge/menu suites, the DXGI/shader suites,
old-model creation/evaluation/shutdown, new-model presets 1 and 2, all 16 mask combinations for each new preset, and
1920x1080 subrect tests down to 33.3%. T9 observed no writes outside the subrect and zero reported mean difference against
an auxiliary feature created at that size. The new FP8 tuning run had no mandatory tuning-check failures.

T10's motion-history result for FP8 was **inconclusive** on the synthetic frame: history barely improved it. No new
motion-vector conversion was inferred from that. Real-game frame-dump replay was skipped when no explicit test fixtures
were supplied. No per-game visual judgment, long-session in-game preset switching or cross-driver qualification has
been completed. The two original device-input suites were not exercised by the local `--no-input` run. These remain
release-validation tasks; standalone tests are not a blanket compatibility guarantee.

No GitHub push, PR or release is part of this local adaptation.
