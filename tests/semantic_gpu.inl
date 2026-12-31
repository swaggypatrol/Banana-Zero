// Included in Lab in the standalone test only. The hot path below stays on
// the direct queue from HT's resource to its next model evaluation. Offline
// timestamps and mask readbacks are collected separately after a fence.
struct SemanticGpu
{
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> timer;
    Resource head, scratch, mask, timestamps;
    UINT64 frequency{};

    bool Init(const std::wstring& dir)
    {
        if (!work.load() || !capture) return false;
        std::vector<float> entries(8 + 864*8 + 256);
        const size_t bytes = entries.size()*sizeof(float);
        FILE* f{};
        if (_wfopen_s(&f, (dir+L"\\readout.f32").c_str(), L"rb") || !f) return false;
        bool ok = fread(entries.data(), 1, bytes, f)==bytes && fgetc(f)==EOF;
        fclose(f);
        if (!ok) return false;
        for (auto x : entries) if (!std::isfinite(x)) return false;
        head.Attach(MakeBuffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ));
        void* mapped{};
        if (!head || FAILED(head->Map(0, nullptr, &mapped))) return false;
        memcpy(mapped, entries.data(), bytes);
        head->Unmap(0, nullptr);

        D3D12_ROOT_PARAMETER params[5]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 1;
        params[1].ParameterType = params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor.ShaderRegister = 1;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0};
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable = {1, &range};
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 5;
        rs.pParameters = params;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
            FAILED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&root)))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {semantic_readout_cso, sizeof semantic_readout_cso};
        if (FAILED(g.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)))) return false;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = UINT64(128)*72*(3*288+1)*sizeof(float);
        d.Height = d.SampleDesc.Count = 1;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&scratch)))) return false;
        mask.Attach(MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, 1024, 576,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = 1;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (!mask || FAILED(g.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views)))) return false;
        g.device->CreateUnorderedAccessView(mask.Get(), nullptr, nullptr, views->GetCPUDescriptorHandleForHeapStart());
        D3D12_QUERY_HEAP_DESC q{};
        q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        q.Count = 2;
        timestamps.Attach(MakeBuffer(D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST));
        return timestamps && SUCCEEDED(g.device->CreateQueryHeap(&q, IID_PPV_ARGS(&timer))) &&
               SUCCEEDED(g.queue->GetTimestampFrequency(&frequency)) && frequency;
    }

    void Dispatch()
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        auto* list = g.list;
        list->EndQuery(timer.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        Barrier(mask.Get(), read, write);
        ID3D12DescriptorHeap* heaps[] = {views.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootShaderResourceView(1, work.load()->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(2, head->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, scratch->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(4, views->GetGPUDescriptorHandleForHeapStart());
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = scratch.Get();
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            list->SetComputeRoot32BitConstant(0, pass, 0);
            list->Dispatch(128, 72, 1);
            if (pass < 3) list->ResourceBarrier(1, &b);
        }
        Barrier(mask.Get(), write, read);
        list->EndQuery(timer.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(timer.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, timestamps.Get(), 0);
    }

    bool Collect(unsigned index)
    {
        void* mapped{};
        if (FAILED(timestamps->Map(0, nullptr, &mapped))) return false;
        UINT64 ts[2]{};
        memcpy(ts, mapped, sizeof ts);
        const D3D12_RANGE untouched{};
        timestamps->Unmap(0, &untouched);
        if (ts[1] <= ts[0]) return false;
        Say("Lab GPU %u readout_ms=%.6f", index, double(ts[1]-ts[0])*1000.0/double(frequency));
        return true;
    }
};
