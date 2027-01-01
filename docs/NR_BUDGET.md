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

The budget selects a fixed size. While the control is off the full-size GPU
median refreshes every 16 valid samples. Enabling the budget freezes that
reference and the slider marks. The estimate reserves 30% for fixed costs at
six megapixels and above, 46% below that. It scales the remainder by pixel area.
Sizes use 8-pixel tiles between half and full dimensions.

Releasing the slider or entering a target chooses a size once. **Locked** shows
that size and the live GPU cost. Actual cost can exceed the target. Sustained
load, clock changes, temporarily missing samples and a verified UI route falling
back to SR/RR no longer resize the model. Turn the budget off to restore full
size and refresh the reference. The INI stores the target in milliseconds, so
a new session, preset, resolution, feature or pass count can select a new size.

## Native UI and Pass 2

The target covers both evaluations together, including UI packing, scene recovery,
detail and light separation, and full-size composition. Both passes use the same
model size. A UI route transition discards pending timestamps and keeps the locked grid.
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
follow the frozen calibration. Their quality ranking may differ in two passes.

Unverified models, unavailable timing hardware, small outputs or a rejected subrect fall back to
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

## River cross-check on the same GPU

The River sweep used classic materials, new surfaces under classic light,
daylight HDR sky and dusk HDR sky with the same camera. Each was mapped to
SDR for a single inference. A fifth condition used the daylight scene in
linear HDR with adaptive exposure, range matching and both pass 2 layers.
Its calibration locked at native size before each sweep. The earlier image
sweep wrote top-down PNG rows to a bottom-up PFM reader. The River test
writes upright input using bottom-up PFM storage.

An isolated build of adfda3a recorded exact dimensions and GPU timestamps.
The 26-stage schedule above gave 520 samples across two presets and two
resolutions. Positive percentages mean lower RGB error than the average of
the two neighbors. The two rightmost columns require beating both neighbors
individually. The ten cases per output share a single scene layout.

| Output | Input | Median RGB error reduction | Lower error than both | Faster than both |
|---|---|---:|---:|---:|
| 1440p | 1704 x 960 | 39.8% | 8/10 | 0/10 |
| 1440p | 1920 x 1080 | -1.6% | 0/10 | 6/10 |
| 1440p | 2048 x 1152 | -1.8% | 0/10 | 10/10 |
| 1440p | 2240 x 1264 | 68.7% | 10/10 | 9/10 |
| 2160p | 2560 x 1440 | -3.0% | 1/10 | 10/10 |
| 2160p | 2880 x 1624 | -0.6% | 1/10 | 1/10 |
| 2160p | 3072 x 1728 | 48.2% | 1/10 | 8/10 |
| 2160p | 3200 x 1800 | 4.2% | 4/10 | 1/10 |

A further 104 daylight samples varied one axis at a time and repeated the
centers. At 1440p and width 1704, heights 952, 960 and 968 produced RGB MAE
of 8.49, 3.29 and 8.52 for FP8, and 7.83, 3.38 and 7.88 for HT (0–255 scale).
At fixed height 960, widths 1696 and 1712 also scored well. At 4K, moving
from 3072 x 1728 to 3080 x 1728 lowered error for both presets. A large
advantage over the neighbor mean can come from a single poor neighbor.
These observations leave the runtime marks unchanged.

## Display verification

Acquisition still needs three qualifying samples with at least 99% agreement
in the uncovered scene. After verification, a small local discrepancy can
retain the route if 98% of the clear samples match, mean absolute channel-peak
error is at most 0.001 and at least 90% of the sampled tiles agree. Recheck
such a frame sooner. Invalid samples and broken output invariants still fail.

A separate 64 by 64 GPU check runs each frame. Clear pixels fade to the
original backbuffer between 0.001 and 0.005 disagreement. The whole frame
fades only as the mismatch rate goes from 2% to 4%. A missing or invalid
mask, insufficient clear samples and gross mismatches still bypass NR.
The same weights protect the pre-FG scene and the display.

For a repeatable stress test, run nrhost with BZ_REAL_SL=1,
BZ_TEST_DISPLAY=hdr10 and BZ_UI_TEST=stripe. Capture frames 80 to 85 of
a stationary scene. A bright untagged rectangle covering 3/256 of the screen
appears every other frame. Compare the lower half of the raw displayed frame
(2) against its unmodified backbuffer (1). The rectangle must stay identical
and the remainder must retain NR on all six frames. BZ_UI_TEST=cut instead
replaces the entire frame at index 39 and must trigger full bypass.
