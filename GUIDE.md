# ![Banana-Zero · DLSS Neural Rendering for DirectX 12](docs/banana-zero.svg)

**User and developer guide** · [Installation](#installation) · [Controls](#the-in-game-menu) · [Troubleshooting](#troubleshooting)

Banana-Zero runs NVIDIA's DLSS Neural Rendering (NR) model inside DirectX 12 games that already use
DLSS. Auto looks for a verified scene after tone mapping and can fall back to the output of DLSS Super
Resolution (SR) or Ray Reconstruction (RR). Press `End` to check the active route, compare the picture
and adjust the optional NR time budget. Full resolution and one pass are the defaults.

**Supported setup** · RTX 50 series and your own NVIDIA model. For upgrades, keep your existing settings.

**Quick setup** · Open **Model → NR time budget** to set a GPU time target. On supported 310.9.16
presets, aim at a detailed view and let **Auto calibrate** lock the model size. For an extra pass that
emphasizes fine contrast, enable **Pass 2** and start with **Texture 1.00** and **Lighting 0.00**.
[How calibration works](docs/NR_BUDGET.md)

**Upgrading to v1.0.3** · Close the game and replace Banana-Zero's `dxgi.dll`.
Keep `dlssnr.ini` and all NVIDIA files, including the required `nvngx_dlssnr.dll`. You can remove
the old `banana.nvngx.dll` bridge once you switch. Earlier packages such as v1.0.1 still require
both Banana-Zero DLLs from their own ZIP.

**Pure NR+ → Match game range** fits scene-linear HDR input and protects
extreme NR peaks. It replaces the HDR input panel and separate highlight calibration.
See the [中文调整指南](docs/Manual-Colour-zh.md) or [adaptive mask guide](#adaptive-material-mask).

## What's in the box

This source tree packages one game plug-in with the following supporting files.

| File | What it does |
|---|---|
| `dxgi.dll` | Forwards DXGI calls to Windows and runs the NR pass and menu |
| `dlssnr.hdr10.example.ini` | Optional HDR10 settings. Only `dlssnr.ini` is read by the game plug-in |
| `README.md`, `docs/`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.txt` | Offline guide, reference data and licences |

**Required separately** · Supply one unmodified NVIDIA model, `nvngx_dlssnr.dll`. Its file properties
say "NVIDIA DLSSNR". Version 310.8.0.0 is about 166 MB and 310.9.16.0 is about 266 MB.

## Specifications

| | |
|---|---|
| GPU | GeForce RTX 50 series |
| API | DirectX 12 |
| Game must have | DLSS Super Resolution or Ray Reconstruction switched on |
| Model | `nvngx_dlssnr.dll`, supplied by you |
| v0.4.0 game checks | RTX 5090, HT 310.9.16.0, HDR10, single pass. See the scope below |
| New-model standalone tests | RTX 5090, driver 621.01, model 310.9.16.0, presets 1 and 2; see [compatibility notes](docs/DLSSNR_COMPATIBILITY.md) |
| Frequency response | One frame in, the same frame out |
| NR stage | Auto selects the best verified input. The live pipeline shows the active stage and fallback reason |
| Output | Full-resolution Pure NR+ with optional Adaptive lighting and range matching |

### Tested games

| Game | Put the files in | DLSS the game uses |
|---|---|---|
| The Witcher 3 (Epic, DX12) | `<game folder>\bin\x64_dx12\`, next to `witcher3.exe` | Ray Reconstruction + Frame Generation, through Streamline |
| PRAGMATA | Next to the game executable | Streamline, HDR10 |
| The Last of Us Part II Remastered | The game's root folder, next to `tlou-ii.exe` | Super Resolution + Frame Generation, through Streamline |
| Resident Evil Requiem (Steam) | The game's root folder, next to `re9.exe`, with [REFramework](#re-engine-games-and-reframework) | Ray Reconstruction + Frame Generation, through Streamline |
| Gears of War E-Day | `<game folder>\FairlightConcept\Binaries\Win64\`, next to `GoWEDay-Steam.exe`. Ships EasyAntiCheat: see [Anti-cheat](#anti-cheat) | Super Resolution, plus Frame Generation through Streamline |
| Grand Theft Auto V Enhanced | The game's root folder, next to `GTA5_Enhanced.exe`. Ships BattlEye: see [Anti-cheat](#anti-cheat) | Super Resolution + Frame Generation, through Streamline |

For v0.4.0 we compared paired frames from The Witcher 3 (DX12) and PRAGMATA with an instrumented build
at 2560 × 1440 input and 3840 × 2160 output. The other entries and feature combinations include earlier
tests. Detection depends on the buffers available in the current game build and scene.
See [Checking a different game](#checking-a-different-game).

## Installation

1. Close the game.
2. Find the folder that holds the game's main `.exe` (see the table above).
3. Back up any existing `dxgi.dll` in that game folder first. ReShade and OptiScaler may use the same
   filename. Banana-Zero does not chain to another DXGI plug-in. Leave Windows system files alone.
4. Copy Banana-Zero's `dxgi.dll` beside the executable. Place your unmodified `nvngx_dlssnr.dll`
   in the same folder if it is missing. One model copy is enough. Leave the game's other NVIDIA files
   in place, even if they are in separate engine plug-in folders.
5. Start the game with DLSS on. A small **green square** in the bottom-right corner for a few seconds means NR is
   running. That is the power LED. Enjoy the power LED.

On supported DX12 NGX initialization paths, Banana-Zero checks beside the executable and then beside
`dxgi.dll`. It keeps the game's listed folders and the calling plug-in's folder ahead of the local
fallback. Check `NR search` in `dlssnr.log` for the directories and `NR: model` for the actual file
NGX selected. A game that initialized NGX before Banana-Zero loaded can miss this step.

**Optional HDR10 example** · Only use this with HDR10 output and the 310.9.16.0 model. Back up your
`dlssnr.ini` first. Copy `dlssnr.hdr10.example.ini` to `dlssnr.ini` to try HT, one pass, adaptive lighting,
material guidance and game range matching. This example requests the late HDR10 stage and disables
the startup square. Press `End` to check the active path. Leave the example alone for SDR or scRGB.
A fresh installation uses the model's own preset, game range matching and automatic stage selection.

### RE Engine games and REFramework

Resident Evil Requiem closes itself a few seconds after it starts whenever a DLL like ours is in its folder, even with
NR switched off: that is the game's tamper check, not Banana-Zero. Install
[REFramework](https://github.com/praydog/REFramework) next to it (its `dinput8.dll`), which switches that check off.
REFramework then runs every DLL of the game's folder from copies in a `_storage_` folder; put Banana-Zero's files and
`dlssnr.ini` in the game's root folder all the same. Banana-Zero's menu works alongside REFramework's.

### Upgrading and removing Banana-Zero

**Upgrading** · Save the old plug-in files together for rollback. Once you install this build's
`dxgi.dll`, you may remove the old Banana-Zero bridge `banana.nvngx.dll` from the game folder.
Keep the NVIDIA model `nvngx_dlssnr.dll` and your `dlssnr.ini`. To roll back to a two-DLL release,
restore its matching pair from the same backup.

Coming from v0.1.1 or older? Style and the Model sliders never reached the model there, so whatever you set them to
did nothing. From v0.1.2 they work, and those old settings take effect. If the picture looks different after the
upgrade, right-click Style and the Model sliders to hand them back to the model.

**Uninstalling** · Close the game and remove only Banana-Zero's `dxgi.dll` and any old `banana.nvngx.dll`
from the game folder. Restore the previous DXGI plug-in if you backed one up. Leave NVIDIA files in place.
To discard saved settings and logs, also remove `dlssnr.ini`, `dlssnr.log`, `dlssnr.prev.log` and the menu's
backup under `%LOCALAPPDATA%\Banana-Zero\<the game's exe name>`.

### Anti-cheat

Banana-Zero's plug-in is unsigned. Anti-cheat software may refuse it or flag the account that loaded it.
Gears of War E-Day ships EasyAntiCheat; Banana-Zero was tested in its campaign only. Grand Theft Auto V Enhanced ships
BattlEye. Never take Banana-Zero into an online mode, GTA Online included, and don't use it in a game whose rules
forbid it.

### Break-in period

There is none. It sounds its best on day one. We just always wanted to write that.

## The in-game menu

Press **`End`**. The menu only opens while the game is actually running DLSS, so not in the main menu. Close it with
`End` again, `Esc`, or the **Close** button.

- While the menu is open the game gets no mouse input, and in most games no keyboard input either (in Gears of War
  E-Day the keys you press reach the game as well). It gets it all back when the menu closes.
- Holding a key or a mouse button as the menu opens (`End` itself counts)? That device stays the game's until you let
  go, so the game sees the release and you don't keep walking. After ten seconds the menu takes it anyway, and a game
  that reads raw input, like GTA V, may then treat that key as held until you press it again.
- Drag a slider for live changes. Click its number or Ctrl+click its track to type a value. Enter applies it
  and Esc cancels the edit. Right-click a slider to reset it.
- A hollow thumb and **Default** mean the model chooses the value. Drag or type to override it.
- Persistent settings are saved to `dlssnr.ini` next to `dxgi.dll`, a second after the last change and when the menu closes.
  Only the keys you changed are written; your own comments and lines in the file stay put. Edit the file by hand while
  the game runs and it is picked up too. If the menu cannot write that file (in GTA V something holds it open while
  the game runs), it saves a copy in `%LOCALAPPDATA%\Banana-Zero` instead, and from the next start on that copy is
  the file to edit (see [dlssnr.ini](#dlssnrini)).
- The footer shows resolution, SR or RR, input format, active weights and total NR GPU time when available.
  Open **Settings → Preview and diagnostics** for the breakdown.

| Tab | Controls |
|---|---|
| **Pure NR+** | Adaptive lighting, sky, Match game range and the three filters |
| **Model** | Weights, NR time budget, Auto calibrate, Pass 2, style, strength, local adjustments, masks and depth |
| **Settings** | Shortcuts, interface, preview, diagnostics and full reset |

**NR on**, **Freeze**, **Split** and **A/B original** stay under the tabs. Freeze reuses the captured frame
until released or the menu closes. Split shows DLSS on the left and Pure NR+ on the right. Adjust **DLSS share**
to move the divider. A/B temporarily shows the full original frame. Click **Back to NR** to return.

### Checking a different game

The line under the comparison controls describes the current DLSS inputs. It follows the actual
SR or RR call. In Streamline titles this covers the parameters passed to NGX by NVIDIA's
[SR](https://github.com/NVIDIA-RTX/Streamline/blob/main/source/plugins/sl.dlss/dlssEntry.cpp#L664-L720)
and [RR](https://github.com/NVIDIA-RTX/Streamline/blob/main/source/plugins/sl.dlss_d/dlss_dEntry.cpp#L839-L894)
plugins. Engine data that never reaches the call is unavailable.

| Status | Effect |
|---|---|
| **Full** (green) | Direct inputs for the current path. Display-encoded frames have no HDR input adjustments. |
| **Inferred** (blue) | A usable value came from another input, such as a projection matrix or matching texture dimensions. |
| **Reduced** (amber) | NR works with fewer guides or a fallback white source. Unavailable adjustments are grey. |
| **DLSS only** (red) | The original frame passes through. Read the reason beside the label. |

**Settings → Preview and diagnostics** lists individual inputs. Saved choices take effect again
when the missing input returns. **Waiting**, **Paused** and **Frozen** are temporary states.
A game must first reach a successful D3D12 DLSS SR or RR evaluation to open the menu.

- Clear hardware depth with a known direction enables sky controls. Without flags, an unambiguous
  RR perspective matrix can supply the direction. A matching RR display-depth texture can replace
  missing primary depth. Linear depth retains the ten bands but has no reliable sky endpoint.
- With unknown direction, the existing 4,096 samples steer layer precision toward the denser end
  of the range. Ambiguous distributions use symmetric bands. These votes never select sky pixels.
- Without reliable motion scale or extent, Adaptive stops reprojecting and disables dilation.
  If NR has its required resources but Adaptive cannot read either guide, it still stabilises by region.
  Missing required resources, an unusable output or a failed model evaluation leave the DLSS frame intact.

### Pure NR+

This build always uses Pure NR+ at full resolution. It reads older files without asking for an output mode.
To see the direct model result, turn off **Adaptive** and **Filters**.
If an old file has disabled the pass with a zero detail strength, click **Restore NR output**.

The direct path writes display-encoded RGB to an SDR target. For a linear HDR target it decodes sRGB and undoes
the input shoulder and white-point scaling. A clipped peak has no unique inverse, so very bright lights can change
substantially. The game can still apply its own post-processing.

#### Matching the game's lighting range (optional)

- Under **Pure NR+**, **Match game range** is on with **Adaptive** by default. Before NR,
  the GPU samples 4,096 points of scene-linear HDR. Trimmed midtones, bright surfaces and the
  upper tail set input white and shoulder. A valid game exposure anchors the meter. If it drops
  out, the scene meter keeps the last known relationship to mid-grey until a cut. With no prior
  game data the meter estimates white from the scene. The same curve is used for decoding.
- A large NR excess in the previous frame's broad bright band can request up to 0.18 EV of extra
  headroom. The request is bounded afresh each frame. Manual grading never feeds the meter. Cuts
  restart adaptation. A slow frame by itself no longer resets white if the sequence
  and scene are continuous. Late HDR10, scRGB and display-encoded SDR skip this input fit.
- After NR, up to 10,368 scene samples compare the original input with NR before highlight protection and
  grading. The curve follows the shadow floor, bright shoulder and upper tail more closely than
  midtones. It scales linear RGB together, limits the change to 0.95 EV and smooths the corrections
  across compatible frames. Flat or invalid frames skip the fit. A single hot pixel cannot set white.
- On the same switch, a per-pixel check also catches small sources missed by the grid. The knee is
  the higher of the scene's bright tail and 135% of the original pixel's largest linear channel.
  The scene threshold stays within 1–2 working whites for HDR and 0.72–0.82 for SDR. If a frame
  has too few useful samples or too little contrast, the global fit is skipped and the local check
  uses 1.50 for HDR or 0.80 for SDR. Only excesses above this knee roll off. All channels scale
  together before manual grading.
- In HDR, the game's current frame sets the brightness of bright clouds, fire and reflections.
  The transition starts at 60% of working white and reaches full weight at white, using the
  brightest linear component. Scene-linear input uses the scene's working white. HDR10 and
  scRGB display input use 203 nits. Neither path needs a sky label to protect a bright region.
- To keep texture, the shader compares the model output with its input across a small
  neighbourhood in the same frame. It removes the broad lighting change and carries both
  brighter ridges and darker grooves onto the original light. It rejects isolated spikes
  and tapers changes near hard edges and saturated colours. The detail term is smoothly
  bounded to ±10% before grading. A featureless area can stay unchanged.
- Above 406 nits, scene detail still passes through on the HDR display paths. Manual
  grading fades out between 203 and 406 nits to keep white light sources neutral.
  Covered HUD pixels retain their separate protection.
- With **Adaptive** off, **Match game range** still protects HDR lights locally. No histogram,
  motion vectors or depth buffer are needed for this part. SDR requires Adaptive for matching.
- Set `MatchRange=0` to bypass input fitting and game range matching. The independent HDR
  display shoulder still mixes in local texture between one and two diffuse whites.
  Adaptive's regional and sky stabilization stays active. No extra model pass is needed.
  The reference is the game's scene
  at the NR stage. Display-encoded SDR is decoded to linear light for the comparison and encoded
  again for output. When a game presenting SDR supplies a linear HDR scene to DLSS before tone
  mapping, the fit uses that HDR scene.
  Later game tone mapping and display processing can still change apparent brightness.
- Legacy INI settings for white source, EV and shoulder remain available as a fallback
  for scene-linear input with automatic fitting disabled. The statistics log reports the
  active curve on lines marked `[auto HDR input]`.

#### Adaptive lighting

**Adaptive** is on by default. Compare it on and off while walking past a lamp. Watch a distant wall,
a shaded area, and the sky. Disabling Adaptive also bypasses range matching and its peak guard. Manual colour remains independent.

- The meter compares 4,096 points to detect cuts and account for shifts of the HDR white point.
  Changes in the input's brightness pass through. A nearby torch no longer adjusts the whole picture.
- The filter samples up to 20 × 12 overlapping regions. With depth it separates each region into ten
  overlapping bands so foliage and distant hills can change independently. Without a readable depth view it uses a single
  estimate per region. It tracks the change in brightness and contrast added by NR relative to the same
  frame's input. A sudden jump gets a short correction. Repeated reversals sustain it. Stable NR lighting
  and slow ramps retain their spatial shape.
- With usable motion vectors and scale the filter looks up the previous location of each region. It checks depth when available,
  brightness, contrast, colour and sample coverage. It discards stale history after cuts and gaps. The filter
  stores numbers only. Each output pixel uses this frame's texture and colour.
- **Keep NR sky** is on by default. It tracks dim and bright sky separately and keeps the current NR cloud
  detail. Depth-identified sky skips the surface curve, so a foreground lamp cannot change cloud
  brightness through that curve. The local peak check uses the fixed fallback threshold on the sky.
  Saturated sunlight fades toward the source. Turn this off for the original sky. Without usable depth,
  sky pixels use the regional path. Check the mask in **Model → Depth and sky → Show sky mask**.
  Set **Sky tone** and **Sky structure** to 1.0 for the same model settings as the ground.

Fast intentional changes in the model's lighting can briefly attract a correction. A game can also change
exposure after the plugin. The log's `regions (valid, tracked, active)` gives counts on that sampled frame
and a peak correction estimate in stops. With depth, `layers` reports the same counts across depth bands.
`multi` counts regions with three or more usable bands. `sky NR` or `sky bypass` reports sky coverage.
`correction EV (dim, bright)` records both sky corrections. The two sky step measurements precede correction.

The status beside **Adaptive** reports the inputs actually used on the last NR frame. **Depth + motion**
uses both. **Depth**, **Motion only** and **Regions only** indicate which inputs remain available.

#### Filters

Use **Freeze** to compare the same frame. Toggle **Filters** to bypass all three sliders together.
**Reset filters** puts them at zero and keeps the saved mix available. Adaptive and range matching
stay independent.

| Filter | Range | Effect |
|---|---|---|
| **Hue** | ±30° | Rotates colours. Positive turns red towards yellow. |
| **Warmth** | ±0.25 EV | Left cools the image and right warms it. |
| **Colour** | ±100% | Scales a mix of colour adjustments together. Zero leaves Hue and Warmth alone. |

On upgrade, the existing adjustments become a reference mix. Hover over **Colour** to see its level.
The largest relative adjustment determines the signed percentage. For example, foliage −0.06, firelight
+0.28 and water/sky +0.60 start at +60%. At +30% each has half its original strength. Returning to +60%
restores the original numbers. The menu stores the amount separately so repeated changes do not accumulate.

A new profile and the opposite side of zero use a standard mix. Move right to boost faded colour, especially
warm lights, or left to soften it. The adjustments select pixels by colour and brightness, so similar paint or
clothes can change too. The input can help recover colour in bright flames, but an area that is white both
before and after NR provides no colour to recover. The settings stay fixed across frames.

### Model

The model controls are undocumented. Their visual effects are estimates from testing. Changing Style,
Local structure, Local tone, Auto mask or Skin structure can restart the model's history. Let the image
settle after dragging. **Reset model** restores model settings, sky and motion while retaining Pure NR+ settings.

| Control | Effect |
|---|---|
| **Weights** | DLL default, HT or CC Small FP8. On 310.9.16.0 the default is CC Small FP8. Switching keeps both features in VRAM until output size changes or the game exits. 310.8 has HT only. |
| **Style** | Standard, Natural or Cinematic. |
| **Intensity** | Model strength from 0 to 1. Leave at 1 for full effect. |
| **Local tone** | Local contrast from 0 to 1.5. |
| **Local structure** | Fine texture from 0 to 1.5. |
| **Auto mask** | Enables the model's skin adjustments where supported. |
| **Skin structure** | Appears with Auto mask. Type −1 to follow Local structure or pick 0 to 1.5. |

#### Adaptive material mask

Open **Model** and hover over **Adaptive mask** to inspect the guides in use. The switch defaults to on.
**Adaptive (part)** uses a subset of material inputs. **Effects only** can protect effects without material
guides. **Adaptive (n/a)** is disabled when there is no usable input or the mask cannot be applied. Ordinary
NR still works. **Auto mask** is a separate model control for skin. **Adaptive** under Pure NR+ stabilises
lighting independently.

- Only valid guides from the current NGX evaluation or matching Streamline tags contribute. Where possible,
  motion, depth, jitter and camera transforms align mask history. Newly exposed surfaces reject stale guidance.
  With less information the filter can use camera motion or just the current frame. History stores mask data,
  never a previous frame's RGB for blending into the current picture.
- Scene and albedo gradients, normals and roughness help distinguish surface detail from lighting edges.
  A partial set can still influence the estimate.
- Where the game identifies them, reflections, refraction, transparency, particles, emission, subsurface
  scattering, fog and out-of-focus regions can receive gentler adjustments. This does not identify objects.
- On 310.9.16.0, HT uses its [measured response table](docs/ht-response.json). CC Small FP8, including
  the DLL default, has a [separate curve](docs/cc-response.json) for texture-rich matte surfaces. It
  trades some added contrast for smaller shifts in average brightness. **FP8 matte** requires diffuse
  and roughness data. Without those inputs the analytic rules apply. These measurements use static
  crops and do not establish a visual preference. The plug-in does not train or ship model weights.

#### Display stage and second pass

**Auto** is the default. Press **End**. The green **NR** node follows the scene that was actually
processed. The selector underneath is the requested policy. The adjacent text reports the path that ran
and the reason a higher priority path was unavailable. A pending, paused or bypassed pass has no green node.

1. **Native UI** reads the clean tone-mapped scene. Once independent samples confirm the scene,
   UI alpha and final display agree, the model protects the interface at composition. **Pre-FG** shares
   the result when a live DLSS-G input matches. A missing FG input does not disqualify native UI.
2. **Pre-UI pair** updates a verified pre-UI surface and its matching HUD-less copy with one result.
3. **Pre-UI** uses a writable target on the same recording with continuous frame and viewport evidence.
4. **After SR** or **After RR** runs at the upscaler output while later inputs are missing or still qualifying.

Auto checks the presentation chain, dimensions, format and transfer. HDR10 needs a successful PQ
declaration. A 10-bit texture alone is ambiguous. A matching 8-bit or FP16 presentation chain can use
its SDR or scRGB default. An incompatible declaration disqualifies the late pass. Choose **SR/RR**
to pin the early path, or **HDR10**, **scRGB** or **SDR** to supply a known transfer if discovery fails.
These overrides still require valid guides and a verified target. Right-click the selector to reset it.

On the late HDR10 and scRGB paths, textured colours beyond Rec.709 can retain NR luminance detail
on the original colour. Flat wide-gamut patches keep the original colour. This uses the
existing model input. It adds no automatic white balance and no additional model pass.

If a write point disappears after SR/RR, that frame can pass through unchanged. The next evaluation
tries the next eligible path. An interrupted active route waits 90 rendered frames before reuse.
If the game evaluates native NR successfully, Banana-Zero steps aside.

**Pre-UI + lens** appears if Streamline supplies a compatible bidirectional distortion field alongside
the verified pre-UI image. Banana-Zero maps depth, motion and any active material mask to the scene.
It leaves the colour image at its original sampling positions. This is automatic within the selected
late stage. The [compatibility notes](docs/DLSSNR_COMPATIBILITY.md#lens-alignment) describe the limits.

**Model → NR time budget** is optional. Choose a view with fine detail and set **Target cost**
in milliseconds. Leave **Auto calibrate** on to compare candidate sizes against the same
full-size frame on supported presets. The comparison briefly adds GPU work. Once the size
locks, changes in scene load can move the cost above or below the target. Use **Recalibrate**
to try another view or turn the budget off to restore full resolution.

**Model → Pass 2** adds a second inference with its own history.
With **NR time budget → Auto calibrate** enabled on 310.9.16, **Weights** selects the first model.
The second pass can use HT or CC Small FP8 at its own resolution. Both sizes and the second
model lock together after a [single comparison](docs/NR_BUDGET.md#native-ui-and-pass-2).
Turn Auto calibrate off to keep both passes on the selected model at the same resolution.
**Texture** controls extra fine contrast. **Lighting** controls broader shading and defaults to zero.
Set both to zero to skip the second inference. Both sliders work after inference.
Range matching, its peak guard and manual grading run once after the mix. Pass 1 remains
available if the second inference fails.

At first use, the game shows pass 1 while the second model warms up. A 32 x 18 grid samples
the extra luminance bands before either slider. The meter rejects near-black and bright samples,
flat frames and, where the guides exist, sky, covered UI and fast motion. It takes the median of
nine usable frames. High fine contrast, broad shading or exposure drift, and frequent clipping
can reduce Structure, Tone and Intensity by at most 10%, 25% and 6% respectively. These are
conservative limits in the model's working space. If the sample is unreliable, the baseline stays
in effect. No calibration frame is written to disk.

The second model then gets eight hidden frames and fades in over 48 successful evaluations.
Calibration stays locked per model preset for this session, including across camera cuts, size
changes and toggling pass 2. A new session measures again. Existing INI values are starting
points. The meter never rewrites them or changes the resolution budget.

#### Depth and sky

**Sky tone** and **Sky structure** multiply their respective local settings by 0 to 2. At 1 they match
the ground. **Show sky mask** marks the far end of the depth buffer with purple stripes. Parts of the scene
that lack depth may also be marked. The stripes clear when the section or the menu closes or you change tabs.

**Mask blend** appears on supported models. With both sky and auto masks active, Auto keeps the lower
structure value for reductions and the higher one for increases. Opposing adjustments are averaged.
**Sky only** gives the sky mask priority. Sky tone remains independent. **Dilate motion** uses motion
from the nearer surface at edges. Test this while panning past thin branches against the sky.

### Settings

Click a shortcut and press a key to bind it. Esc cancels. **Default** restores End for the menu.
**Clear** unbinds A/B or Freeze. The Freeze shortcut also opens the menu.

**Theme** selects Dark or Kraft paper. **Menu output** can follow the game or use SDR or HDR.
**HDR menu** sets the interface white level from 80 to 400 nits. **Start badge** sets how long the
green square appears when NR starts. Zero hides it.

**Preview and diagnostics** shows frame counts, failures, model version, requested and active weights,
input sizes, depth convention, motion guidance, white source and GPU timings. **Model input** shows what the model sees. For linear HDR
input optional stripes mark compression in magenta and strong compression in red. **Model output** shows
the result before Pure NR+ adjustments.

Hover the **NR** allocation line for the NGX registry result, driver requirements and model statistics
when available. The MiB value is a snapshot reported by the model when a feature is created. It can
include multiple features and cached memory. The live rendering status takes precedence over the registry.

**Reset all tuning...** asks for confirmation before clearing the saved mix, model and picture settings.
It keeps shortcuts, interface preferences and logging options.

## dlssnr.ini

Optional, lives next to the game's `.exe` (the folder you put `dxgi.dll` in), one `Key = value` per line. The menu
writes it for you; this is for people who like to open the back panel.

| Key | Values | Default | In the menu |
|---|---|---|---|
| `Enabled` | 1 / 0 | 1 | NR on |
| `MatchRange` | 1 / 0 | 1 | Protect HDR lights. Adaptive also enables input fitting, output matching and peak roll-off. |
| `ExposureStability` | `scene` or `off` | `scene` | Adaptive. Legacy enabled values including `game` and `nr` map to `scene`. |
| `NRSky` | 0 / 1 | 1 | Keep NR sky. Requires Adaptive and sky depth. |
| `DetailStrength` | 0 to 2 | 1 | Legacy zero bypasses the pass. Any positive setting uses full strength. |
| `GradeEnabled` | 1 / 0 | 1 | Filters |
| `Hue` | −180 to +180° (slider ±30°) | 0 | Hue |
| `Warmth` | −0.25 to +0.25 EV | 0 | Warmth |
| `Colour` | −1 to +1, shown as a percentage | saved mix or 0 | Colour |
| `Style` | 0 standard, 1 natural, 2 cinematic | not set (standard) | Style |
| `Intensity` | 0 to 1; more acts as 1 | not set (1) | Intensity |
| `LocalStructure` | 0 to 2 | not set (1) | Local structure |
| `LocalTone` | 0 to 2 | not set (1) | Local tone |
| `SkinStructure` | 0 to 2, -1 follows local structure; only with `AutoMask = 1` | not set (-1) | Skin structure |
| `MaterialMask` | 1 / 0 | 1 | Adaptive mask |
| `LateNR` | `auto`, `probe` (pin SR/RR), `hdr10`, `scrgb`, `sdr` | `auto` | Pipeline selector on every page |
| `PreFG` | 1 / 0 | 1 | Pre-FG, when eligible |
| `NRBudgetMs` | 0 to 50 ms | 0 | NR time budget. Zero keeps full resolution |
| `NRBudgetAuto` | 1 / 0 | 1 | Auto calibrate when budgeting on supported presets |
| `SecondPass` | 1 / 0 | 0 | Pass 2 |
| `PassDetail` | 0 to 1.6 | 1 | Texture |
| `PassLight` | 0 to 1 | 0 | Lighting |
| `PassTone` | 0 to 1.5 | 0.7 | INI baseline for tone |
| `PassStructure` | 0 to 1.5 | 1.1 | INI baseline for structure |
| `PassIntensity` | 0 to 1 | 1 | INI baseline for intensity |
| `AutoMask` | 1 / 0 | not set (0) | Auto mask |
| `Preset` | 0 DLL default, 1 HT, 2 CC Small FP8 | not set (0) | Weights. 310.8 always selects HT. On 310.9.16.0, 0 and 2 share the same cached feature |
| `MaskBlendMode` | `auto`, 0 to 3 | not set (Auto) | Mask blend. 0 sky only, 1 average, 2 keep the lower, 3 keep the higher. Requires model support. |
| `InputType` | `auto` / `linear` / `tonemapped` | `auto` | File only. Auto uses the explicit DLSS HDR flag. If absent, linear HDR requires floating-point colour and exposure evidence. |
| `WhiteSource` | `auto` / `exposure` / `scene` / `manual` | `auto` | Legacy input fallback, file only |
| `WhiteEV` | -4 to +4 | 0 | Legacy white point fallback, file only |
| `Shoulder` | 0.5 to 0.95 | 0.70 | Legacy shoulder fallback, file only |
| `Compare` | 1 / 0 | 0 | Split |
| `CompareSplit` | 10 to 90 | 50 | DLSS share |
| `Preview` | `off` / `input` / `output` | `off` | Preview |
| `Zebra` | 1 / 0 | 1 | Highlight stripes in preview |
| `MenuKey` | virtual-key code, hex | `0x23` (End) | Menu |
| `ToggleKey` | same, 0 = not bound | 0 | A/B original |
| `FreezeKey` | same | 0 | Freeze |
| `MenuTheme` | `paper` / `dark` | `paper` | Theme |
| `MenuColour` | `auto` / `sdr` / `hdr` | `auto` | Menu output |
| `MenuNits` | 80 to 400 | 200 | HDR menu |
| `Badge` | 0 to 10 seconds | 3 | Start badge |
| `DilateMotion` | 1 / 0 | 0 | Dilate motion |
| `SkyTone` | 0 to 2 | 1 | Sky tone |
| `SkyStructure` | 0 to 2 | 1 | Sky structure |
| `StatsLog` | seconds, 0 = off | 10 | file only; a statistics line in the log every N seconds (`tools/bzstats.py` reads them); on by default while Banana-Zero is being developed |
| `DumpEvery` | seconds, 0 = off | 0 | file only; a frame dump to `%LOCALAPPDATA%\Banana-Zero\dumps` every N seconds, at most 16 (`tools/bzdump.py` turns them into pictures) |

The file accepts wider ranges than the sliders. An absent `Colour` uses the original values of `Tint`,
`Vibrance`, `Foliage`, `Firelight`, `WaterSky` and `Stone` directly. With a saved mix, `Colour=0` disables
that mix without erasing it. `ColourStrength` is unrelated to the new slider. Freeze, A/B and the sky overlay
are temporary. Obsolete `HighlightProtection`, `HighlightTest`, `Card` and `CardCorner` keys are ignored and removed
when the menu saves changes.

When the menu cannot write the file next to the game (a read-only folder, the file held open by another program, or a
security tool that stops the game replacing files), it writes its own copy, the file it read plus your changes, to
`%LOCALAPPDATA%\Banana-Zero\<the game's exe name>\dlssnr.ini`, for example `...\Banana-Zero\GTA5_Enhanced\dlssnr.ini`.
At the next start the newer of the two is read: whichever was changed last, in the menu or by hand, counts. While the
game runs, only the file that was read is followed: once the copy is the one read, edit the copy by hand, not the
file next to the game (that one is not picked up then, and the menu's next save makes the copy the newer again).
`dlssnr.log` names the file it read and the one it wrote. Delete the copy to go back to the file next to the game.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| No green square | DLSS is off in the game, the files are in the wrong folder, or `nvngx_dlssnr.dll` is missing. Read `dlssnr.log` next to `dxgi.dll`; it says what happened and why |
| `End` does nothing | The game is not running DLSS at that moment (main menu, loading screen), or another tool uses End. Rebind `MenuKey` |
| The game crashes at start | Another `dxgi.dll` or overlay is fighting for the same spot. Try with only Banana-Zero |
| Resident Evil Requiem closes a few seconds in, NR on or off | The game's tamper check. Install [REFramework](#re-engine-games-and-reframework) |
| Halos, noise, white fringes | Check Match game range and Model → Intensity |
| Colours look off | Freeze a frame. Toggle Filters and compare Hue, Warmth and Colour one at a time. |
| Menu too dark or washed out in HDR | Set Menu output by hand and adjust HDR menu |
| Menu changes do not reach `dlssnr.ini` next to the game, or are gone after a restart | Read `dlssnr.log`. `could not write ... (error 5 at the replace)` means the file is read-only, or Windows or a security tool refused the game the file; `(error 5 at the write)` means the game may not write that folder; `(error 32 at the replace)` means another program holds the file open (in GTA V something does while the game runs). In each case the menu saves its own copy instead, and the next start reads it (see [dlssnr.ini](#dlssnrini)). To keep the file next to the game after error 5 from a security tool, allow the game's `.exe` in that tool. `could not write ... either` means the copy failed too, and the changes are lost |
| Something failed | Any failure means "no NR on this frame" and the game carries on as normal. `dlssnr.log` and `dlssnr.prev.log` (the previous session) have the details. Attach them to an issue |

## Known limitations

- **DirectX 12 only.** Vulkan is the next milestone. DX11 is not planned.
- **Compatibility varies by game and build.** The `dxgi.dll` export list comes from Windows 11; other Windows versions are
  untested.
- **It costs frame time.** Check the status line on your machine. The model runs at full resolution by default. Set **Model → NR time budget** to target a lower cost.
- **The model's knobs are undocumented.** `nrprobe --tuning` measured that they act and what their defaults are; what
  each one does to the picture is our best guess from its name.
- Night scenes in Witcher 3, the pause menus and photo modes have not been tested specifically.
- The menu keeps the mouse from the game, and in most games the keyboard, but not a gamepad. In Gears of War E-Day
  the keys pressed with the menu open reach the game too. A key held as the menu opens and still held ten seconds later
  can stay held for a game that reads raw input (see [The in-game menu](#the-in-game-menu)).

## Version history

| Version | What changed |
|---|---|
| v1.0.3 | DX12 HDR hotfix. Highlights track the game's current brightness while retaining NR texture above 406 nits. Reduces patchy flashes when looking from a dark area into a bright sky. Existing settings still work. |
| v1.0.2 | One DX12 plug-in, `dxgi.dll`. Uses the game's initialized NGX runtime, preserves model search paths on split installs and fixes a shutdown fault. If another device closes the shared runtime, NR stops for the rest of that process. See [compatibility and test results](docs/DLSSNR_COMPATIBILITY.md#using-the-hosts-d3d12-core). |
| v1.0.1 | Smaller DX12 DLLs, fewer startup resources and locale-independent INI formatting. The log reader gained support for automatic HDR input. This release used a matching pair of plug-in DLLs. |
| v1.0.0 | Optional GPU time budget and one-time scene calibration. Pass 2 gains independent sizes, automatic model selection and separate Texture and Lighting controls. Bright sky recovery is independent of the ground exposure fit. |
| v0.4.3 | **Auto** selects the highest verified NR stage and shows the active route. Adds wide-gamut HDR detail, material mask compensation and a calibrated CC Small FP8 matte response. |
| v0.4.2 | **Match game range** fits scene-linear HDR input, matches output brightness to the game and limits new extreme highlights. Depth-identified sky keeps its own lighting history. Adds pre-UI lens-field alignment and runtime diagnostics. Retires the separate HDR input panel, **Auto calibrate** and **Protect whites**. |
| v0.4.1 | **Auto calibrate** replaces the sun chart. It measures one live scene and saves a single **Protect whites** value. The slider remains editable. Highlight protection now targets light added by NR. Unrelated Streamline callbacks skip the NR render lock to reduce intermittent flashes back to the original image. |
| v0.4.0 | Pure NR+, regional lighting stability, highlight protection and manual colour. Adds adaptive material and effect masks, optional display stages with native UI correction, pre-FG sharing and an optional second pass. |
| v0.3.5 | Switching between HT and CC Small FP8 on 310.9.16.0 reuses the two features at the current output size. Freeze stays on the selected DLSS handle. Shutdown finishes pending menu saves in order. Zero Strength skips idle model work, and zero Colour skips the separate white balance passes. Defaults and shaders are unchanged. Tested with the real model on an RTX 5090 outside games. |
| v0.3.4 | A menu change made while a DLSS evaluation waits for the menu lock keeps its pending save and temporary A/B state. The settings concurrency test starts from a valid snapshot, so an early reader no longer reports a false failure. Preview and readout deadlines keep their 30 Hz / 10 Hz cadence across different frame rates, instead of shortening every interval. White-balance sums use a precision chosen for the model's actual size, retaining the 4K precision and avoiding signed integer overflow at 8K; when the grey weight is below its rounding uncertainty, the correction uses the mean tint without fitting a slope. Defaults are unchanged. Built and checked on GitHub's Windows runner; this release has not been tested on an RTX GPU, with the real NR model, or in a game. |
| v0.3.3 | Less work around the model, a simpler menu, the same picture. A frame with statistics (StatsLog, or the preview) no longer sums the white balance twice; the white balance's sums now come out the same every run (with Model white balance on, the same frame could differ by the smallest step from run to run). The NR pass binds its own state once a run of passes, writes a descriptor only when its view changed (4 a frame instead of 20) and, with NR off, leaves the game's command list alone. The menu draws its picture over the game's only where the panel is, renders the preview at 30 Hz and its readouts at 10 Hz, and a mouse that only moves no longer contends with the frame. Settings are copied whole instead of kept as snapshots freed five seconds later (a table that, full, kept the rest for ever). The menu has four pages: **Picture**, **Model** (Depth and sky folded at its end), **Compare** (with Diagnostics) and **Settings**; sliders show their value; the head says what NR's own processing costs on the GPU beside the model. Measured at 4K on an RTX 5090: 0.005 ms less on the GPU, most of the gain is on the CPU. The picture is the same as v0.3.2's, to the smallest step in a tenth of a percent of pixels with Model white balance on |
| v0.3.2 | **Model white balance** no longer goes wrong on a frame mostly of one saturated colour. v0.3.1 summed the greyish pixels' colours and their squares rounded at every wave of threads, and took the spread as the difference of two large sums; in a frame with little grey, all of one strong colour, that difference was mostly rounding, and the fit could take several EV of colour off the frame (the test of it took (-0.8, +1.6) EV off where (+0.07, -0.14) was right). The spread is now summed around the mean in a pass of its own, each group of threads rounds once, the rounding the sums can still hold counts against the fit, and a fit that has to reach far from the greyish pixels to find grey counts for less: a frame of one colour gets its mean tint taken off, as v0.3.0 did. Where the greyish pixels lie near grey the picture is as v0.3.1's: on the Quake II RTX frames it was measured on, the colour left on near-grey pixels is within 0.003 EV of it. Frames whose greyish pixels are all strongly coloured now get nearer their mean tint taken off, as with v0.3.0. The log's statistics line also gives how far the fit reaches (d^2). The pass costs 0.05 ms more at 4K |
| v0.3.1 | **Model white balance** tells the model's white balance apart from its change of saturation. The model also takes some colour out of near-grey colours (a warm-lit wall loses a little of its warmth), and v0.3.0 took the mean tint of all greyish pixels for the white balance, so in a warm or colourful scene it divided out the wrong amount and the greys' colour moved from frame to frame more than with no correction at all. The white balance is now the tint of a grey, fitted every frame over the greyish pixels against their own colour; where they all have one colour it is their mean tint, as before. Measured on path-traced Quake II RTX frames through the real DLSS, `dxgi.dll` and model, each frame shown on its own after a Reset, with no motion and a fixed white point, the model's picture taken once it had settled: the colour left on near-grey pixels is about 30% less, and its change from one such frame to the next 30 to 40% less. That says nothing yet of play, where the model's history, motion vectors and the scene meter come in. Saturated colours keep about 0.01 to 0.02 EV less of their warmth or coolness. A frame mostly of one saturated colour could get a wrong colour correction of several EV; fixed in v0.3.2. The log's statistics line gives the fitted white balance and the greys' mean tint side by side, and calls the grey after the composite what it is, a prediction. New: `nrhost.exe` and `tools\nrloop.py`, which run the whole pass on real DLSS without a game, and `tools\q2capture.py` for frames to run it on. The default picture differs from v0.3.0 where the model shifts the white balance |
| v0.3.0 | The colours no longer drift and bright lights no longer turn purple; the picture no longer breathes. The model shifts the white balance of the whole picture as the scene changes (in Forza Horizon 6 the greys of a road went yellow and blue by turns within seconds). **Model white balance** (Advanced, default 0) measures that shift every frame on the greyish parts of the picture, as a gain per colour channel, and divides it out of every pixel's colour change: greys stay grey, the model's local colour changes stay, and a frame with little grey in it has less taken off. The model's colour change now goes in at a pixel's own light only up to **Highlight colour** (new, default 2 EV) above the white point, so a light hundreds of times as bright as the white point no longer takes on the colour of the model's glow around it. The scene meter follows a brighter scene within about a second and a darker one over several, and lets the brightness wander by a quarter of an EV without following it; in Forza Horizon 6, which gives no exposure, it had moved the white point by up to 3 EV within two seconds. **Global brightness** and **Highlight restore** are gone: the first took off a mean that the highlights outweighed, the second had been off since the first playtest. Files that still have them load as before, without a word in the log. The statistics line in the log says how much of the model's white balance was found and taken off. The default picture differs from v0.2.1 |
| v0.2.1 | Four fixes found by reading the code against Direct3D 12's rules; none has been seen to go wrong in a game. When the game changes its render resolution without changing its output size (another DLSS quality mode, or dynamic resolution), a typeless depth or motion vector texture was still copied for the model at its old size; its copy now follows the texture. A depth texture is now copied whole, as Direct3D 12 requires, both for the model and for the frozen frame. After the NR pass the game's graphics descriptor tables are set again too: the pass changes the descriptor heaps, which leaves them undefined, and a game that draws on after DLSS without setting them again could read the wrong descriptors. Textures and model features that are no longer used are released only once the GPU has finished every frame that used them, and a frame's descriptors are written again only once the GPU is done with the frame that last used them, rather than after a count of 8 frames (a frame that would have to wait goes without NR instead). The picture is the same as v0.2.0 |
| v0.2.0 | A little less GPU time for the NR pass. The scene meter runs only on the frames that use it: with the game's exposure (Auto in TLOU2 and GTA V, or Game exposure) or Manual as the white point, its pass over the whole frame is no longer run. Where it does run (Scene meter, or Auto in a game that gives no exposure, such as Witcher 3) it reads one pixel in sixteen, a different one in each 4x4 square so that no pattern in the frame falls in step with them; on the 160x90 test frame the white point it finds is within 0.04 EV of the one from every pixel, and a real frame has hundreds of times more pixels. A switch to the meter (GTA V around its pause menu, with Auto) starts from that frame's own brightness, not from a value followed over the frames before. With the game's exposure or Manual the picture is the same as v0.1.8 |
| v0.1.8 | With Model input size below 100%, the three textures that carry the model's change back to the full frame are made at the model's size, not the frame's: at 4K about 150 MB less video memory at 50%, about 175 MB at 33.3%. The menu's own shaders are compiled with the build, so the first open no longer compiles them in the game. A first open whose swap chain check took more than 5 seconds could leave that check writing to memory no longer its own; it no longer can. `dlssnr.ini` saved again with the same values (only a comment changed, say) is no longer taken as a new file, so the menu keeps its unsaved changes. The picture is the same as v0.1.7 |
| v0.1.7 | Model file 310.9.16.0 works, as well as 310.8. It carries a second set of weights, CC Small FP8, and uses it unless told otherwise: the new **Model** page picks DLL default, HT (the weights 310.8 has) or CC Small FP8, and `Preset = 1` brings back HT. A change of weights rebuilds the model, and only when the weights really change. The new model can use the sky sliders and Auto mask together: on the Depth page, **Sky + Auto mask** has Auto mask, Skin structure and **Combine**, which on Auto picks how the two masks work together from the sliders and says what it picked and why. A later model file is recognised by what it carries, not only by its version number. Slider values are saved exactly (1.0625 used to come back as 1.062). 310.9.16.0 has been tested on an RTX 5090 outside games (both weight sets, every mask combination, Model input size down to 33.3%), not yet in games. With model 310.8 the picture is the same as v0.1.6 |
| v0.1.6 | Grand Theft Auto V Enhanced works. The mouse works in the game after the menu closes: the menu's mouse no longer goes through Dear ImGui's Win32 backend, which took and released the mouse capture on GTA V's window at a click in the menu (v0.1.3 did at every click; v0.1.5 still could before the first raw mouse data). A key or mouse button held as the menu opens keeps its device the game's until it is let go, ten seconds at most. NR no longer skips a frame at each command list's first pass: GTA V records DLSS on many different command lists, so v0.1.5 skipped 1,001 of 19,707 frames there, most of them in the first minute and then one every few seconds, seen as walls and pale surfaces flashing brighter; v0.1.6 skipped 2 of 33,960, both before NR had run once. When the menu cannot replace `dlssnr.ini` next to the game (in GTA V something holds it open while the game runs), it saves a copy in `%LOCALAPPDATA%\Banana-Zero`, and the newer of the two is read at the next start. The log says much more while Banana-Zero is being developed: why NR skipped a frame and why Banana-Zero restarted the model's memory (the first 20 times for each reason, then the 32nd, 64th and so on), a line every 10 seconds that counts them all, and `StatsLog` on by default. The picture is the same as v0.1.5 wherever NR ran before |
| v0.1.5 | NR runs on every frame in games whose command lists each carry a function table of their own: in Gears of War E-Day v0.1.4 ran it on about 2.5% of the frames, v0.1.5 on 99.8%. The menu reads the mouse (and, where it has to, the keyboard) from raw input on a thread of its own, so it works in games whose window messages no hook sees, and while it is open Windows makes no mouse messages for the game, so a click in the menu is not also a click in the game. The picture is the same as v0.1.4 wherever NR ran before |
| v0.1.4 | Resident Evil Requiem works, with [REFramework](#re-engine-games-and-reframework). The NR pass now puts back what the game had bound on its command list (some games, RE Engine among them, rely on it surviving the DLSS call, and crashed), and the menu opens, works and closes alongside REFramework's own hooks. `dlssnr.ini` is read next to the game's `.exe` first. The menu reads its input without touching the game's window procedure. The picture is the same as v0.1.3 |
| v0.1.3 | The release candidate held up in play and is now the current release: [Speed (experimental)](https://github.com/swaggypatrol/Banana-Zero/blob/v0.1.3/README.md#speed-experimental) and [Depth (experimental)](https://github.com/swaggypatrol/Banana-Zero/blob/v0.1.3/README.md#depth-experimental) are in. New since the candidate: Model input size goes down to 33.3%, with notches at 33.3%, 50%, 66.7% and 80% and 1% steps between them. Leave both pages as they come and the picture is the same as v0.1.2 |
| v0.1.3-rc.1 | A release candidate, published as a pre-release: v0.1.2 stays the current release until this one has seen more games. New: [Speed (experimental)](https://github.com/swaggypatrol/Banana-Zero/blob/v0.1.3/README.md#speed-experimental), the model on a smaller copy of the frame for less GPU time, with the pass's GPU time on the page; [Depth (experimental)](https://github.com/swaggypatrol/Banana-Zero/blob/v0.1.3/README.md#depth-experimental), motion vectors dilated by depth and the sky's own Local tone and Local structure. New for builders: `nrprobe --subrects`. Leave both pages as they come and the picture is the same as v0.1.2 |
| v0.1.2 | The knobs are connected now. Style and the five Model knobs were handed to the model only when it was created, but the model reads them every frame, so in v0.1.1 they did nothing. They now act from the next frame, every slider applies while you drag, and turning a knob no longer rebuilds the model. New: `nrprobe --tuning` measures what the knobs do |
| v0.1.1 | The first public release. The menu and this manual learned English |

## How it works

- `dxgi.dll` forwards every export of the real `System32\dxgi.dll` (generated stubs, see `tools/gen_dxgi_exports.py`),
  with observers on the three factory calls. The game receives the original objects. Native swap-chain
  creation and successful SetColorSpace1 calls provide presentation evidence. No colour setting is changed.
- Banana-Zero observes Create, Evaluate, Release, Shutdown and Shutdown1 on the game's NGX core (`_nvngx.dll`).
  Private NR calls run separately from the host calls visible to the plug-in. If NGX calls back into shutdown
  on a thread already inside NGX, that nested request returns `FAIL_Denied` to avoid waiting on itself.
- If a local model is present, the two supported initialization entry points can append a fallback directory.
  The game directories stay first. The log reports `unsupported SDK layout` if the plug-in cannot extend the list safely.
- After an SR or RR evaluation, Auto either reserves a verified late input for that frame or runs NR
  on the upscaler output. Only one route can write. Higher priority candidates continue to be checked.
- Pure NR+ decodes the full-resolution output, optionally applies the Adaptive corrections,
  matches the game range with a local peak guard and applies manual colour once. Only the NR side of a split is changed.
- The adaptive path derives per-pixel controls from the guides the game supplies to NGX and Streamline.
- The NR pass binds descriptor heaps, a compute root signature and pipelines of its own on the game's command list.
  Banana-Zero follows what the game has bound (through the command list's function table, or each list's own where
  every list carries one) and binds it again when the pass is done, because some games set it once and expect it to
  survive the DLSS call. That includes the game's graphics descriptor tables, which a change of descriptor heaps
  leaves undefined.
- Every recording into the game's command list ends with a small marker the GPU writes once it has finished the work
  before it. Banana-Zero reuses its descriptors and releases textures it no longer needs only once those markers show
  the GPU is done with them; it never waits for the GPU. It follows lists from the first DLSS frame it sees, before NR's own first frame, and knows
  each one from its creation (for that it also takes the device's CreateCommandList entry) or its last Reset after
  that; a list it saw neither of (one already recording at that first frame) gets no NR on that one frame.
- The game loads one Banana-Zero plug-in, `dxgi.dll`. Earlier builds shipped the D3D12 model call
  adapter as a separate `banana.nvngx.dll`. NVIDIA's `nvngx_dlssnr.dll` remains a separate input.
- Banana-Zero asks the game's initialized NGX runtime for feature 18. The driver chooses the model.
  If creation fails, the game keeps its original rendering. Check `dlssnr.log` for the model path,
  `CreateFeature(18, ...)` result and successful NR frame count. A successful native game NR call takes priority.
- On shutdown, the plug-in releases its own features and parameters before the game closes NGX. Closing a
  separate device leaves the active overlay alone. A scene lent to frame generation stays alive until both
  GPU queues report completion. If a list never runs, its pending scene can remain allocated until process exit.
- Look for `NGX exception` in `dlssnr.log` or `dlssnr.prev.log` after a failure. It identifies the operation,
  thread and fault location for selected exceptions that reach the plug-in's NGX call site. The game keeps
  its own exception handlers. An exit elsewhere, including a forced termination, may leave no such line.
- Ray tracing, path tracing, sharpening, frame generation and Reflex settings stay under game control.

## Building

You need Visual Studio 2022 (Build Tools are enough, toolset v143), Windows SDK 10.0.26100.0 (its `dxc.exe` compiles
the shaders), and `git` and `python` on your `PATH`.

```
"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe" dlssnr.sln -p:Configuration=Release -p:Platform=x64 -v:minimal -m
```

The game plug-in is `build\Release\dxgi.dll`. Its build stamp comes from
`git describe --always --dirty --abbrev=7`. Keep test programs and fixtures in the build folder.
Older standalone tools that explicitly load `banana.nvngx.dll` need the bridge from their matching
build in their own test directory. This dependency belongs only to those tools.

`dlssnr.log` lives next to `dxgi.dll`. Each line starts with seconds since the log opened; it records the build stamp,
which real `dxgi.dll` was loaded, when the NGX runtime was hooked, each Create and Release, the NR setup, menu events
and a periodic report.

### Tests

Run these from the repository root after a build. Exit code 0 means pass; a nonzero code means failure.
`menutest --no-input` tests the NGX input reader, menu and recovery without sending system keyboard or mouse events.
`shadertest --warp-output` runs synthetic output checks on the software adapter. Use `--warp-dawn` for the lighting subset.
With the real model in the test folder, `nrhost --exposure 1.2 --exposure-gap --frames 96 --capture 31,63,95 --out gap levels.pfm`
withdraws exposure for the middle 32 frames. Check `NR inputs` in `dlssnr.log` for game texture, scene meter, then game texture again.

| Program | Needs | Checks |
|---|---|---|
| `python -B tests/test_bzstats.py` | Python 3 | Verifies automatic and legacy HDR statistics, regional and sky diagnostics, and SDR log records |
| `python -B tests/test_package_release.py` | Python 3 | Checks the ZIP and its manifest using a synthetic DLL fixture, including rejection of extra files |
| `build\Release\dxgitest.exe` | nothing special | The export table matches the real `dxgi.dll`, every export reaches its real function, and a DXGI factory and D3D12 device can be made through ours |
| `build\Release\ngxtest.exe` | nothing special | Checks forwarding, successful native NR handoff and failed native calls using a fake NGX runtime |
| `build\Release\menutest.exe` | nothing special | Draws the panel with no GPU, drags sliders with fake mouse events, checks that every step of a drag applies at once, right-click reset and the ini write-back. Then the menu's input on a hidden window with a message loop of its own: the hook, the raw input going to a thread of ours with the mouse's window messages off, and the game's own registration put back. Then a game that registers its raw input as GTA V does (no window, no flags), its window holding the mouse capture: a click in the menu leaves the capture alone and asks the game's window for no `WM_MOUSELEAVE`, a key held at the open keeps the keyboard the game's until it is let go, and a wheel notch in every frame is taken in that frame, every frame ending at the menu's own pointer. Then the menu's own copy when a file cannot be replaced (a read-only one), with `%LOCALAPPDATA%` pointed at the test's own folder under `%TEMP%`. It sends F24 and a one-count mouse move and back with `SendInput`, which leave your keyboard and cursor as they were |
| `build\Release\shadertest.exe` | any D3D12 GPU | Runs the shaders on synthetic frames and compares them with the same maths on the CPU, and checks that the game's compute state is followed and put back after the NR pass, also on lists with function tables of their own, that the game's graphics descriptor tables are set again after the descriptor heaps, and that a list made or reset after Banana-Zero began following lists is known at its first pass. Also that a typeless depth texture copied whole into a typed one holds every texel where it lay, and that the completion marker lands once the list has run |
| `build\Release\modeltest.exe [old-dll new-dll]` | no GPU | Checks typed parameters, sticky-default resets, profiles and rebuild decisions. Optional fixtures are inspected as file version resources, not executed |
| `build\Release\nrprobe.exe [--model <path>] [--preset N] [--mask-blend N]` | RTX 50 + `nvngx_dlssnr.dll` | Creates and evaluates the real model on the real GPU, then tears down in the same order as `dxgi.dll`. Every auxiliary feature uses the selected preset too |
| `build\Release\nrprobe.exe --model <path> --preset N --mask-tests` | the same; a DLL with MaskBlendMode | Runs all 16 combinations of blend mode, AutoMask and external mask (finite output each), then checks the modes' behaviour: 1 to 3 equal 0 without Auto mask or without an external mask, differ from 0 with both, and min differs from max |
| `build\Release\nrprobe.exe --model <path> --preset N --preset-tests` | the same; a DLL with two weight sets | Creates a feature per preset request 0, 1 and 2 and checks that requests selecting the same weights give the same picture and the others do not, so the creation key demonstrably reaches the model |
| `build\Release\nrprobe.exe --tuning` | the same | Also measures what the model does with its knobs: that each one acts when written every frame, the model's own defaults and clamps, which motion-vector scale it wants, whether motion vectors dilated by depth help it along moving edges and thin bars, whether a control mask sets it per pixel, and, given Witcher 3 frame dumps (`DumpEvery`), how each setting moves the colours |
| `python tools\nrloop.py identity` (also `bright`, `night`, `frames`) | RTX 50, the model and a DLSS DLL (`python tools\nrloop.py prepare --model <path> --dlss <path>` copies them into `build\Release`), Python with numpy | Runs `build\Release\nrhost.exe`, a game with no window: DLSS Super Resolution at DLAA through the driver's NGX runtime, `dxgi.dll`'s NR pass after it with the real model, and a second DLSS feature on the same input that NR does not follow, so every frame comes out with NR and without. `identity`: NR off and DetailStrength 0 leave DLSS's picture bit for bit. The other commands compare the legacy v0.3 white balance settings. Pure NR+ ignores GlobalColour and omits the white balance R/G log field. Use `tools/bzstats.py` for current exposure and sky statistics. The pixel measurements run on synthetic scenes or on frames from `tools\q2capture.py` (Quake II RTX's demo, path traced, in HDR; it needs the display in Windows' HDR mode). One run at a time: each writes `dlssnr.ini` beside `nrhost.exe` |
| `build\Release\nrprobe.exe --subrects` | the same | Runs the model on smaller pictures inside a feature made for the full one, as Model input size does: that the result matches a feature made at the smaller size, that nothing outside the smaller picture is written, how long each size takes, and which motion-vector scale it wants then |

To check model changes and shutdown, run `nrhost.exe` from a separate test directory with
`dxgi.dll`, your own NR model and a `snippets` directory containing the SR DLL. Each run
overwrites the test directory's `dlssnr.ini`. For example, with a linear HDR PFM and a
dual-preset model, run

```powershell
.\nrhost.exe --out frames --frames 320 --memory --set Preset=2 --at 80:SecondPass=1 --at 160:SecondPass=0 --at 240:Preset=1 scene.pfm
```

Use `--set` for the initial state. Supply subsequent frame numbers in ascending order, starting
at 1. Multiple changes at the same frame share one file replacement. The test pauses briefly for
the settings worker, so exclude those pauses from performance measurements. Check `dlssnr.log`
for the actual presets, second-pass totals, successful NR frames and private feature releases.
The host can finish successfully with NR bypassed. Memory samples report process-local GPU usage,
the adapter budget and private CPU bytes. They include the test host and driver allocations.
For direct NGX runs, `--gpu-time` also reports CPU time spent recording the first SR evaluation including
NR. Both timing series skip the first 32 frames. Run at constant settings when comparing performance.
For an engine that initializes NGX from a separate plug-in directory, see the two
initialization variants in [the test caller](tests/ngx_caller.cpp).

For a direct NGX test with two devices on one adapter, set `BZ_TEST_NGX_SECOND_DEVICE=1`
in the test process environment and leave `BZ_REAL_SL` unset. The host initializes both devices,
renders on the first, waits for its own work and closes the second device first. This requires
a D3D12 device factory that can create a separate device. Some drivers shut down the shared NGX
runtime on that first close. The test accepts `NotInitialized` on the main close only after a
successful zero-output secondary close and confirmation in the plug-in log. See the
[driver observations](docs/DLSSNR_COMPATIBILITY.md#using-the-hosts-d3d12-core).

For Streamline integration checks, run each of `tests/replay_ui.py`, `tests/replay_late.py`,
`tests/replay_adaptive.py`, `tests/replay_adaptive.py --cut` and `tests/replay_sky.py` from its own empty
`validation-live`
directory after copying the files listed at the top of the script. These use synthetic scenes and
tags with real DLSS and NR runtimes. No NVIDIA runtime DLL is distributed in this repository.
The sky replay uses a fixed sky and a pulsing foreground lamp. It checks both the largest frame-to-frame
change and the difference in sky brightness between the lamp's bright and dim phases.
Set `BZ_VERIFY_AUTO=1` for automatic stage selection. The UI suite also changes the available
tags during playback. The late suite covers 10-bit SDR, missing transfer and a live PQ-to-SDR switch.
Set `BZ_VERIFY_LENS=1` for a separate run of `tests/replay_late.py` with zero, changing, missing,
incompatible and separately submitted lens fields. Combine it with `BZ_VERIFY_DUAL=1` for two passes.
For the 310.9.16.0 default weights, run `tests/replay_adaptive.py --cut --cc` with
`BZ_VERIFY_MATERIAL=1` to check complete and partial material inputs and local scale changes.
The offline table tools take local captures and write measurement data under `lab/`.

### Regenerating the export stubs

`src/dxgi.def`, `src/dxgi_stubs.asm` and `src/dxgi_exports.h` are generated from the real `dxgi.dll`. Do not edit them
by hand:

```
python tools\gen_dxgi_exports.py
```

Every build compares the new `dxgi.dll` with the local `System32\dxgi.dll` and warns when Windows has added exports.

### Releasing

1. On a Windows PC, in a fresh clone, create an annotated tag on `main` whose message is the release notes:
   `git tag -a vX.Y.Z -F notes.txt`. Git drops every line that starts with `#` from a tag message, so no Markdown
   headings. A release candidate is tagged `vX.Y.Z-rc.N` and goes through the same steps; it is published as a
   pre-release, and the latest release stays the one before it.
2. Check out the tag, build, and run every test above.
3. `python tools\package_release.py vX.Y.Z` checks the tree and the `dxgi.dll` stamp against the tag.
   It writes `dist\vX.Y.Z\Banana-Zero-vX.Y.Z.zip` and `SHA256SUMS.txt`. Run
   `python tools\package_release.py --verify vX.Y.Z` to check the archive against the manifest
   and the repository's file list. The package excludes NVIDIA files, test assets and old bridges.
4. Branch `release/vX.Y.Z` from the tag, commit only `dist\vX.Y.Z\`, push the tag, then push the branch.
5. `.github/workflows/release.yml` verifies the package again and publishes the release. It builds nothing: what ships
   is exactly what was built and tested on the PC.

### Source map

| Path | What |
|---|---|
| `src/main.cpp` | `DllMain`: loads the real `dxgi.dll`, fills the forwarding table |
| `src/ngx_hook.*` | The five NGX hooks |
| `src/nr_inputs.h`, `src/nr_ngx_inputs.h` | Per-frame capabilities, NGX parameter reader, fallback policy and labels |
| `src/nr_dx12.*`, `src/nr_frame.h` | Private NGX features, parameter blocks, encoding and compositing |
| `src/model_config.*` | Known DLL version profiles, typed creation/evaluation keys, preset rebuild decisions |
| `src/nr.hlsl`, `src/nr_stats.hlsl`, `src/nr_common.hlsli`, `src/nr_shared.h` | The compute shaders and the maths they share |
| `src/settings*` | `dlssnr.ini`: reading, hot reload, the menu's write-back and its own copy |
| `src/menu*`, `src/overlay_dx12.*`, `src/keys.*`, `src/freeze.*` | The menu, drawn with Dear ImGui on the game's swap chain |
| `src/dxgi.def`, `src/dxgi_stubs.asm`, `src/dxgi_exports.h` | Generated export forwarding |
| `tests/` | The test programs above, plus a fake NGX runtime |
| `tools/` | Build helpers, packaging, `bzstats.py` / `bzdump.py` for the measurement output, and `nrloop.py` / `q2capture.py` for the closed loop |
| `third_party/imgui/` | Dear ImGui v1.92.9b, unmodified |
| `sdk/` | NVIDIA NGX SDK headers |

## Help wanted

Banana-Zero was built by one enthusiast and a lot of patience. Things we would love help with:

- **More games.** Try any DX12 game with DLSS on an RTX 50 card and open an issue with the game, your folder and both
  log files, whether it worked or not.
- **Vulkan support.** The obvious next step. The NGX calls look the same; the plumbing does not.
- **Tuning.** Since v0.1.2 the model's knobs actually do something. What, exactly? Style, Local structure, Local tone
  and friends are undocumented, so screenshots with A/B pairs are gold.
- **HDR feedback.** Include the input format and the white point and shoulder reported by `StatsLog`.
- **Frame time.** A proper measurement of this build, and ideas to make the non-model part cheaper without touching
  image quality.
- **Gamepad users.** The menu does not block the gamepad yet.

Pull requests are welcome. Please run the tests before sending one, and say what you tested on.

## Code signing

Who may sign Banana-Zero's releases, how they are built and what is signed: [Code signing policy](docs/CODE_SIGNING_POLICY.md).

## License and fine print

Banana-Zero's code is MIT licensed, see [`LICENSE`](LICENSE). `dxgi.dll` includes Dear ImGui (MIT); see
[`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt).

Banana-Zero is an unofficial hobby project. It is not affiliated with, endorsed by or supported by NVIDIA. NVIDIA,
GeForce, RTX and DLSS are trademarks of NVIDIA Corporation. `nvngx_dlssnr.dll` belongs to NVIDIA and is not
distributed here. Using injected DLLs in games with online components or anti-cheat is at your own risk.

No bananas were harmed in the making of this software.
