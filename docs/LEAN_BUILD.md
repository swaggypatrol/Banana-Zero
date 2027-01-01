# Lean x64 build

In a Visual Studio developer prompt, run this command at the repository root.

    msbuild dlssnr.sln /t:Rebuild /m /p:Configuration=Release /p:Platform=x64

The matching DLLs go to build/Release. All seven DXIL blobs remain uncompressed.
Compare the original .cso files byte for byte with the data embedded in both versions of dxgi.dll.

Release keeps the VC runtime and C++ library static and uses the Windows 10+ Universal CRT
[link configuration](https://learn.microsoft.com/windows-hardware/drivers/develop/using-the-microsoft-c-runtime-with-user-mode-drivers-and-apps).
INI keys and numeric reads use an explicit C locale. Dear ImGui, settings and menu translation units
optimize for size. Frame processing retains speed optimization. The bridge has no CRT startup or DLL
entry point. Keep its state constant-initialized, with no TLS or destructors.

For validation, compare export names and ordinals, check imports for redistributable dependencies,
and run dxgitest, ngxtest, modeltest, menutest and shadertest on the new build. Compare the same
nrhost captures with fixed exposure timing and check GPU timestamps separately from startup cost.
The size comparison counts dxgi.dll and banana.nvngx.dll only.
