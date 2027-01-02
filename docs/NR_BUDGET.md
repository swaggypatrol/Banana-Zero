# GPU time budget for Pure NR+

On the Model tab, **NR time budget** switches on an optional GPU time target. Start with
the measured full-size cost. Drag **Target cost** to preview the model dimensions and
release to choose once. Shift bypasses the magnetic marks. Click the number for exact entry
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

## Auto calibrate

With the time budget enabled, **Auto calibrate** defaults on for the tested
310.9.16 HT and CC Small FP8 presets. Pick a view with texture, release the
target and let the comparison finish. The live image stays on the old grid
throughout the search. **Recalibrate** samples the current view at the same
target. A new target cancels a pending decision. Set `NRBudgetAuto=0` for
immediate selection from the fixed curve. A full-size request bypasses the search.
At the estimated minimum, a single pass skips the search. Two passes can still
benefit from trying a faster second model. Blue and gold marks remain offline evidence for specific pairs.

1. Capture one full-size HUD-free proxy with the current HDR encoding, depth
   and optional control mask. Replay with zero motion on separate model
   histories. When using two passes, wait for the layer calibration, then
   reproduce the selected detail and light mix. No probe enters the game's
   exposure, range, UI, frame-generation or presentation paths.
2. Warm up the full-size reference and refine the search around the budget
   with its measured cost. A single pass tests up to seven smaller grids including local
   neighbours, the continuous cost estimate and lower-cost options. Round to
   eight-pixel tiles, screen known bad pairs and remove duplicates.
3. Measure three repetitions after three warm-ups. For costs within 3% of
   the target, collect two more timing samples. Use the median. Time encoding,
   both models when enabled, layer extraction and full-size reconstruction.
   Estimate remaining overhead from the live native pre/post intervals,
   subtracting the replay's native encode cost. Clock and load changes can
   still move the real cost above or below the estimate.
4. Compare 2,304 stratified 4×4 patches in the same output coordinates.
   Keep 10-bit RGB samples on the GPU. Read back only timing and patch
   statistics. The score adds mean absolute RGB error, 0.35 times horizontal
   and vertical luminance-gradient error and 0.5 times excess RGB drift from
   the fifth to the sixth replay relative to the reference. Weight textured
   patches slightly more. Resolution and sharpness alone earn no points.
5. Pick the lowest error within budget. With two passes, a retimed candidate
   up to 3% above the target can replace an in-budget winner only if the score
   improves by more than both 15% and 0.5/255. Prefer lower cost within 0.1/255 of
   the best score. If none fits, report the overrun and use the fastest tested
   candidate. Insufficient detail, unavailable private features, low VRAM and
   invalid measurements fall back to the screened static estimate.

The comparison adds temporary GPU work, at most one replay every two
delivered frames. Creating private histories can cause a short hitch.
Their large allocations retire after 120 idle NR frames. The selected size
can change the picture once when committed. A static reference measures
fidelity to this model on this view. It cannot certify motion stability,
artistic preference or performance on other scenes.

For a repeatable comparison use `tools/river/river.py` with identical shot,
resolution, preset, pass mix and `--warmup`. Run once with `--ms 0`, once
with a positive `--ms` and once at the same target with `--fixed-grid`.
Check that the DLSS-only images match before comparing the full-frame NR
outputs. The log records per-candidate cost and error plus the locked size.

## Native UI and Pass 2

The target covers both evaluations together, including UI packing, scene recovery,
detail and light separation, and full-size composition. A UI route transition discards
pending timestamps and keeps the locked sizes. The controller keeps the selected first
model, pass count, UI route and exposure controls.

On the measured 310.9.16 build, a two-pass search compares at most 14 pairs including
a reference with the selected model at full size twice. It times the first pass separately,
then measures the combined cost on shared grids. It tests moving pixels toward either pass.
With enough local GPU memory, it times the other model on pass 2 and uses the difference
to propose additional pairs. Choosing HT first allows HT → FP8. Choosing CC Small FP8
first allows FP8 → HT. The reference follows the first model in both cases. A match to
that reference measures fidelity to the chosen look, not a general preference for HT.

Only the last step commits the winning model and both input sizes. The menu reports their
actual order. Recalibrate after changing the texture or lighting mix if you want the score
to reflect the new balance. With automatic calibration off, both passes share one model
and a single estimated grid.

With verified Native UI, the model receives area-averaged coverage and display color
on the same grid as the clean scene. A shader recovers the scene in place in the
first model output before running Pass 2. The final composite and metering still
read the original full-resolution UI mask. Opaque HUD pixels retain the original
backbuffer values. The optional pre-FG scene copy also stays at display size.

The second evaluation uses the recovered scene without another UI correction.
For unequal grids, a separate texture holds the resized first result. The extractor
samples that input and the second output at identical coordinates, so an identity
second pass contributes zero even when resampling loses detail. Depth, motion, coverage
and the original scene keep their own coordinate systems. Detail and light gains
apply to the model taps before reconstruction, so zero light gain still selects
detail alone. Changing only pass 2 resets only its history.
The marks use a survey covering both single and double passes. They stay
in place while the budget is locked.

Unverified models, unavailable timing hardware, small outputs or a rejected subrect fall back to
full size. Scaled Native UI also needs FP16 typed UAV loads. A rejected subrect
disables scaling for that UI and pass combination until the feature is rebuilt.

### Two-pass measurements

On an RTX 5090 with 310.9.16, two fixed 3840×2160 River views of the same valley
used daylight and dusk. The table gives median NR GPU time in ms and mean absolute
RGB deviation from full-size HT → HT in 8-bit display-code units. Values within
each cell are daylight / dusk. The second pass contributed texture only.

| First model and width | Second model and width | NR time (ms) | RGB deviation |
|---|---|---:|---:|
| HT 3840 | HT 3840 | 22.19 / 20.74 | 0 / 0 |
| HT 3840 | FP8 3840 | 17.91 / 17.74 | 0.83 / 0.91 |
| FP8 3840 | HT 3840 | 17.50 / 17.66 | 3.27 / 4.13 |
| FP8 3840 | FP8 3840 | 14.61 / 12.50 | 3.50 / 4.35 |
| HT 3840 | FP8 2560 | 13.90 / 12.99 | 1.28 / 1.24 |
| FP8 3840 | HT 2560 | 14.43 / 12.12 | 3.49 / 4.30 |

Comparing each order to **its own full-size result**, shrinking only the second
input to 2560×1440 produced less RGB and gradient error than shrinking only the
first in all eight comparisons. Median reductions were 65% and 47%. The faster
choice varied. With both sliders at 1, a separate dusk check on the two mixed
orders also favored shrinking the second input for fidelity. This small test
does not establish motion quality or the best model for a game.

To reproduce, build an isolated Release `dxgi.dll` with the compiler definition
`BZ_PAIR_BENCH`. Place it alongside the matching `nrhost.exe` and NVIDIA DLLs in a private
runtime directory. Run `python tools/river/pair_bench.py SCENE.riv OUT --runtime RUNTIME`.
The test host forces a specified pair, fixed layer factors and full visibility for
48 frames. It verifies identical DLAA source hashes, collects 23 settled timing
samples per case and compares final frames. Use `--light 1` to add broad shading.
The normal proxy has no test override. The in-game search uses its own frozen
input and patch score, so it can select sizes between these test points.

## What the colored marks measure

**Gold** requires lower RGB mean absolute error and lower luma Laplacian
error against the same full-size NR reference than **each** neighboring
probe. **Blue** requires lower measured GPU time than **each** probe and
at least 0.5% median savings over the faster one in the main sweep. Every
one of the ten cases must pass, plus separate HT and FP8 dusk repeats
with the size order reversed. A tie, missing case or one-sided win fails.
Fidelity takes precedence if both qualify.

The neighbors here are test points at ±1 percentage point of linear
scale, rounded to the nearest 8 pixels on each axis. They can differ
from the next selectable budget tiers. Gains use the better neighbor
for each metric in each case, then the median across the ten cases.
The probes include poor sizes the runtime now avoids.

| Output | NR input | Mark | Main / reversed wins | Median advantage |
|---|---|---|---|---|
| 2560×1440 | 2048×1152 | Blue | 10/10, 2/2 | 0.60% less GPU time |
| 2560×1440 | 2240×1264 | Gold | 10/10, 2/2 | 68.63% lower RGB error and 13.08% lower edge error |
| 3840×2160 | 2560×1440 | Blue | 10/10, 2/2 | 5.06% less GPU time |

The 1440p gold point sits between 2216×1248 and 2264×1272, two unusually
poor probes. The large error reduction says little about the distance
to other good sizes or about subjective realism. 1704×960 at 1440p won
the RGB comparison only 8/10 times. At 4K, 3200×1800 won 4/10 times and
3072×1728 only 1/10. There is no gold point at 4K. Both former 75% speed
marks failed the consistency test. The 1440p speed effect is small enough
to be obscured by clock variation.

These are reference results on an RTX 5090 with 310.9.16.0. Only the
tested build and the exact output and input sizes receive marks.
A mark is hidden and cannot attract the slider if rounding its price
to the displayed precision selects another tier. The frozen time estimate
sets the position. Actual GPU cost still varies.

## Avoiding anomalous inputs

An NR call can succeed and still produce a much larger image error than
nearby sizes. At 1440p, FP8 produced RGB errors of 8.49, 3.29 and 8.52
on a 0–255 scale at width 1704 and heights 952, 960 and 968. HT showed the
same pattern. 1704×960 is retained. This is why the screen keys on an exact
pair and resolved preset and leaves native size alone.

In a separate paired run at 3440×1440, moving the half-size input from
1720×720 to 1712×720 reduced FP8 error from 9.60 to 5.25 and HT error
from 8.80 to 4.08. With HDR and two passes the same move took the errors
from 10.31 to 7.32 and from 11.13 to 6.57. At 1080p the 90% tier uses
1712×960 for FP8. HT keeps 1728×976 because the alternate pair gave
mixed results across outputs.

The offline screen requires paired tests in single-pass SDR and two-pass
HDR, lower RGB error on every comparison, median reduction of at least
20% and at most 2% edge-error regression in any comparison. Candidates
can reduce either axis by at most 16 pixels. A candidate which itself
needs repair is ineligible. Among qualified replacements, prefer broader
test coverage, then better aspect preservation and more pixels. This is
an empirical policy for the measured build. The 312 paired comparisons
yielded 58 rules for 56 input pairs. Two pairs use different replacements
on the two presets. Unseen pairs are unchanged.

**Adjusted** shows when a substitution was made. The estimate, preview,
committed dimensions, UI packing and both passes use the same pair.
Resolution is selected when the target is applied. The controller caches
the actual dimensions until a deliberate change or a required rebuild.
There is no extra evaluation, readback or in-game exploration. A failed
NGX evaluation still has the separate native-size safety fallback.

## Replaying the survey

Run `python tools/river/budget_marks.py` to check the two shipping tables
against the recorded CSV files. The script needs only Python's standard
library. Each row of `budget_probes.csv` holds left, center and right
measurements in increasing size order. The reverse runs executed in
decreasing order. `budget_pairs.csv` holds the paired before/after errors.

River used the same camera with classic assets, new surfaces under classic
light, daylight and dusk lighting. Those four inputs ran as upright SDR
stills with exposure stabilization off. A fifth ran in linear HDR with
adaptive exposure, range matching and both pass 2 layers calibrated at
native size. Each condition ran on both presets. Each sweep used native
references at both ends, 24 frames per stage, a final-frame image and
median GPU time from the last 16 frames. The main sweep contained 520
stages and the single-axis check another 104. Another 1,040 stages covered
1080p, 1440p, 3440×1440 and 4K, including reversed ordering and paired
substitutions. These related stills cannot establish temporal behavior
or a universal performance gain across games.

Static inspection found the HT and CC Small FP8 weight resources and
19 PTX entries in the front-end bundle, including separate full-rectangle
and subrect-capable postprocessing variants. The pre-block computes
thread-block origins in steps of eight. This does not establish a general
16-pixel alignment requirement or identify which kernel produced a given
outlier. The model binary and weights are unchanged.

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
