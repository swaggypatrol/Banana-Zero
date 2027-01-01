// Included beside Run. The second network owns its history; an inactive frame
// breaks its chain without touching the first model or the exposure meter.
struct SecondState {
    void* handle{};
    Texture scene{},output{},layers{};
    unsigned w{},h{},preset{},errors{};
    uint64_t calls{},last{};
    bool failed{},active{},have{},lastUI{};
    unsigned lastWidth{},lastHeight{};
    ModelSettings previous{};
} second;

void RetireSecond()
{
    auto& a=second;
    ID3D12Resource* textures[]={a.scene.resource,a.output.resource,a.layers.resource};
    Park(a.handle,textures,3);
    a={};
}
void LayerBarrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r,
                  D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    Transition(&b,r,before,after);
    l->ResourceBarrier(1,&b);
}
bool WantsSecond(const Settings& s)
{
    return s.secondPass && s.enabled && s.passIntensity && (s.passDetail || s.passLight);
}
bool EnsureSecond(ID3D12GraphicsCommandList* l, const Frame& f, const Settings& s, bool needScene)
{
    auto& a=second;
    a.active=false;
    if (!WantsSecond(s)) return false;
    const auto key=ModelPresetKey(g_nr.model,g_nr.createdPreset);
    if (a.w && (a.w!=f.width || a.h!=f.height || a.preset!=key)) RetireSecond();
    if (a.failed) return false;
    a.w=f.width; a.h=f.height; a.preset=key;
    constexpr auto fp=DXGI_FORMAT_R16G16B16A16_FLOAT;
    if ((needScene && !EnsureGuide(&a.scene,fp,a.w,a.h,&a.failed,"pass 2 clean input")) ||
        !EnsureGuide(&a.output,fp,a.w,a.h,&a.failed,"pass 2 output") ||
        !EnsureGuide(&a.layers,fp,a.w,a.h,&a.failed,"pass 2 luminance bands")) return false;
    if (a.handle) return true;
    if (g_nr.creates>=kMaxCreates-2) { a.failed=true;return false; }
    ModelSettings cfg=s.model;
    cfg.preset={true,g_nr.createdPreset};
    ModelFillCreate(g_nr.createParams,a.w,a.h,cfg);
    void* h{};
    ++g_nr.creates;
    const int rc=g_nr.bridge.create(l,kFeatureNR,g_nr.createParams,&h);
    g_bound={};
    if(rc!=NVSDK_NGX_Result_Success || !h || h==g_nr.handle || h==g_nr.otherPreset)
    {
        a.failed=true;
        Log("Pass2: independent history unavailable 0x%08X, using pass 1",unsigned(rc));
        return false;
    }
    a.handle=h;
    SnapshotModelStats("second pass");
    Log("Pass2: created independent history %ux%u preset=%u",a.w,a.h,a.preset);
    return true;
}
bool SecondRun(ID3D12GraphicsCommandList* l, const Frame& f,const Settings& s, const UIWork* ui,
               NrConstants c,unsigned base,bool reset, const ModelSkyMask& mask, uint64_t index)
{
    auto& a=second;
    constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const View none{};
    const View first{g_nr.modelOutput.resource,g_nr.modelOutput.format};
    const View proxy{g_nr.proxy.resource,g_nr.proxy.format};
    const View packed=ui ? View{ui->packed.resource,ui->packed.format}:none;
    // Scaled Native UI was already uncovered once in the P1 output.
    // Full-size UI retains its separate recovery texture for the original path.
    const bool uncover = ui && !(c.flags & NR_FLAG_SCALED);
    const View clean=uncover ? View{a.scene.resource,a.scene.format}:first;
    const View out{a.output.resource,a.output.format};
    const unsigned x=Groups(c.modelWidth,8),y=Groups(c.modelHeight,8);
    if(uncover)
    {
        const unsigned t=base+12*kTable;
        WriteTable(t,{none,first,proxy,none,none,none,packed},clean,nullptr);
        c.mode=NR_MODE_UNCOVER;
        Dispatch(l,g_nr.pipeline,t,c,x,y);
        LayerBarrier(l,a.scene.resource,uav,read);
    }
    // Keep geometry, projection, subrects, masks and motion scale from P1.
    // P1 already has UI correction, P2 only ever sees a HUD-free scene.
    ModelSettings cfg=s.model;
    cfg.intensity={true,s.passIntensity};
    cfg.localTone={true,s.passTone};
    cfg.localStructure={true,s.passStructure};
    auto* p=g_nr.evalParams;
    const bool changed = a.lastWidth!=c.modelWidth || a.lastHeight!=c.modelHeight || a.lastUI!=bool(ui);
    reset=reset || !a.have || index!=a.last+1 || a.previous!=cfg || changed;
    p->Set("DLSSNR.Color",clean.resource);
    p->Set("DLSSNR.Output",out.resource);
    p->Set("DLSSNR.Reset",unsigned(reset));
    ModelFillTunables(p,g_nr.model,cfg,mask);
    const int rc=g_nr.bridge.evaluate(l,a.handle,p,nullptr);
    g_bound={};
    p->Set("DLSSNR.Color",proxy.resource);
    p->Set("DLSSNR.Output",first.resource);
    const bool ok=rc==NVSDK_NGX_Result_Success;
    if (ok)
    {
        a.have=a.active=true;a.last=index;a.previous=cfg;a.errors=0;
        a.lastWidth=c.modelWidth;a.lastHeight=c.modelHeight;a.lastUI=bool(ui);
        LayerBarrier(l,out.resource,uav,read);
        View d{},mv{};
        if(f.inputs.depth!=NrDepth::None) {
            d={f.depth,DepthView(f.depthDesc.Format,g_nr.typedDepth),true};
            c.flags|=NR_FLAG_STABLE_DEPTH;
        }
        if(f.inputs.motion==NrMotion::Scaled) {
            mv={f.motion,MotionView(f.motionDesc.Format),true};
            c.flags|=NR_FLAG_STABLE_MOTION;
            c.outWidth=f.motionWidth;c.outHeight=f.motionHeight;
            c.stepX=f.inputs.StepX(f.mvScaleX);c.stepY=f.inputs.StepY(f.mvScaleY);
        }
        const unsigned t=base+13*kTable;
        // Tile halo, guide mapping and band output use model coordinates.
        // Guide extents and motion scale still describe the real game data.
        c.width=c.modelWidth;
        c.height=c.modelHeight;
        c.mode=NR_MODE_LAYERS;
        WriteTable(t,{d,clean,proxy,out,mv,none,packed},{a.layers.resource,a.layers.format},nullptr);
        Dispatch(l,g_nr.pipeline,t,c,x,y);
        LayerBarrier(l,out.resource,read,uav);
        LayerBarrier(l,a.layers.resource,uav,read);
        if(++a.calls==1 || changed || a.calls%600==0)
            Log("Pass2: delivered=%llu frame=%llu detail=%.2f broad=%.2f tone=%.2f structure=%.2f depth=%u motion=%u native=%u model=%ux%u reset=%u",
                a.calls,index,double(s.passDetail),double(s.passLight),double(s.passTone),double(s.passStructure),
                unsigned(d.resource!=nullptr),unsigned(mv.resource!=nullptr),unsigned(ui!=nullptr),c.modelWidth,c.modelHeight,unsigned(reset));
    }
    else
    {
        a.have=false;
        if (++a.errors>=3) a.failed=true;
        Log("Pass2: evaluation failed 0x%08X, using pass 1 (%u)",unsigned(rc),a.errors);
    }
    if (uncover) LayerBarrier(l,a.scene.resource,read,uav);
    return ok;
}
void SetLayerMix(NrConstants& c, float detail, float light)
{
    c.reserved|=NR_COMBINE_LAYERS;
    c.outWidth=unsigned(1000.f*detail+.5f);
    c.outHeight=unsigned(1000.f*light+.5f);
}
