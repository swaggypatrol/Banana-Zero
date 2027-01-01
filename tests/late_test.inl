// Standalone GPU fixture: genuine SR, a test display transform, optional NR, then opaque and translucent HUD.
// The isolated SL transport uses the public SDK structs. Never distribute its stub with a game.
struct TestToken : sl::FrameToken
{
    unsigned value{};
    operator uint32_t() const override { return value; }
};
struct LateTest
{
    bool active{};
    unsigned w{}, h{}, bpp{};
    std::string mode;
    std::string coverage;
    std::string lens;
    ID3D12Resource* fields[2]{};
    Staging lensData[2]{};
    ID3D12Resource* mask{};
    D3D12_CPU_DESCRIPTOR_HANDLE maskView{};
    ID3D12Resource* secondary{};
    D3D12_CPU_DESCRIPTOR_HANDLE secondaryView{};
    TestToken token;
    sl::ViewportHandle vp{3u};
    PFun_slEvaluateFeature* eval{};
    PFun_slSetTagForFrame* tag{};
    using Old = sl::Result(*)(const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, void*);
    Old old{};
    IDXGISwapChain3* flip{};
    ID3D12Resource* screen{};
    ID3D12Resource* duplicate{};
    ID3D12Resource* original{};
    ID3D12RootSignature* root{};
    ID3D12PipelineState* draw{};
    ID3D12PipelineState* ui{};
    ID3D12DescriptorHeap* rtv{};
    ID3D12DescriptorHeap* srv{};
    Staging images[3];
    Staging pqReplay{};
    static inline EvaluateFeature real{};
    static inline NVSDK_NGX_Handle* handle{};
    static inline NVSDK_NGX_Parameter* params{};
    static inline NVSDK_NGX_Result value{};
    static void callback() { value = real(g.list, handle, params, nullptr); }

    bool init(const std::wstring& folder, unsigned width, unsigned height, ID3D12Resource* sr)
    {
        char kind[96]{};
        if (!GetEnvironmentVariableA("BZ_TEST_DISPLAY", kind, sizeof kind)) return true;
        mode = kind;
        if(GetEnvironmentVariableA("BZ_UI_TEST",kind,sizeof kind))coverage=kind;
        active = true;
        if (sdk.enabled)
            tag=sdk.tag;
        else
        {
            const auto mod = LoadLibraryW((folder + L"\\sl.common.dll").c_str());
            const auto install = Proc<void(*)(void(*)())>(mod, "FixtureRun");
            const auto lookup = Proc<void*(*)(const char*)>(mod,"slGetPluginFunction");
            if (!lookup) return false;
            eval = reinterpret_cast<PFun_slEvaluateFeature*>(lookup("slEvaluateFeature"));
            tag = reinterpret_cast<PFun_slSetTagForFrame*>(lookup("slSetTagForFrame"));
            old = reinterpret_cast<Old>(lookup("slSetTag"));
            if (!mod || !install || !eval || !tag || !old) return false;
            install(&callback);
        }
        w = width; h = height; original = sr;
        if (GetEnvironmentVariableA("BZ_TEST_LENS", kind, sizeof kind))
        {
            lens = kind;
            const unsigned fw = w / 2, fh = h / (lens == "invalid" ? 4 : 2);
            for (unsigned i = 0; i < 2; ++i)
            {
                fields[i] = MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT, fw, fh, D3D12_RESOURCE_FLAG_NONE,
                                        D3D12_RESOURCE_STATE_COPY_DEST);
                auto& staging = lensData[i];
                if (!fields[i] || !MakeStaging(fields[i], D3D12_HEAP_TYPE_UPLOAD, &staging)) return false;
                uint8_t* data{};
                if (FAILED(staging.buffer->Map(0, nullptr, reinterpret_cast<void**>(&data)))) return false;
                for (unsigned y = 0; y < fh; ++y)
                {
                    uint16_t* row = reinterpret_cast<uint16_t*>(data + staging.footprint.Offset +
                        size_t(y) * staging.footprint.Footprint.RowPitch);
                    const float xShift = i ? 0.012f * std::sin(6.2831853f * (float(y) + 0.5f) / float(fh)) : 0;
                    for (unsigned x = 0; x < fw; ++x)
                    {
                        row[4*x] = FloatToHalf(xShift);
                        row[4*x+2] = FloatToHalf(-xShift);
                        row[4*x+1] = row[4*x+3] = 0;
                    }
                }
                staging.buffer->Unmap(0, nullptr);
                CopyBetween(fields[i], staging, true);
                Barrier(fields[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        const auto fmt = mode == "scrgb" ? DXGI_FORMAT_R16G16B16A16_FLOAT :
                         mode == "sdr" ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM;
        bpp = mode == "scrgb" ? 8u : 4u;
        if (sdk.enabled)
        {
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width=w; d.Height=h; d.Format=fmt; d.BufferCount=2;
            d.SampleDesc.Count=1; d.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            d.Scaling=DXGI_SCALING_STRETCH;
            d.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
            IDXGISwapChain1* first{};
            IDXGISwapChain3* chain{};
            if (FAILED(g.factory->CreateSwapChainForComposition(g.queue,&d,nullptr,&first))) return false;
            {
                auto upgrade=Proc<PFun_slUpgradeInterface*>(sdk.interposer,"slUpgradeInterface");
                if (!upgrade || !sdk.check("swap chain integration",upgrade(reinterpret_cast<void**>(&first)))) return false;
            }
            if (FAILED(first->QueryInterface(IID_PPV_ARGS(&chain)))) return false;
            flip=chain;
            if (mode=="copy" || mode=="stable" || !coverage.empty())
            {
                duplicate = MakeTexture(fmt,w,h,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
                if (!duplicate) return false;
            }
            const auto space=mode=="scrgb"?DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
                             mode=="sdr"?DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            HRESULT hr=mode=="undeclared"?S_OK:chain->SetColorSpace1(mode=="sdr10"?
                DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:space);
            Say("DXGI swapchain %ux%u format %d, SetColorSpace1(%u) -> 0x%08x",w,h,int(fmt),unsigned(space),unsigned(hr));
            if (FAILED(hr) || FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(),IID_PPV_ARGS(&screen)))) return false;
            Barrier(screen,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        else
            screen = MakeTexture(fmt, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!screen) return false;
        // Optional exact HDR10 replay of a local display image. The SR frame
        // and synthetic guides are still evaluated, only the display scene
        // is replaced. No frame data belongs in the repository.
        if (GetEnvironmentVariableA("BZ_TEST_PQ_REPLAY",kind,sizeof kind))
        {
            if (mode!="hdr10" || !MakeStaging(screen,D3D12_HEAP_TYPE_UPLOAD,&pqReplay)) return false;
            FILE* f{};
            if (_wfopen_s(&f,(folder+L"\\scene.pq10").c_str(),L"rb")) return false;
            uint8_t* data{};
            const auto layout=pqReplay.footprint;
            bool ok=SUCCEEDED(pqReplay.buffer->Map(0,nullptr,reinterpret_cast<void**>(&data)));
            for (unsigned y=0;ok && y<h;++y)
                ok=fread(data+layout.Offset+size_t(y)*layout.Footprint.RowPitch,4,w,f)==w;
            if (data) pqReplay.buffer->Unmap(0,nullptr);
            ok=ok && fgetc(f)==EOF && !ferror(f);
            fclose(f);
            if (!ok) return false;
        }
        for (auto& staging : images) if (!MakeStaging(screen, D3D12_HEAP_TYPE_READBACK, &staging)) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 3; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv)))) return false;
        if(!coverage.empty())
        {
            const auto mf=coverage=="rgba" ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8_UNORM;
            mask=MakeTexture(mf,w,h,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
            if(!mask || !duplicate || !flip)return false;
            maskView=rtv->GetCPUDescriptorHandleForHeapStart();
            maskView.ptr+=g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            g.device->CreateRenderTargetView(mask,nullptr,maskView);
            if(coverage=="both" || coverage=="both2")
            {
                secondary=MakeTexture(DXGI_FORMAT_R8G8B8A8_UNORM,w,h,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
                if(!secondary)return false;
                secondaryView=maskView;
                secondaryView.ptr+=g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                g.device->CreateRenderTargetView(secondary,nullptr,secondaryView);
            }
        }
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv)))) return false;
        g.device->CreateRenderTargetView(screen,nullptr,rtv->GetCPUDescriptorHandleForHeapStart());
        g.device->CreateShaderResourceView(original,nullptr,srv->GetCPUDescriptorHandleForHeapStart());
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER table{};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {1,&range};
        D3D12_ROOT_SIGNATURE_DESC rs{1,&table,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ID3DBlob* blob{};
        if (FAILED(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr))) return false;
        if (FAILED(g.device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)))) return false;
        blob->Release();
        const char* source = R"(
Texture2D<float4> color:register(t0);
float4 vs(uint n:SV_VertexID):SV_Position {return float4(n==1?3:-1,n==2?3:-1,0,1);}
float4 scene(float4 p:SV_Position):SV_Target {
    float3 rgb = max(color.Load(int3(p.xy,0)).rgb,0);
    float3 mapped = rgb * 2.75 / (1 + rgb/5.0);
    if (p.y < 32) mapped = p.x < 128 ? 12.5 : p.x < 256 ? 7.5 : p.x < 384 ? 2.5375 : 0;
    // Textured display colours outside 709 with legal BT.2020 primaries.
    if (DISPLAY!=3 && p.y<32 && p.x>=704 && p.x<1216)
        mapped=(p.x<960?float3(1.1,-.055,.07):float3(-.17,1.02,.05)) *
               (.79+.12*sin(.39*p.x)+.09*cos(.64*p.y));
#if DISPLAY == 1
    float3 v = mul(float3x3(.627404,.329283,.043313,.069097,.919540,.011363,.016391,.088013,.895596),mapped);
    if (p.y < 32 && p.x >= 512 && p.x < 640) v = float3(.01,2.4,.02);
    float3 t = pow(v/125.0,2610.0/16384.0);
    mapped = pow((3424.0/4096.0+2413.0/128.0*t)/(1+2392.0/128.0*t),2523.0/32.0);
#elif DISPLAY == 2
    if (p.y < 32 && p.x >= 512 && p.x < 640) mapped = float3(-.4,2.4,.02);
#else
    mapped = pow(saturate(mapped/2.5375),1.0/2.2);
#endif
    return float4(mapped,1.0/3.0);
}
float4 hud(float4 p:SV_Position):SV_Target {return float4(0.25,0.5,0.75,p.x<128?1:0.5);}
)";
        D3D_SHADER_MACRO defs[2]={{"DISPLAY",mode=="scrgb"?"2":mode=="sdr"?"3":"1"},{}};
        auto compile = [&](const char* entry, const char* profile, D3D12_SHADER_BYTECODE& out){
            ID3DBlob *shader{}, *errors{};
            if (FAILED(D3DCompile(source,strlen(source),nullptr,defs,nullptr,entry,profile,0,0,&shader,&errors)))
            {
                if (errors) Say("%s",static_cast<char*>(errors->GetBufferPointer()));
                return false;
            }
            out = {shader->GetBufferPointer(),shader->GetBufferSize()};
            return true;
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
        p.pRootSignature = root;
        p.SampleMask = UINT_MAX;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.SampleDesc.Count=1; p.NumRenderTargets=1; p.RTVFormats[0]=fmt;
        auto& rt=p.BlendState.RenderTarget[0];
        rt.RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
        if (!compile("vs","vs_5_0",p.VS) || !compile("scene","ps_5_0",p.PS) ||
            FAILED(g.device->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&draw)))) return false;
        rt.BlendEnable=TRUE;
        rt.SrcBlend=D3D12_BLEND_SRC_ALPHA; rt.DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
        rt.SrcBlendAlpha=D3D12_BLEND_ONE; rt.DestBlendAlpha=D3D12_BLEND_ZERO;
        rt.BlendOp=rt.BlendOpAlpha=D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask=7;
        return compile("hud","ps_5_0",p.PS) && SUCCEEDED(g.device->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&ui)));
    }

    NVSDK_NGX_Result sr(unsigned n, EvaluateFeature fn, NVSDK_NGX_Handle* id, NVSDK_NGX_Parameter* p)
    {
        real=fn;handle=id;params=p; token.value=n;
        const sl::BaseStructure* inputs[] = {&vp};
        eval(sl::kFeatureDLSS, token, inputs, 1, g.list);
        return value;
    }
    void render(unsigned n, bool capture)
    {
        constexpr auto rt=D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (flip && n)
        {
            screen->Release();
            screen=nullptr;
            if (mode=="change" && n==22 && FAILED(flip->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)))
                { sdk.failed=true; return; }
            if (FAILED(flip->GetBuffer(flip->GetCurrentBackBufferIndex(),IID_PPV_ARGS(&screen)))) { sdk.failed=true;return; }
            g.device->CreateRenderTargetView(screen,nullptr,rtv->GetCPUDescriptorHandleForHeapStart());
            Barrier(screen,D3D12_RESOURCE_STATE_PRESENT,rt);
        }
        auto snapshot=[&](int i) {
            if(!capture) return;
            Barrier(screen,rt,D3D12_RESOURCE_STATE_COPY_SOURCE);
            CopyBetween(screen,images[i],false);
            Barrier(screen,D3D12_RESOURCE_STATE_COPY_SOURCE,rt);
        };
        Barrier(original,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        auto r=rtv->GetCPUDescriptorHandleForHeapStart();
        g.list->OMSetRenderTargets(1,&r,FALSE,nullptr);
        D3D12_VIEWPORT view{0,0,float(w),float(h),0,1};
        D3D12_RECT rect{0,0,LONG(w),LONG(h)};
        g.list->RSSetViewports(1,&view);
        g.list->RSSetScissorRects(1,&rect);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.list->SetGraphicsRootSignature(root);
        g.list->SetDescriptorHeaps(1,&srv);
        g.list->SetGraphicsRootDescriptorTable(0,srv->GetGPUDescriptorHandleForHeapStart());
        g.list->SetPipelineState(draw);
        g.list->DrawInstanced(3,1,0,0);
        if (pqReplay.buffer)
        {
            Barrier(screen,rt,D3D12_RESOURCE_STATE_COPY_DEST);
            CopyBetween(screen,pqReplay,true);
            Barrier(screen,D3D12_RESOURCE_STATE_COPY_DEST,rt);
        }
        snapshot(0);
        if (duplicate)
        {
            Barrier(screen,rt,D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(duplicate,rt,D3D12_RESOURCE_STATE_COPY_DEST);
            g.list->CopyResource(duplicate,screen);
            Barrier(duplicate,D3D12_RESOURCE_STATE_COPY_DEST,rt);
            Barrier(screen,D3D12_RESOURCE_STATE_COPY_SOURCE,rt);
        }
        // Switch real SL tag topology in flight while keeping the same SR
        // feature, display chain, viewport, scene and UI pixels.
        const bool directOnly=(coverage=="upgrade" && n<34) || (coverage=="demote" && n>=34);
        const bool useMask=mask && !directOnly;
        sl::Resource live(sl::ResourceType::eTex2d,duplicate && !directOnly ? duplicate : screen,rt);
        sl::Resource distortion(sl::ResourceType::eTex2d,fields[lens == "dynamic" ? (n & 1u) : 0u],
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        sl::Extent extent{0,0,w,h};
        sl::Extent lensExtent{0,0,w/2,h/(lens == "invalid" ? 4u : 2u)};
        sl::ResourceTag batch[]={{&live,sl::kBufferTypeHUDLessColor,sl::eOnlyValidNow,&extent},
                                  {&live,sl::kBufferTypeBackbuffer,sl::eOnlyValidNow,&extent},
                                  {&distortion,sl::kBufferTypeBidirectionalDistortionField,sl::eOnlyValidNow,&lensExtent}};
        const bool negative = mode=="gaps" && (n >= 16 && n < 24);
        if (negative && n==17) token.value--;
        if (negative && n==18) batch[0].lifecycle=sl::eValidUntilPresent;
        if (negative && n==19) batch[0].extent.width=w-1;
        if (negative && n==20) batch[1].type=sl::kBufferTypeUIAlpha;
        if (negative && n==21) batch[1].type=sl::kBufferTypeBidirectionalDistortionField;
        if (negative && n==22) live.state=UINT_MAX;
        if (sdk.enabled)
        {
            if(useMask)
            {
                const FLOAT clear[]={0,0,0,0},full[]={1,1,1,1},half[]={.5f,.5f,.5f,.5f};
                const D3D12_RECT opaque={0,64,128,128},semi={128,64,256,128};
                g.list->ClearRenderTargetView(maskView,coverage=="opaque"?full:clear,0,nullptr);
                g.list->ClearRenderTargetView(maskView,full,1,&opaque);
                g.list->ClearRenderTargetView(maskView,half,1,&semi);
                sl::Resource alpha(sl::ResourceType::eTex2d,mask,rt);
                sl::ResourceTag a(&alpha,coverage=="rgba"?sl::kBufferTypeUIColorAndAlpha:sl::kBufferTypeUIAlpha,
                                  sl::eValidUntilPresent,&extent);
                batch[0].lifecycle=sl::eValidUntilPresent;
                if(coverage=="reverse" && !sdk.check("alpha first",tag(*sdk.token,vp,&a,1,g.list)))return;
                if(!sdk.check("hudless",tag(*sdk.token,vp,batch,1,g.list)))return;
                // Deliberately disagreeing alternative. Only UIAlpha is correct.
                sl::Resource alt(sl::ResourceType::eTex2d,secondary,rt);
                sl::ResourceTag b(&alt,sl::kBufferTypeUIColorAndAlpha,sl::eValidUntilPresent,&extent);
                if(secondary)g.list->ClearRenderTargetView(secondaryView,full,0,nullptr);
                if(coverage=="both" && !sdk.check("RGBA first",tag(*sdk.token,vp,&b,1,g.list)))return;
                if(coverage!="reverse" && coverage!="missing" && !(coverage=="drop" && n==38) &&
                   !sdk.check("alpha",tag(*sdk.token,vp,&a,1,g.list)))return;
                if(coverage=="both2" && !sdk.check("RGBA second",tag(*sdk.token,vp,&b,1,g.list)))return;
            }
            else {
            if (mode=="stable") batch[0].lifecycle=sl::eValidUntilPresent;
            if (lens=="split" && !sdk.check("separate lens",tag(*sdk.token,vp,batch+2,1,g.list))) return;
            const bool withField = !lens.empty() && lens!="split" && (lens!="drop" || n<20);
            const uint32_t size=(duplicate && !directOnly) || mode=="implicit" ? 1 : withField ? 3 : 2;
            if (mode!="notag" && !sdk.check("display tags",tag(*sdk.token,vp,batch,size,g.list))) return;
            }
        }
        else if (mode=="legacy") old(vp,batch,2,g.list);
        else if (!(negative && n==16))
            tag(token, negative && n==23 ? sl::ViewportHandle(9) : vp, batch, mode=="copy"?1:2, g.list);
        if (mode=="duplicate") tag(token,vp,batch,2,g.list);
        if(!useMask)
        {
            if (duplicate && !directOnly) std::swap(screen,duplicate);
            snapshot(1);
            if (duplicate && !directOnly) std::swap(screen,duplicate);
        }
        rect = {0,64,256,128};
        g.list->RSSetScissorRects(1,&rect);
        g.list->SetPipelineState(ui);
        g.list->DrawInstanced(3,1,0,0);
        // A small, untagged display-only reflection on alternating frames.
        // Its 3/256 legacy probes used to turn off NR across the entire image.
        if (mask && coverage=="stripe" && n>=80 && (n&1))
        {
            const FLOAT gleam[]={.58f,.55f,.51f,1};
            const D3D12_RECT patch={LONG(6*w/16),LONG(4*h/16),LONG(9*w/16),LONG(5*h/16)};
            g.list->ClearRenderTargetView(r,gleam,1,&patch);
        }
        if(mask && ((coverage=="cut" && n==39) || coverage=="bad"))
        {
            const FLOAT bar[]={.1f,.3f,.2f,1};
            g.list->ClearRenderTargetView(r,bar,0,nullptr);
        }
        snapshot(useMask ? 1 : 2);
        if (flip) Barrier(screen,rt,D3D12_RESOURCE_STATE_PRESENT);
        if(useMask && capture)
        {
            Barrier(screen,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_SOURCE);
            CopyBetween(screen,images[2],false);
            Barrier(screen,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PRESENT);
        }
        Barrier(original,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    bool dump(const std::wstring& folder, unsigned n)
    {
        unsigned i=0;
        for(auto& im:images)
        {
            auto path=folder+L"\\"+std::to_wstring(n)+L"."+std::to_wstring(i++)+L".raw";
            FILE* file{};
            if(_wfopen_s(&file,path.c_str(),L"wb"))return false;
            uint8_t* mem{};
            if(FAILED(im.buffer->Map(0,nullptr,reinterpret_cast<void**>(&mem))))return false;
            for(unsigned y=0;y<h;++y)
                if(fwrite(mem+im.footprint.Offset+size_t(y)*im.footprint.Footprint.RowPitch,bpp,w,file)!=w)return false;
            im.buffer->Unmap(0,nullptr);
            fclose(file);
        }
        return true;
    }
} testLate;
