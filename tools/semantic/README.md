# HT semantic readout lab

This is a standalone D3D12 experiment in `nrprobe`. It uses the probe's own NGX parameter blocks, textures and allocation callbacks. No game integration, driver interception or change to the NVIDIA model is involved. Keep screenshots, raw arrays, teachers and derived weights under ignored `build/` directories. The viewer is local and does not send data anywhere.

## What is measured

* The fixture is HT preset 1 on 310.9.16.0 at **1024 × 576**. The observed third allocation is a 41,771,008-byte COMMON UAV buffer that changes size with the input. Only this specific scratch signature is selected. `--observe-allocations` by itself logs geometry. Treat the layout as an empirical hypothesis specific to this build and driver.
* `layout.py` requires bitwise reset repeatability of frame zero and its workspace. It checks the response of nine regions to 16- and 32-pixel translations along both axes. Each aligned interior MAE must be below 65% of the unaligned MAE and nonzero. This demonstrates spatial correspondence. It does not identify named network layers, attention maps or their precise numerical representation.
* The [SegFormer-B0 ADE20K teacher](https://huggingface.co/nvidia/segformer-b0-finetuned-ade-512-512) supplies five soft groups at three sizes and two orientations. The readout uses 288 pooled channels at 128 × 72 and their 3 × 3 and 9 × 9 means. The linear 864 → 5 map has 4,325 parameters. Rank 2 adds 1,738 trainable parameters **only to this fitted, frozen map**. HT remains fixed. There is no backward pass through NR.
* Each composition and its variants are excluded together. Training normalization uses only the retained groups. `baseline.py` compares a 4,331-parameter nonlinear readout of RGB input and NR output statistics with the same spatial context. `--domains` tests a harder split by game on CPU. mIoU uses five top-class labels aggregated over the held-out cells and counts absent classes as zero. These are teacher-agreement scores. They cannot establish perceptual quality or ground truth.
* `control.py` runs six independent conditions per input using held-out estimates and `UseAutoMask=1`, `MaskBlendMode=1`. Only B changes, by up to 0.24, according to predicted vegetation and ground confidence. Drift of the neutral mask must be below 0.01 in 8-bit units. The matched nonlinear baseline is evaluated on labels and masks only. The rendered RGB comparison uses the separate linear RGB baseline.
* `export.py` packs the all-scenes fit into 28,704 bytes for shader parity. Four compute dispatches read that same type of GPU workspace and generate a mask for a subsequent evaluation. The GPU test checks parity against CPU code, unchanged baseline RGB, and a nonzero response to control. The timestamps cover the readout and mask only. The probe fences and reads results for validation. Same-frame steering still requires another NR pass. No temporal reuse has been tested.

## Reproduction

Use an isolated directory per run. The binary probe refuses to overwrite its outputs. Build the usual x64 Release bridge first, then build `tests/nrprobe.vcxproj` using MSBuild with Windows SDK 10.0.26100 and Python on PATH. Use a trusted local copy of the specified model. A different DLL, preset, device or driver needs fresh calibration. A successful allocation-size check alone is insufficient.

The tested local environment used Python 3.12, torch 2.9.1+cu128, transformers 4.57.3, safetensors 0.8.0, numpy 2.2.6 and Pillow 13.0.0. The teacher directory has the local config and safetensors from revision `489d5cd81a0b59fab9b7ea758d3548ebe99677da`. The observed SHA-256 of `model.safetensors` was `6ae39addd01de6b1b8bde2cf677d43a5cd733424b8d186de3f95d1c51fee23f9`. Observe the teacher's license terms. The lab uses local files only.

From the repository root select a fresh run path, an activated Python environment and a local model. Supply `frames.tsv` as one UTF-8 group name, a tab, and a local image path per line, without a header. Use at least three groups and at most 85 images for the six-condition replay. Paths are relative to the working directory or absolute. Use 16:9 SDR images. Supply `domains.json` mapping every group to its game, for example `{"forest":"Game A","lake":"Game A","indoor":"Game B","street":"Game B"}`. Use at least two games for transfer validation. Keep similar views together.

```powershell
# PowerShell 7.3+ with an active lab venv
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$lab = 'build\nr-lab'
$probe = 'build\Release\nrprobe.exe'
$model = $env:BZ_LAB_MODEL
$opts = @('--model', $model, '--size', '1024x576', '--preset', '1', '--evaluates', '2')
$src = 'tools\semantic'

python "$src\layout.py" "$lab\cal"
& $probe @opts --lab-workspace --lab-dir "$lab\cal"
python "$src\prepare.py" "$lab\frames.tsv" "$lab\teacher" "$lab\scenes"
& $probe @opts --lab-workspace --lab-dir "$lab\scenes"
python "$src\layout.py" "$lab\cal" "$lab\scenes"
python "$src\distill.py" "$lab\scenes" "$lab\heads"
python "$src\baseline.py" "$lab\scenes" "$lab\heads"
python "$src\baseline.py" "$lab\scenes" "$lab\heads" --domains "$lab\domains.json"

python "$src\control.py" "$lab\scenes" "$lab\heads" "$lab\feedback"
& $probe @opts --mask-blend 1 --lab-dir "$lab\feedback"
python "$src\control.py" "$lab\scenes" "$lab\heads" "$lab\feedback" --score
python "$src\export.py" "$lab\scenes" "$lab\heads" "$lab\gpu2"
& $probe @opts --mask-blend 1 --lab-readout --lab-dir "$lab\gpu2" > "$lab\gpu2-probe.txt"
python "$src\export.py" "$lab\scenes" "$lab\heads" "$lab\gpu2" --verify
python "$src\report.py" "$lab"
```

Open `report.html` beside `report-media/`. Generalization scores come from the held-out predictions. `heads/readout.safetensors` and `gpu2/readout.f32` contain the all-scenes calibration fit, which is useful only for shader tests. The optional `export.py --rank2` merges the low-rank update for a separate fresh GPU run.

## Initial evidence and limits

In the initial 14-capture run (six compositions, two games), matched RGB, HT and HT plus rank 2 scored 44.75%, 50.21% and 50.03% mIoU. Spatially shuffling by a fixed translation reduced the HT score to 10.27%. Holding out the entire game gave just 6.96% pooled HT mIoU. The outdoor captures were concentrated around one location in The Witcher 3. PRAGMATA contributed an interior and a title screen. Some images already had NR or UI processing. This sample is strongly confounded by content.

Static inputs used constant depth 0.5, zero motion and six evaluations per independent sequence with a reset on the first evaluation only. No dynamic gameplay, HDR, 4K, CC Small FP8 or in-game performance was measured. The next useful test needs varied, disjoint gameplay sequences from several locations per game, similar categories in training and test games, and explicit checks for temporal errors and out-of-mask changes.
