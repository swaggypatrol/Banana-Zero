// Independent headless integration check with the unmodified NVIDIA Streamline runtime.
// BZ_REAL_SL=1. Run separately from the transport fixture. Never load another application's game DLLs.
struct LiveSdk
{
    bool enabled{}, failed{}, river{};
    RiverCamera riverCamera{};
    // Test fixture only. A separately allocated, readable plane can stand for
    // either fractional roughness or a transient tag on the primary SR view.
    char hints[16]{};
    ID3D12Resource* sample{};
    Staging sampleUpload{};
    ID3D12Resource* albedo{};
    Staging albedoUpload{};
    bool prepareHint(unsigned w,unsigned h)
    {
        if(!enabled||!GetEnvironmentVariableA("BZ_SR_HINT",hints,sizeof hints))return true;
        sample=MakeTexture(DXGI_FORMAT_R32_FLOAT,w,h,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST);
        if(!sample||!MakeStaging(sample,D3D12_HEAP_TYPE_UPLOAD,&sampleUpload))return false;
        uint8_t* mapped=nullptr;
        if(FAILED(sampleUpload.buffer->Map(0,nullptr,reinterpret_cast<void**>(&mapped))))return false;
        for(unsigned y=0;y<h;y++){
            auto* p=reinterpret_cast<float*>(mapped+sampleUpload.footprint.Offset+UINT64(y)*sampleUpload.footprint.Footprint.RowPitch);
            for(unsigned x=0;x<w;x++)p[x]=x<w/2?.07f:.91f;
        }
        sampleUpload.buffer->Unmap(0,nullptr);
        CopyBetween(sample,sampleUpload,true);
        Barrier(sample,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if(!strcmp(hints,"matte")){
            // Albedo must be distinct from scene colour. Give the rough half
            // of the frame independent texture evidence for the FP8 curve.
            albedo=MakeTexture(DXGI_FORMAT_R8G8B8A8_UNORM,w,h,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST);
            if(!albedo||!MakeStaging(albedo,D3D12_HEAP_TYPE_UPLOAD,&albedoUpload))return false;
            if(FAILED(albedoUpload.buffer->Map(0,nullptr,reinterpret_cast<void**>(&mapped))))return false;
            const auto& fp=albedoUpload.footprint;
            for(unsigned y=0;y<h;++y){
                auto* p=reinterpret_cast<uint32_t*>(mapped+fp.Offset+UINT64(y)*fp.Footprint.RowPitch);
                for(unsigned x=0;x<w;++x)p[x]=((x+y)/3)%2?0xff4765ab:0xff192337;
            }
            albedoUpload.buffer->Unmap(0,nullptr);
            CopyBetween(albedo,albedoUpload,true);
            Barrier(albedo,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        return true;
    }
    HMODULE interposer{};
    sl::FrameToken* token{};
    PFun_slSetConstants* constants{};
    PFun_slDLSSSetOptions* options{};
    PFun_slEvaluateFeature* evaluate{};
    PFun_slSetTagForFrame* tag{};
    PFun_slGetNewFrameToken* next{};
    PFun_slFreeResources* freeResources{};
    PFun_slShutdown* shutdown{};
    PFun_slGetFeatureFunction* feature{};
    PFun_slSetD3DDevice* device{};
    PFun_slIsFeatureSupported* supported{};
    bool check(const char* step, sl::Result r)
    {
        if (r == sl::Result::eOk) return true;
        Say("Streamline failed at %s: %d",step,int(r));
        failed = true;
        return false;
    }
    bool load(const std::wstring& folder)
    {
        char requested[8]{};
        if (!GetEnvironmentVariableA("BZ_REAL_SL",requested,sizeof requested) || strcmp(requested,"1")) return true;
        enabled=true;
        interposer = LoadLibraryW((folder + L"\\sl.interposer.dll").c_str());
        if (!interposer) return false;
        const auto init=Proc<PFun_slInit*>(interposer,"slInit");
        constants=Proc<PFun_slSetConstants*>(interposer,"slSetConstants");
        evaluate=Proc<PFun_slEvaluateFeature*>(interposer,"slEvaluateFeature");
        tag=Proc<PFun_slSetTagForFrame*>(interposer,"slSetTagForFrame");
        next=Proc<PFun_slGetNewFrameToken*>(interposer,"slGetNewFrameToken");
        freeResources=Proc<PFun_slFreeResources*>(interposer,"slFreeResources");
        shutdown=Proc<PFun_slShutdown*>(interposer,"slShutdown");
        device=Proc<PFun_slSetD3DDevice*>(interposer,"slSetD3DDevice");
        feature=Proc<PFun_slGetFeatureFunction*>(interposer,"slGetFeatureFunction");
        supported=Proc<PFun_slIsFeatureSupported*>(interposer,"slIsFeatureSupported");
        if (!init || !constants || !evaluate || !tag || !next || !freeResources || !shutdown || !device || !feature || !supported) return false;
        static const wchar_t* path=folder.c_str();
        static const sl::Feature sr=sl::kFeatureDLSS;
        sl::Preferences pref{};
        pref.numPathsToPlugins=1;
        pref.pathsToPlugins=&path;
        pref.pathToLogsAndData=path;
        pref.engine=sl::EngineType::eCustom;
        pref.engineVersion="0.1";
        pref.projectId="49e438f7-b369-48fa-a35c-3da14f146c58";
        pref.renderAPI=sl::RenderAPI::eD3D12;
        pref.flags=sl::PreferenceFlags::eUseManualHooking|sl::PreferenceFlags::eDisableCLStateTracking|
                   sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        pref.numFeaturesToLoad=1;
        pref.featuresToLoad=&sr;
        return check("init",init(pref,sl::kSDKVersion));
    }
    bool start()
    {
        if (!enabled) return true;
        auto luid=g.device->GetAdapterLuid();
        sl::AdapterInfo info{};
        info.deviceLUID=reinterpret_cast<unsigned char*>(&luid);
        info.deviceLUIDSizeInBytes=sizeof luid;
        void* fn{};
        if (!check("set device",device(g.device)) || !check("support",supported(sl::kFeatureDLSS,info)) ||
            !check("get options",feature(sl::kFeatureDLSS,"slDLSSSetOptions",fn))) return false;
        options=reinterpret_cast<PFun_slDLSSSetOptions*>(fn);
        Say("Streamline initialized (real runtime, manual D3D12, feature DLSS)");
        return options!=nullptr;
    }
    bool sr(unsigned n, bool reference, unsigned w, unsigned h, bool reset, float pre,
            ID3D12Resource* input, ID3D12Resource* output, ID3D12Resource* depth,
            ID3D12Resource* motion, ID3D12Resource* exposure)
    {
        unsigned number=n+1;
        if (!reference && !check("frame token",next(token,&number))) return false;
        const sl::ViewportHandle view(reference ? 4u : 3u);
        sl::DLSSOptions opts{};
        opts.mode=sl::DLSSMode::eDLAA;
        opts.outputWidth=w;opts.outputHeight=h;
        opts.preExposure=pre;
        opts.useAutoExposure=exposure?sl::eFalse:sl::eTrue;
        if (!check("DLSS options",options(view,opts))) return false;
        sl::Constants c{};
        sl::float4x4 unit{};
        unit[0]={1,0,0,0};unit[1]={0,1,0,0};unit[2]={0,0,1,0};unit[3]={0,0,0,1};
        c.cameraNear=0.1f;c.cameraFar=1000;c.cameraAspectRatio=float(w)/h;c.cameraFOV=1.0f;
        const float y=1.0f/tanf(c.cameraFOV*.5f),x=y/c.cameraAspectRatio;
        const float z=c.cameraFar/(c.cameraFar-c.cameraNear), q=-c.cameraNear*z;
        c.cameraViewToClip[0]={x,0,0,0}; c.cameraViewToClip[1]={0,y,0,0};
        c.cameraViewToClip[2]={0,0,z,1}; c.cameraViewToClip[3]={0,0,q,0};
        c.clipToCameraView[0]={1/x,0,0,0}; c.clipToCameraView[1]={0,1/y,0,0};
        c.clipToCameraView[2]={0,0,0,1/q}; c.clipToCameraView[3]={0,0,1,-z/q};
        c.clipToLensClip=c.clipToPrevClip=c.prevClipToClip=unit;
        c.jitterOffset={0,0};c.mvecScale={1.f/w,1.f/h};c.cameraPinholeOffset={0,0};
        c.cameraPos={0,0,0};c.cameraUp={0,1,0};c.cameraRight={1,0,0};c.cameraFwd={0,0,1};
        if (river)
        {
            auto& cam=riverCamera;
            // Three.js stores column-vector matrices column-first. SL uses
            // row vectors and row-first storage, so the byte order matches.
            std::memcpy(&c.clipToPrevClip,cam.clip,sizeof cam.clip);
            std::memcpy(&c.prevClipToClip,cam.inverse,sizeof cam.inverse);
            auto vec=[](const float* a){return sl::float3{a[0],a[1],a[2]};};
            c.cameraPos=vec(cam.pos); c.cameraFwd=vec(cam.fwd);
            c.cameraUp=vec(cam.up); c.cameraRight=vec(cam.right);
        }
        c.motionVectorsInvalidValue=-65504.f;
        c.depthInverted=c.motionVectors3D=sl::eFalse;c.cameraMotionIncluded=sl::eTrue;
        c.reset=reset?sl::eTrue:sl::eFalse;
        if(!check("constants",constants(c,*token,view))) return false;
        constexpr auto tex=sl::ResourceType::eTex2d;
        constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        sl::Resource a(tex,input,read),b(tex,output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),d(tex,depth,read);
        sl::Resource m(tex,motion,read),e(tex,exposure,read);
        sl::Extent full{0,0,w,h},one{0,0,1,1};
        sl::ResourceTag tags[]={{&a,sl::kBufferTypeScalingInputColor,sl::eValidUntilEvaluate,&full},
                                {&b,sl::kBufferTypeScalingOutputColor,sl::eValidUntilEvaluate,&full},
                                {&d,sl::kBufferTypeDepth,sl::eValidUntilEvaluate,&full},
                                {&m,sl::kBufferTypeMotionVectors,sl::eValidUntilEvaluate,&full},
                                {&e,sl::kBufferTypeExposure,sl::eValidUntilEvaluate,&one}};
        if (!check("SR tags",tag(*token,view,tags,exposure?5:4,g.list))) return false;
        if(!reference&&sample&&strcmp(hints,"none")&&(strcmp(hints,"drop")||n<16)){
            sl::Resource guide(tex,sample,read);
            const auto type=!strcmp(hints,"fx")?sl::kBufferTypeParticleHint:sl::kBufferTypeRoughness;
            sl::Extent region{0,0,!strcmp(hints,"wrong")?w/2:w,h};
            sl::ResourceTag extra{&guide,type,sl::eValidUntilEvaluate,&region};
            if(albedo){
                sl::Resource diffuse(tex,albedo,read);
                sl::ResourceTag tagAlbedo{&diffuse,sl::kBufferTypeAlbedo,sl::eValidUntilEvaluate,&region};
                const sl::BaseStructure* pair[]={&view,&extra,&tagAlbedo};
                return check("SR with material",evaluate(sl::kFeatureDLSS,*token,pair,3,g.list));
            }
            const sl::BaseStructure* withGuide[]={&view,&extra};
            return check("SR with hint",evaluate(sl::kFeatureDLSS,*token,withGuide,2,g.list));
        }
        const sl::BaseStructure* inputs[]={&view};
        return check("SR",evaluate(sl::kFeatureDLSS,*token,inputs,1,g.list));
    }
    bool stop()
    {
        for (unsigned v:{3u,4u}) check("free",freeResources(sl::kFeatureDLSS,sl::ViewportHandle(v)));
        check("shutdown",shutdown());
        if(sampleUpload.buffer)sampleUpload.buffer->Release();
        if(sample)sample->Release();
        if(albedoUpload.buffer)albedoUpload.buffer->Release();
        if(albedo)albedo->Release();
        return !failed;
    }
} sdk;
