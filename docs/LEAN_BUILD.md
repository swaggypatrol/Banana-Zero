# Lean x64 build

In a Visual Studio developer prompt, run this command at the repository root.

    msbuild dlssnr.sln /t:Rebuild /m /p:Configuration=Release /p:Platform=x64

Count only dxgi.dll and banana.nvngx.dll in build/Release. Use the same compiler,
Windows SDK and build configuration on both sides. PE alignment and the embedded
Git stamp can move the result by a file-alignment block.

## What stays in the DLLs

- The bridge has no CRT startup or DLL entry point. Its state must remain
  constant-initialized, without TLS or destructors. The rendering DLL uses the Windows
  [Universal CRT](https://learn.microsoft.com/windows-hardware/drivers/develop/using-the-microsoft-c-runtime-with-user-mode-drivers-and-apps)
  with static VC and C++ support. INI keys and numeric reads use the C locale.
- Release retains /O2 for command recording and hooks, with /Os on nr_dx12.cpp
  and ngx_hook.cpp. Overlay, configuration, menu and other support code use /O1.
  Segoe UI and the ProggyClean fallback remain available. The texture, timing and
  calibration state keeps its original in-memory precision.
- Six DXIL programs ship as plain byte arrays. Pure NR+ fixes the output flags
  in NrSetOutput. The shipping build specializes that choice, omits the legacy
  fit pipeline, and keeps gain histograms without the unused grey fit. The HDR
  input fit, exposure histories, masks and range matching remain active.
- shadertest uses the shipping headers for current modes. It also builds separate
  reference shaders in obj/shadertest for legacy comparisons. A new output mode
  must update both the runtime contract and the test dispatcher.

## Verification

For validation, compare export names and ordinals, check imports for redistributable dependencies,
and run dxgitest, ngxtest, modeltest, menutest and shadertest on the new build. Compare the same
nrhost captures with fixed exposure timing and check GPU timestamps separately from startup cost.
When comparing to v1.0.0, the reference builds of nr, nr_stats and nr_fit should
match the original shader blobs. The two production specializations are expected
to differ. Test scaled UI, two-pass reconstruction, sky stability and both model
presets before evaluating frame times. Compare fixed input sizes separately from
auto calibration, which can select different sizes on different timing samples.
