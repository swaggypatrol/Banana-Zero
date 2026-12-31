// Offline-only. Use our own textures and the standard NGX allocator contract.
// --observe-allocations logs geometry only. No game resources are accessed.
namespace Lab
{
std::atomic<unsigned> allocations{};
std::atomic<ID3D12Resource*> work{};
bool capture{};

void Forget()
{
    if (auto* resource = work.exchange(nullptr)) resource->Release();
}
void NVSDK_CONV Allocate(D3D12_RESOURCE_DESC* desc, int state, CD3DX12_HEAP_PROPERTIES* props,
                         ID3D12Resource** out)
{
    if (!out) return;
    *out = nullptr;
    if (!props || !desc || !g.device) return;
    const auto number = ++allocations;
    const auto result = g.device->CreateCommittedResource(reinterpret_cast<D3D12_HEAP_PROPERTIES*>(props),
        D3D12_HEAP_FLAG_NONE, desc, D3D12_RESOURCE_STATES(state), nullptr, IID_PPV_ARGS(out));
    // Only the observed variable-size HT workspace of the fixed lab fixture.
    // Never copy the constant model allocations, uploads or unknown layouts.
    if (capture && number == 3 && SUCCEEDED(result) && desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        desc->Width == 41771008 && state == D3D12_RESOURCE_STATE_COMMON &&
        desc->Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    {
        (*out)->AddRef();
        work.store(*out);
    }
    if (number < 100 || FAILED(result))
        Say("Lab allocation %u dim=%u width=%llu height=%u fmt=%u flags=%u state=%d result=%08X",
            number, unsigned(desc->Dimension), desc->Width, desc->Height, unsigned(desc->Format),
            unsigned(desc->Flags), state, unsigned(result));
}
void NVSDK_CONV Release(IUnknown* p) { if (p) p->Release(); }
void Observe(NVSDK_NGX_Parameter* block)
{
    PFN_NVSDK_NGX_D3D12_ResourceAllocCallback a = &Allocate;
    PFN_NVSDK_NGX_ResourceReleaseCallback r = &Release;
    block->Set(NVSDK_NGX_Parameter_ResourceAllocCallback, reinterpret_cast<void*>(a));
    block->Set(NVSDK_NGX_Parameter_ResourceReleaseCallback, reinterpret_cast<void*>(r));
}

bool Read(const std::wstring& file, std::vector<uint16_t>& data)
{
    FILE* stream{};
    if (_wfopen_s(&stream, file.c_str(), L"rb") || !stream) return false;
    bool ok = fread(data.data(), 2, data.size(), stream) == data.size() && fgetc(stream) == EOF;
    fclose(stream);
    for (auto v : data) if ((v & 0x7c00) == 0x7c00) return false;
    return ok;
}
bool Save(const std::wstring& file, const std::vector<float>& rgb)
{
    std::vector<uint16_t> out(rgb.size());
    for (size_t i = 0; i < rgb.size(); ++i)
    {
        if (!std::isfinite(rgb[i]) || std::abs(rgb[i]) > 65504) return false;
        out[i] = FloatToHalf(rgb[i]);
    }
    FILE* stream{};
    if (_wfopen_s(&stream, file.c_str(), L"wbx") || !stream) return false;
    const bool ok = fwrite(out.data(), 2, out.size(), stream) == out.size();
    return fclose(stream) == 0 && ok;
}

// After Run's fence, the private D3D12 buffer has decayed to COMMON. An
// independent fenced copy is for offline measurements only, never game code.
bool Record(const std::wstring& path)
{
    auto* resource = work.load();
    if (!resource || !capture) return false;
    const UINT64 bytes = resource->GetDesc().Width;
    auto* dst = MakeBuffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!dst) return false;
    g.list->CopyBufferRegion(dst, 0, resource, 0, bytes);
    void* data{};
    bool ok = false;
    if (Submit("lab workspace readback") >= 0 && SUCCEEDED(dst->Map(0, nullptr, &data)))
    {
        FILE* file{};
        if (!_wfopen_s(&file, path.c_str(), L"wbx") && file)
        {
            ok = fwrite(data, 1, size_t(bytes), file) == size_t(bytes);
            if (fclose(file)) ok = false;
        }
        D3D12_RANGE untouched{};
        dst->Unmap(0, &untouched);
    }
    dst->Release();
    return ok;
}

#include "semantic_gpu.inl"

// Same input, independently reset sequences. These are output responses, never
// treated as exact attention maps or hidden activations. All inputs are local.
bool Sweep(const Model& model, void* handle, NVSDK_NGX_Parameter* block, const Inputs& in,
           const std::wstring& dir, bool gpuReadout)
{
    SemanticGpu gpu;
    if (gpuReadout && !gpu.Init(dir))
    {
        Say("Lab readout: incompatible feature buffer, readout or GPU");
        return false;
    }
    const unsigned w = in.width, h = in.height;
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    std::vector<uint16_t> pixels(size_t(w)*h*4);
    std::vector<float> rgb;
    unsigned n = 0;
    for (; n < 512; ++n)
    {
        // Offline verification can share the desktop with a running game.
        // Yield between independent input sequences, outside the GPU timer.
        if (gpuReadout) Sleep(250);
        const std::wstring base = dir + L"\\" + std::to_wstring(n);
        if (!FileExists(base + L".rgba16")) break;
        if (!Read(base + L".rgba16", pixels) ||
            !UploadNow(in.colour, pixels.data(), w*8, h, read, read)) return false;
        Tunables t{};
        t.autoMask = 1;
        t.skin = 1.0f;
        auto run = [&](const wchar_t* suffix) {
            return Run(model, handle, block, in, &t, 6, &rgb) && rgb.size() == size_t(w)*h*3 &&
                   Save(base + suffix + L".rgb16", rgb);
        };
        SetMask(block, nullptr, 0, 0);
        if (!run(L".nr")) return false;
        if (gpuReadout)
        {
            // The scratch buffer is in COMMON after the preceding fenced Run.
            // No intermediate activations go to the CPU on this path.
            gpu.Dispatch();
            SetMask(block, gpu.mask.Get(), w, h);
            const bool ok = run(L".masked");
            SetMask(block, nullptr, 0, 0);
            if (!ok || !gpu.Collect(n) || !ReadRgb(gpu.mask.Get(), read, w, h, &rgb) ||
                !Save(base+L".mask.rgb16", rgb)) return false;
            continue;
        }
        if (capture && !Record(base + L".work")) return false;
        if (!n && (!run(L".repeat") || (capture && !Record(base + L".repeat.work")))) return false;
        if (FileExists(base + L".mask16"))
        {
            if (!Read(base + L".mask16", pixels)) return false;
            auto* mask = MakeFilled(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, pixels.data(), w*8);
            if (!mask) return false;
            SetMask(block, mask, w, h);
            const bool ok = run(L".masked");
            SetMask(block, nullptr, 0, 0);
            mask->Release();
            if (!ok) return false;
        }
        else
        {
            t.skin = 0;
            if (!run(L".skin0")) return false;
            t.skin = 1;
            t.localStructure = 0;
            if (!run(L".structure0")) return false;
            t.localStructure = 1;
            t.localTone = 0;
            if (!run(L".tone0")) return false;
            t.localTone = 1;
            t.autoMask = 0;
            if (!run(L".manual")) return false;
        }
        Say("Lab sequence %u delivered", n);
    }
    Say("Lab complete: %u static inputs, independent six-frame histories", n);
    return n && n < 512;
}
}
