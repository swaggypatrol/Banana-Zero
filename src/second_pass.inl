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
// One asynchronous request at a time. Keep locks across cuts, size
// changes, P2 toggles and late-stage promotions, separately for HT/FP8.
struct LayerMeter {
    Buffer samples{}, read{};
    NrLayers::Calibration profiles[3]{};
    uint64_t recording{};
    unsigned tag{}, owner{};
    bool pending{};
    NrLayers::Calibration& Current() { return profiles[second.preset<=2?second.preset:0]; }
} layerMeter;

void CalibrateLayers(ID3D12GraphicsCommandList* l,NrConstants c,unsigned base,bool reset,
                     View clean, View motion, View packed)
{
    auto& m=layerMeter;
    auto& cal=m.Current();
    if(!cal.StartFrame(reset)) return;
    if(m.pending) {
        if (!Landed(m.recording)) return;
        m.pending=false;
        const auto* data=reinterpret_cast<const uint32_t*>(m.read.mapped);
        if(!reset && cal.warm && m.owner==second.preset && data[NrLayers::points]==m.tag) {
            cal.Accept(data);
            if(cal.locked) {
                Log("Pass2 calibration: %s preset=%u samples=%u attempts=%u texture95=%u broadRisk=%u clippedPermille=%u",
                    cal.fallback?"baseline":"locked",second.preset,cal.count,cal.attempts,
                    cal.Median(&NrLayers::Limits::texture),cal.Median(&NrLayers::Limits::light),
                    cal.Median(&NrLayers::Limits::joint));
                return;
            }
        }
    }
    // Space out samples and keep feature warm-up / reset frames out of the meter.
    if (++cal.warm<12 || (cal.warm%3)!=0) return;
    if ((!m.samples.resource && !MakeBuffer(&m.samples,D3D12_HEAP_TYPE_DEFAULT,NrLayers::bytes,"P2 sample")) ||
        (!m.read.resource && !MakeBuffer(&m.read,D3D12_HEAP_TYPE_READBACK,NrLayers::bytes,"P2 readback"))) {
        cal.Baseline();
        return;
    }
    const unsigned t=base+15*kTable;
    const View bands{second.layers.resource,second.layers.format};
    WriteTable(t,{{},bands,clean,{},motion,{},packed},{},&m.samples);
    LayerBarrier(l,m.samples.resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    c.mode=NR_MODE_LAYER_SAMPLE;
    c.part=cal.attempts;
    Dispatch(l,g_nr.pipeline,t,c,Groups(NR_LAYER_COLS,8),Groups(NR_LAYER_ROWS,8));
    CopyOut(l,m.samples,m.read,0);
    m.pending=true; m.recording=g_nr.recordings; m.tag=c.frame; m.owner=second.preset;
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
    auto& cal=layerMeter.Current();
    cfg.intensity={true,s.passIntensity*cal.model.intensity};
    cfg.localTone={true,s.passTone*cal.model.tone};
    cfg.localStructure={true,s.passStructure};
    // The material mask and its normalization are shared with P1. Never
    // change the AutoMask blend direction or cross its measured lower bound.
    if(cal.model.structure<1 && s.passStructure>=.5f) {
        const ModelSkyMask sky{true,s.skyStructure};
        const int prior=ModelMaskBlendMode(g_nr.model,cfg,sky);
        cfg.localStructure.value*=cal.model.structure;
        if(cfg.localStructure.value<.5f || ModelMaskBlendMode(g_nr.model,cfg,sky)!=prior)
            cfg.localStructure.value=s.passStructure;
    }
    if(cal.locked && !cal.fade)
        Log("Pass2 fixed: preset=%u intensity=%.3f structure=%.3f tone=%.3f baseline=%u",
            a.preset,double(cfg.intensity.value),double(cfg.localStructure.value),double(cfg.localTone.value),
            unsigned(cal.fallback));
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
        CalibrateLayers(l,c,base,reset,clean,mv,packed);
        if(++a.calls==1 || changed || a.calls%600==0)
            Log("Pass2: delivered=%llu frame=%llu detail=%.2f broad=%.2f tone=%.2f structure=%.2f depth=%u motion=%u native=%u model=%ux%u reset=%u",
                a.calls,index,double(s.passDetail),double(s.passLight),double(cfg.localTone.value),double(cfg.localStructure.value),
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
    const float visibility=layerMeter.Current().visibility;
    detail*=visibility;
    light*=visibility;
    c.reserved|=NR_COMBINE_LAYERS;
    c.outWidth=unsigned(1000.f*detail+.5f);
    c.outHeight=unsigned(1000.f*light+.5f);
}
