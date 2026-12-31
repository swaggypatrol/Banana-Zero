// A separate table and root signature keep compatibility with older shaders.
// Every descriptor/upload slice is guarded by the same recording marker as the mask.
struct AdaptiveState {
    ID3D12RootSignature* root{};
    ID3D12PipelineState* pso{};
    Texture history[2]{};
    Buffer upload{};
    bool failed{},noHistory{};
    unsigned index{},reports{},recorded{},reused{},restarts{},lastFlags{};
    uint64_t lastKey{};
    Adaptive::Continuity previous{};
#ifdef BZ_CAPTURE
    Texture legacy{},probe{};
    Buffer read{};
    bool compareReady{},noProbe{},noLegacy{},written[kRing]{};
    unsigned samples{};
#endif
} adaptiveState;
void AdaptiveClose()
{
    auto& a=adaptiveState;
    auto drop=[](Texture& t){if(t.resource)t.resource->Release();};
    for(auto& t:a.history)drop(t);
    if(a.pso)a.pso->Release();
    if(a.root)a.root->Release();
    if(a.upload.mapped) {
        a.upload.resource->Unmap(0,nullptr);
        a.upload.mapped=nullptr;
    }
    DropBuffer(&a.upload);
#ifdef BZ_CAPTURE
    drop(a.legacy);drop(a.probe);DropBuffer(&a.read);
#endif
    Log("Adaptive totals: recorded=%u reproject=%u cold=%u",a.recorded,a.reused,a.restarts);
    a={};materialState={};
}
bool AdaptiveReady()
{
    auto& a=adaptiveState;
    if(a.failed)return false;
    if(a.pso && a.upload.resource)return true;
    auto lib=GetModuleHandleW(L"d3d12.dll");
    const auto hr=BuildAdaptive(g_nr.device,lib?Proc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(lib,"D3D12SerializeRootSignature"):nullptr,
                                &a.root,&a.pso);
    if(FAILED(hr)||!MakeBuffer(&a.upload,D3D12_HEAP_TYPE_UPLOAD,kRing*AD_ALIGNMENT,"adaptive constants")){
        a.failed=true;Log("Adaptive unavailable (0x%08lX). Spatial RR or ordinary NR.",static_cast<unsigned long>(hr));return false;
    }
    return true;
}
#ifdef BZ_CAPTURE
void LegacyView(ID3D12GraphicsCommandList* list,bool read)
{
    constexpr auto u=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,v=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER b{};
    Transition(&b,adaptiveState.legacy.resource,read?u:v,read?v:u);list->ResourceBarrier(1,&b);
}
constexpr UINT probeRow=(AD_TAP_W*16+255)&~255u,probeBytes=probeRow*AD_TAP_H;
bool SamplePrevious(unsigned slot)
{
    auto& a=adaptiveState;
    if(a.noProbe)return false;
    if(!EnsureGuide(&a.probe,DXGI_FORMAT_R32G32B32A32_FLOAT,AD_TAP_W,AD_TAP_H,&a.noProbe,"probe"))return false;
    if(!a.read.resource && !MakeBuffer(&a.read,D3D12_HEAP_TYPE_READBACK,probeBytes*kRing,"adaptive probe")){
        a.noProbe=true;return false;
    }
    if(a.written[slot]) {
        a.written[slot]=false;
        double weight=0,guard=0,delta=0,pixels=0;
        unsigned history=0,moving=0,accepted=0,fx=0;
        for(UINT j=0;j<AD_TAP_H;++j){
            auto* row=reinterpret_cast<const float*>(a.read.mapped+slot*probeBytes+j*probeRow);
            for(UINT i=0;i<AD_TAP_W;++i){
                auto* v=row+4*i;
                weight+=v[0];pixels+=v[1];guard+=v[2];delta+=v[3];
                if(v[2]>.1)++fx;
                if(v[0]>.05)++history;
                if(v[1]>1){++moving;if(v[0]>.05)++accepted;}
            }
        }
        ++a.samples;
        constexpr double n=AD_TAP_W*AD_TAP_H;
        Log("Adaptive sample: grid=%u history=%u moving=%u tracked=%u guarded=%u meanWeight=%.5f travel=%.3f guard=%.4f dStructure=%.6f",
            unsigned(n),history,moving,accepted,fx,weight/n,pixels/n,guard/n,delta/n);
    }
    return (a.recorded%24u)==2;
}
void SampleNow(ID3D12GraphicsCommandList* list,unsigned slot)
{
    auto& a=adaptiveState;
    D3D12_RESOURCE_BARRIER b{};
    constexpr auto u=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,c=D3D12_RESOURCE_STATE_COPY_SOURCE;
    Transition(&b,a.probe.resource,u,c);list->ResourceBarrier(1,&b);
    D3D12_TEXTURE_COPY_LOCATION to{a.read.resource,D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint={slot*uint64_t(probeBytes),{a.probe.format,AD_TAP_W,AD_TAP_H,1,probeRow}};
    D3D12_TEXTURE_COPY_LOCATION from{a.probe.resource,D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    Transition(&b,a.probe.resource,c,u);list->ResourceBarrier(1,&b);
    a.written[slot]=true;
}
#endif
struct AdaptiveDispatch {
    AdaptiveCB cb{};
    Adaptive::Continuity stamp{};
    unsigned table{},slot{};
};
bool PlanAdaptive(AdaptiveDispatch& plan,Adaptive::Inputs& in,const NVSDK_NGX_Parameter* params,Frame& f,
                  const NrSource& src,const Settings& settings,unsigned slot,bool scoped)
{
    if(!AdaptiveReady())return false;
    auto& a=adaptiveState;
    auto& c=plan.cb;
    auto& stamp=plan.stamp;
    auto& v=in.v;
    plan.table=slot*kDescriptorsPerFrame+kTablesPerFrame*kTable;
    plan.slot=slot;
    c.width=f.guideWidth;c.height=f.guideHeight;
    c.rw=f.inputs.renderWidth;c.rh=f.inputs.renderHeight;
    c.mw=f.motionWidth;c.mh=f.motionHeight;
    c.flags=in.flags;
    c.skyTone=settings.skyTone;c.skyStructure=settings.skyStructure;
    const auto& caps=g_nr.model;
    const float localScale=ModelMaterialScale(caps,settings);
    if(localScale==2.f)c.flags|=AD_HALF_B;
    if(localScale==.5f)c.flags|=AD_DOUBLE_B;
    // The FP8 fit covers textured diffuse materials only. Expose the generic
    // path in diagnostics when the frame cannot select that curve at all.
    unsigned response=caps.KnownMulti()?caps.ResolvePreset(g_nr.createdPreset):0;
    constexpr unsigned matte=NR_MAT_DIFFUSE|NR_MAT_ROUGHNESS;
    if(response==2 && (in.bits&matte)!=matte)response=0;
    if(response==1)c.flags|=AD_TABLE;
    if(response==2)c.flags|=AD_CC_TABLE;
    // High manual values retain their meaning. Reduce local modulation as
    // either slider leaves the neighbourhood calibrated at unit controls.
    const auto& m=settings.model;
    const float tone=m.localTone.set?m.localTone.value:1.f,structure=m.localStructure.set?m.localStructure.value:1.f;
    c.manualWeight=std::clamp(1.f-.52f*std::max(fabsf(tone-1),fabsf(structure-1)),.45f,1.f);
    if(f.hdr)c.flags|=AD_SCENE;
    c.preExposure=f.havePreExposure?std::clamp(f.preExposure,1e-5f,1e5f):1.f;
    float scale=1.f;
    c.evScale=params->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale,&scale)==NVSDK_NGX_Result_Success &&
        std::isfinite(scale)&&scale>.001f&&scale<1000.f?scale:1.f;
    if(f.inputs.texture)v[13]={f.exposure,f.exposureView,0,0};
    auto z=DepthView(f.depthDesc.Format,g_nr.typedDepth);
    if(f.inputs.depth!=NrDepth::None && z!=DXGI_FORMAT_UNKNOWN)v[0]={f.depth,z,f.depthBaseX,f.depthBaseY};
    if(in.has(0)&&f.inputs.Sky())c.flags|=AD_HW|(f.depthInverted?AD_REVERSE:0u);
    if(in.has(0)&&f.inputs.depth==NrDepth::Linear)c.flags|=AD_LINEAR;
    auto camera=scoped?LatePair::Find(currentSL.frame,currentSL.viewport):LatePair::Camera{};
    if(Adaptive::ValidCamera(camera,f)){
        c.flags|=AD_CAMERA;memcpy(c.clip,camera.clip,sizeof c.clip);
    }
    c.mvX=f.inputs.StepX(f.mvScaleX);c.mvY=f.inputs.StepY(f.mvScaleY);
    if(f.inputs.motion==NrMotion::NoScale && camera.present && camera.included==1 && camera.threeD==0 &&
         Adaptive::GoodMotion(camera.scaleX,camera.scaleY) &&
         ((c.mw==c.rw&&c.mh==c.rh)||(c.mw==f.width&&c.mh==f.height))){
        c.mvX=camera.scaleX;c.mvY=camera.scaleY;c.flags|=AD_SL_SCALE;
    }
    if(Adaptive::GoodMotion(c.mvX,c.mvY) && (!camera.present||camera.threeD!=1)){
        const auto view=MotionView(f.motionDesc.Format);
        if(view!=DXGI_FORMAT_UNKNOWN)v[1]={f.motion,view,f.motionBaseX,f.motionBaseY};
    }
    if(camera.present && camera.included==0 && std::isfinite(camera.invalidMV)&&fabsf(camera.invalidMV)<65504.f){
        c.flags|=AD_INVALID_MV;c.invalidMV=camera.invalidMV;
    }
    // If the vectors lack camera motion, don't add camera motion a second
    // time to SL-converted vectors. Use conservative static reprojection.
    if((!in.has(1)||(camera.present&&camera.included==0))&&(c.flags&AD_CAMERA))c.flags|=AD_CAMERA_ONLY;
    float jx=0,jy=0;
    if((c.flags&AD_CAMERA_ONLY)||!(f.inputs.jittered||(camera.present&&camera.jittered==1))){
        if(camera.present){jx=camera.jitterX;jy=camera.jitterY;}
        else if(params->Get(NVSDK_NGX_Parameter_Jitter_Offset_X,&jx)!=NVSDK_NGX_Result_Success ||
                params->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y,&jy)!=NVSDK_NGX_Result_Success)jx=jy=0;
        if(std::isfinite(jx)&&std::isfinite(jy)&&fabsf(jx)<=1.5f&&fabsf(jy)<=1.5f){c.jx=jx/c.rw;c.jy=jy/c.rh;}
    }
    const auto& last=a.previous;
    c.prevJx=last.jx;c.prevJy=last.jy;
    stamp.jx=c.jx;stamp.jy=c.jy;
    stamp.ticket=materialState.ticket;stamp.id=src.id;stamp.record=g_nr.evaluatesSeen;
    stamp.numbered=scoped;stamp.view=scoped?currentSL.viewport:0;stamp.frame=scoped?currentSL.frame:0;
    stamp.tick=uint64_t(LogClock()*1000.);
    // Keep no game pointer in the key. Changes in resource identities are normal.
    uint64_t key=14695981039346656037ull;
    auto mix=[&](uint32_t u){key=(key^u)*1099511628211ull;};
    mix(c.rw);mix(c.rh);mix(c.width);mix(c.height);mix(c.mw);mix(c.mh);mix(c.flags);mix(in.bits);
    mix(g_nr.createdPreset);mix(unsigned(f.inputs.jittered));mix(unsigned(camera.jittered));
    auto number=[&](float x){unsigned data;memcpy(&data,&x,4);mix(data);};
    number(c.mvX);number(c.mvY);number(tone);number(structure);
    for(unsigned i=0;i<AD_COUNT;++i){
        c.base[i]=in.has(i)?v[i].x|(v[i].y<<16):~0u;
        mix(c.base[i]);mix(unsigned(v[i].view));
    }
    stamp.key=key;
    const bool temporal=(in.bits&NR_MAT_PRIMARY) && (c.flags&(AD_HW|AD_LINEAR)) &&
        ((c.flags&AD_CAMERA_ONLY)||(in.has(1)&&(!camera.present||camera.included!=0)));
    if(temporal && !a.noHistory &&
       EnsureGuide(&a.history[0],DXGI_FORMAT_R32G32_UINT,c.width,c.height,&a.noHistory,"adaptive history A") &&
       EnsureGuide(&a.history[1],DXGI_FORMAT_R32G32_UINT,c.width,c.height,&a.noHistory,"adaptive history B")){
        c.flags|=AD_STORE;stamp.stored=true;
    }
    float dt=0;
    if(params->Get(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec,&dt)!=NVSDK_NGX_Result_Success||!std::isfinite(dt)||dt<1.f||dt>250.f)
        dt=stamp.tick>last.tick?float(stamp.tick-last.tick):16.67f;
    c.temporal=std::clamp(expf(-dt/61.f),.18f,.865f);
    if(Adaptive::Continuous(last,stamp,f.reset||g_nr.resetNext||camera.reset==1||dt>160.f))c.flags|=AD_REUSE;
    if(a.lastKey!=key || (a.lastFlags&AD_STORE)!=(c.flags&AD_STORE)){
        if(++a.reports<32 || a.reports%300==0){
            char ids[300]{};size_t n=0;
            for(unsigned i=0;i<AD_COUNT;++i)if(in.has(i)&&n+6<sizeof ids)n+=sprintf_s(ids+n,sizeof(ids)-n," %u",i);
            Log("Adaptive: mask=%ux%u guides=[%s ] inline=%u flags=0x%x fx=0x%x calibrated=%u temporal=%u camera=%u mv=%g/%g SL=%u response=%u",
                c.width,c.height,ids,in.inlineCount,c.flags,in.fx,unsigned(response!=0),unsigned(stamp.stored),
                unsigned(!!(c.flags&AD_CAMERA)),double(c.mvX),double(c.mvY),unsigned(scoped),response);
        }
        a.lastKey=key;a.lastFlags=c.flags;
    }
#ifdef BZ_CAPTURE
    if(SamplePrevious(slot))c.flags|=AD_PROBE;
#endif
    f.adaptiveFlags=c.flags;
    for(unsigned i=0;i<AD_COUNT;++i)WriteSrv(plan.table+i,v[i].resource,v[i].view,in.has(i));
    auto& prev=a.history[a.index^1u];auto& next=a.history[a.index];
    // Null uint views must match the shader even on the history-free path.
    if(c.flags&AD_REUSE)WriteSrv(plan.table+AD_COUNT,prev.resource,prev.format);
    else {
        g_nr.written[plan.table+AD_COUNT]={};
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format=DXGI_FORMAT_R32G32_UINT;d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;d.Texture2D.MipLevels=1;
        g_nr.device->CreateShaderResourceView(nullptr,&d,CpuHandle(plan.table+AD_COUNT));
    }
    WriteTextureUav(plan.table+AD_SRVS,g_nr.mask.resource,g_nr.mask.format);
    if(c.flags&AD_STORE)WriteTextureUav(plan.table+AD_SRVS+1,next.resource,next.format);
    else {
        g_nr.written[plan.table+AD_SRVS+1]={};
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format=DXGI_FORMAT_R32G32_UINT;d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        g_nr.device->CreateUnorderedAccessView(nullptr,nullptr,&d,CpuHandle(plan.table+AD_SRVS+1));
    }
#ifdef BZ_CAPTURE
    if(c.flags&AD_PROBE)WriteTextureUav(plan.table+AD_SRVS+2,a.probe.resource,a.probe.format);
    else
#endif
    WriteTextureUav(plan.table+AD_SRVS+2,nullptr,DXGI_FORMAT_UNKNOWN);
    memcpy(const_cast<uint8_t*>(a.upload.mapped)+AD_ALIGNMENT*slot,&c,sizeof c);
    return true;
}
void RunAdaptive(ID3D12GraphicsCommandList* list,const AdaptiveDispatch& plan)
{
    const auto& c=plan.cb;
    auto& a=adaptiveState;
    auto& prev=a.history[a.index^1u];auto& next=a.history[a.index];
    constexpr auto u=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,v=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER b{};
    if(c.flags&AD_REUSE){Transition(&b,prev.resource,u,v);list->ResourceBarrier(1,&b);}
    g_bound={};
    list->SetDescriptorHeaps(1,&g_nr.heap);
    list->SetComputeRootSignature(a.root);list->SetPipelineState(a.pso);
    list->SetComputeRootConstantBufferView(0,a.upload.resource->GetGPUVirtualAddress()+AD_ALIGNMENT*plan.slot);
    list->SetComputeRootDescriptorTable(1,GpuHandle(plan.table));
    list->Dispatch(Groups(c.width,8),Groups(c.height,8),1);
    if(c.flags&AD_REUSE){Transition(&b,prev.resource,v,u);list->ResourceBarrier(1,&b);++a.reused;}
    else ++a.restarts;
    if(c.flags&AD_STORE){UavBarrier(&b,next.resource);list->ResourceBarrier(1,&b);a.index^=1;}
    a.previous=plan.stamp;
    ++a.recorded;
    g_bound={};
}
