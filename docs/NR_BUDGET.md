# GPU time budget for Pure NR+

On the Model tab, **NR time budget** switches on an optional GPU time target. Start with
the measured full-size cost. Drag **Target cost** to preview the model dimensions and
release to apply. Shift bypasses the magnetic marks. Click the number for exact entry
or right-click to return to native resolution. The INI key is `NRBudgetMs` (0 by default).
An old `ModelScale` setting is preserved and ignored.

## What the target buys

The controller uses the existing GPU timestamps from NR encode through composite.
These times exclude game rendering, the original DLSS SR/RR, frame generation and work
outside that interval. They do not predict display FPS. For example, if a game takes
8.33 ms per real frame and all 3 ms of NR are additional GPU work on the critical path,
the estimate is 1000 / (8.33 + 3), about 88 FPS. CPU limits and overlap change that result.

The game keeps its original output size. A smaller NR input uses an area-weighted proxy
after decoding display HDR. The composite reconstructs the difference between model and
proxy over the full-size input. Four bilinear weights are attenuated across color edges.
The estimator reads the matching model subrect while retaining full-frame depth and motion
coordinates for exposure stabilization. Match game range uses the same reconstruction as
the final output. A new size clears model history. Expect some transient change on a switch.

The controller uses a 16-sample median and learns the fixed part of the GPU cost from
different input areas. Sizes use 8-pixel tiles between half and full dimensions. A new
size gets six windows to settle. Three windows over 107% of target can lower it. Six
windows below 89% can raise it if a larger tier fits with headroom. Manual changes
and turning the control off bypass this automatic cooldown. Budget is a soft target.

## Native UI and Pass 2

The target covers both evaluations together, including UI packing, scene recovery,
detail and light separation, and full-size composition. Both passes use the same
model size. Changing the UI route or pass count starts a new full-size calibration.
The controller keeps the selected preset, pass count, UI route and exposure controls.

With verified Native UI, the model receives area-averaged coverage and display color
on the same grid as the clean scene. A shader recovers the scene in place in the
first model output before running Pass 2. The final composite and metering still
read the original full-resolution UI mask. Opaque HUD pixels retain the original
backbuffer values. The optional pre-FG scene copy also stays at display size.

The second evaluation uses the recovered scene without another UI correction.
Detail and light gains apply to the model taps before reconstruction, so zero
light gain still selects detail alone. A size change resets both histories.
The magnetic marks come from the single-pass reference below. Their time positions
adapt to the current route and cost. Their quality ranking may differ in two passes.

Unverified models, missing timing, small outputs or a rejected subrect fall back to
full size. Scaled Native UI also needs FP16 typed UAV loads. A rejected subrect
disables scaling for that UI and pass combination until the feature is rebuilt.

## How the marks were chosen

Local screening on an RTX 5090 with 310.9.16.0 tested HT and CC Small FP8 on two
different game stills at each output size. Each run replayed the same SDR frame through
DLAA and single-pass NR with exposure stabilization off. The sweep used a full-size
reference at each end and 8 triplets of candidate sizes, for 26 stages per run and 208
samples total. Each stage lasted 24 NR frames. GPU time is the median of its last 16.
Each center was compared with the arithmetic mean of the two neighbors at ±1 percentage
point of linear scale, after rounding to 8-pixel tiles.

| Output | Model input | Mark | Result across the four image and model pairs |
|---|---|---|---|
| 2560×1440 | 1704×960 | Gold | 22.5–56.3% lower RGB error relative to the full-size NR reference |
| 3840×2160 | 3200×1800 | Gold | 3.1–7.8% lower RGB error by the same measure |
| 2560×1440 | 1920×1080 | Blue | 1.6–16.0% less measured GPU time |
| 3840×2160 | 2880×1624 | Blue | 0.7–6.3% less measured GPU time |

Gold describes similarity to the full-size NR result. It does not measure perceived
realism. A center can beat the neighbor mean without beating each neighbor. Blue
describes a local cost dip. Timings vary with GPU clocks and load. This small sample
does not establish universal optimal ratios, temporal stability or a causal mechanism.
Only these exact output dimensions and model build get marks. Their positions use local
cost estimates. A mark is hidden if a larger tier already fits at that cost. Other
supported sizes still use the controller without speculative marks.
