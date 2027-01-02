# River

River is an offline source for the DX12 nrhost test harness. Each capture uses
two DLSS features at DLAA resolution on the same inputs. The followed feature
receives Banana-Zero. The other provides a DLSS reference. No screen access,
game process, global hotkey, listening socket or resident service is required.
The first render starts an isolated headless Edge process. Later runs with the
same scene settings reuse the rendered frames but still run DLSS and NR.

## Setup

Build the x64 Release solution. Use Python with NumPy and Pillow, Node.js 22+
with npm, Microsoft Edge, and a local folder of matching NVIDIA libraries
(nvngx_dlss, nvngx_dlssnr, sl.interposer, sl.common, sl.dlss). From the repository
root, use PowerShell and supply the path to that folder. The optional portrait
sheet is a 3:2 PNG. The test captures and the sheet stay local.

    ./tools/river/setup.ps1 -NvidiaDir D:\path\to\runtime -Portraits D:\path\to\sheet.png
    python tools/river/river.py valley
    python tools/river/river.py face --width 960
    python tools/river/river.py face --width 960 --no-sss
    python tools/river/river.py portraits --two
    python tools/river/river.py valley --pan 1 --count 5 --all --two --streamline --ms 4
    python tools/river/river.py rapids --dusk --ui --model fp8 --two --ms 2

The default working folder is build/river. An optional local build/river.path
file can name a dedicated absolute directory for this worktree. Setup copies
the current `dxgi.dll` and `nrhost.exe` into its runtime folder alongside the
local NVIDIA libraries. Refresh those copies after a build.
The package lock pins Three.js and Playwright Core. Only setup needs internet.

For a two-DLL baseline only, pass `--legacy-bridge` to `pair_bench.py` and
supply both matching files in the old build's `--runtime` directory. Current
benchmarks ignore any leftover `banana.nvngx.dll` in that directory.
The four standalone `tests/replay_*.py` fixtures take seven files by default.
Set `BZ_LEGACY_BRIDGE=1` only when providing the eighth file for an old build.

Every run prints its own capture directory. Open index.html in that directory.
Run python tools/river/gallery.py PATH1 PATH2 ... to replace the local gallery
with the chosen capture folders. No files are published.

## Terrain and sky

Run the optional asset installer once after setup. It downloads about 67 MB into
the ignored River cache and verifies each asset against the SHA-256 manifest.
The renderer only reads local files. Auto uses the alpine valley when installed
and the classic scene otherwise. Specify a mode explicitly for benchmarks.

    ./tools/river/alpine.ps1
    python tools/river/river.py valley --terrain classic
    python tools/river/river.py valley --terrain surfaces
    python tools/river/river.py valley --terrain alpine --width 2560
    python tools/river/river.py valley --terrain alpine --dusk --two --model fp8

Classic reproduces the original cones, procedural stone and synthetic clouds.
Surfaces retains classic lighting and changes the forest, rocks, grass and soil.
Alpine adds captured HDR sky radiance, a separate sun, updated shadows and haze.
The needle sprays are seeded cutouts with real depth and shadows. Wet rock
darkening follows height above the river. The light rig bounds the HDR solar
peak and adds a directional key and analytic disc for visible highlights.
These are controlled test scenes. A material swap also changes silhouettes.
For double-pass shots the tool holds the first view for at least 250 frames
to cover the acquisition timeout and fade. The capture checks the lock log.

## Replays

- Set --start N for a specific instant, --count N for a continuous sequence,
  --all for each frame. The simulation clock is 60 Hz. Replay is paced at 30
  frames per second by default to reduce GPU contention. It still uses GPU time.
  --pulse 5 modulates a foreground lamp. --prepare caches a scene without DLSS.
- The first image holds for warmup with zero motion. Later views are consecutive.
  Starting midway with a fresh history can differ from replaying from frame zero.
  Camera motion comes from current depth and the previous clip transform. Water
  is planar with time-varying normals. Specular glints have no independent vectors.
- --streamline supplies camera pose and both clip transforms in addition to the
  per-pixel guides. --ui adds a synthetic scRGB HUD and checks native correction
  and opaque pixels. Compare then uses the displayed buffers before and after NR.
  Frame generation and game-specific RR material tags are outside this fixture.
- --two defaults to second-pass detail only. --light-gain controls broad light.
  --ms is a soft total NR target. With an intermediate target, the tested
  HT and FP8 models compare a frozen warmup view before locking. The
  --fixed-grid option skips the comparison. For paired captures, give both
  runs the same --warmup (200 for one pass or 340 for two). Inspect nr.log
  for NR focus scores, predicted cost, the final grid and live GPU timings.
  The camera rig is deterministic. Neural output may vary slightly across runs.
- The scanned face uses approximate channel-dependent diffuse wrap, spatially
  smoothed normals for diffuse light, a local ear transmission term and the
  normal map for highlights. It has closed eyelids. The generated portrait
  sheet tests open eyes and hair with baked illumination and uniform depth.
  Only the scan has 3D skin shading. No engine SSS buffer is synthesized for NR.
- Color previews use a common fixed SDR curve. Inspect linear PFM pairs for HDR
  measurements, or scRGB raw buffers 1 and 2 with --ui. Preview RGB error
  measures change, not quality. The depth view is logarithmic. In the flow view,
  red and green encode signed motion and blue encodes speed.
- Each cached .riv file contains a 188-byte header (RIV2, dimensions, 44 floats)
  and bottom-up RGBA16F planes for scene light and guides. Guides store
  floor(1024*z), fract(1024*z) and previous minus current pixel displacement.
  Raw frames cost 16 bytes per pixel before capture outputs. Use short sequences.
  Only one replay uses the private INI and log at a time.

## Attribution

Infinite, 3D Head Scan by Lee Perry-Smith, based on www.triplegangers.com,
[CC BY 3.0](https://creativecommons.org/licenses/by/3.0/), downloaded with
its textures and license from the [Three.js r180 sample](https://github.com/mrdoob/three.js/tree/r180/examples/models/gltf/LeePerrySmith).
The scene adds clothing, its own lighting, shading, scale and placement.
The independent still test uses a locally supplied image.

The optional [Poly Haven CC0 assets](https://polyhaven.com/license) are
[Pine Bark](https://polyhaven.com/a/pine_bark),
[Forest Floor](https://polyhaven.com/a/forest_floor),
[Rock Boulder Dry](https://polyhaven.com/a/rock_boulder_dry),
[Rock Face 03](https://polyhaven.com/a/rock_face_03),
[Kloofendal 48d Partly Cloudy](https://polyhaven.com/a/kloofendal_48d_partly_cloudy_puresky)
and [Qwantani Dusk 2](https://polyhaven.com/a/qwantani_dusk_2_puresky).

Run `python tools/river/budget_marks.py` from the repository root to replay
the [budget survey](../../docs/NR_BUDGET.md) against the checked-in measurements.
It checks the marks and size substitutions without loading a model or GPU.
