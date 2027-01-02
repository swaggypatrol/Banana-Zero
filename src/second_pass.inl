// Included beside Run. The second network owns its history; an inactive frame
// breaks its chain without touching the first model or the exposure meter.
struct SecondState {
    NVSDK_NGX_Handle *handle{}, *other{};
    Texture scene{},output{},layers{},resized{};
    unsigned w{},h{},preset{},errors{};
    uint64_t calls{},last{};
    bool failed{},active{},have{},lastUI{};
    unsigned lastWidth{},lastHeight{};
    ModelSettings previous{};
} second;

void RetireSecond()
{
    auto& a=second;
    ID3D12Resource* textures[]={a.scene.resource,a.output.resource,a.layers.resource,a.resized.resource};
    Park(a.handle,textures,4);
    Park(a.other,nullptr,0);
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
    // Freeze one set of tunables for the whole search, including the winning
    // configuration. Switching P2 must not restart the pilot or its fade.
    unsigned Key() const {
        const unsigned k=ModelPresetKey(g_nr.model,g_nr.createdPreset);
        return k<=2?k:0;
    }
    NrLayers::Calibration& Current() { return profiles[Key()]; }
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
        if(!reset && cal.warm && m.owner==m.Key() && data[NrLayers::points]==m.tag) {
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
    m.pending=true; m.recording=g_nr.recordings; m.tag=c.frame; m.owner=m.Key();
}
bool WantsSecond(const Settings& s)
{
    return s.secondPass && s.enabled && s.passIntensity && (s.passDetail || s.passLight);
}

// Keep guide/mask subrects and motion scales in their original coordinate
// system, including the aligned guides from the optional lens pass.
void PairExtent(NVSDK_NGX_Parameter* p, NrBudget::Size size)
{
    p->Set("DLSSNR.Width",size.w);
    p->Set("DLSSNR.Height",size.h);
    p->Set("DLSSNR.ColorSubrectWidth",size.w);
    p->Set("DLSSNR.ColorSubrectHeight",size.h);
    p->Set("DLSSNR.OutputSubrectWidth",size.w);
    p->Set("DLSSNR.OutputSubrectHeight",size.h);
}
void ResizePass(ID3D12GraphicsCommandList* l,unsigned t,View clean,View resized,
                NrBudget::Size first,NrBudget::Size next)
{
    NrConstants c{};
    c.mode=NR_MODE_RESIZE_PASS;
    c.width=first.w; c.height=first.h;
    c.modelWidth=next.w; c.modelHeight=next.h;
    c.stepX=float(first.w)/next.w; c.stepY=float(first.h)/next.h;
    WriteTable(t,{clean,{},{},{},{},{},{}},resized,nullptr);
    Dispatch(l,g_nr.pipeline,t,c,Groups(next.w,8),Groups(next.h,8));
    LayerBarrier(l,resized.resource,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
#ifdef BZ_PAIR_BENCH
#include "../tests/pair_probe.inl"
#endif
bool EnsureSecond(ID3D12GraphicsCommandList* l, const Frame& f, const Settings& s, bool needScene)
{
    auto& a=second;
    a.active=false;
    if (!WantsSecond(s)) return false;
    const auto& b=g_nr.budget;
    const auto key=b.secondPreset?b.secondPreset:ModelPresetKey(g_nr.model,g_nr.createdPreset);
    if (a.w && (a.w!=f.width || a.h!=f.height)) RetireSecond();
    if(a.w && a.preset!=key) {
        if(g_nr.model.KnownMulti()) {
            std::swap(a.handle,a.other);
            a.have=a.failed=false;
            a.errors=0;
        } else RetireSecond();
    }
    if (a.failed) return false;
    a.w=f.width; a.h=f.height; a.preset=key;
    constexpr auto fp=DXGI_FORMAT_R16G16B16A16_FLOAT;
    if(b.second.w && b.second!=b.locked &&
       !EnsureGuide(&a.resized,fp,a.w,a.h,&a.failed,"pass 2 input")) return false;
    if ((needScene && !EnsureGuide(&a.scene,fp,a.w,a.h,&a.failed,"pass 2 clean input")) ||
        !EnsureGuide(&a.output,fp,a.w,a.h,&a.failed,"pass 2 output") ||
        !EnsureGuide(&a.layers,fp,a.w,a.h,&a.failed,"pass 2 luminance bands")) return false;
    if (a.handle) return true;
    if (g_nr.creates>=kMaxCreates-2) { a.failed=true;return false; }
    ModelSettings cfg=s.model;
    cfg.preset={true,b.secondPreset?b.secondPreset:g_nr.createdPreset};
    ModelFillCreate(g_nr.createParams,a.w,a.h,cfg);
    NVSDK_NGX_Handle* h{};
    ++g_nr.creates;
    const int rc=PrivateCall("P2 create", g_nr.core.create, l,kFeatureNR,g_nr.createParams,&h);
    g_bound={};
    if(rc!=NVSDK_NGX_Result_Success || !h || h==g_nr.handle || h==g_nr.otherPreset || h==a.other)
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
    const NrBudget::Size grid{c.modelWidth,c.modelHeight};
    const auto next=g_nr.budget.second.w?g_nr.budget.second:grid;
    const bool split=grid!=next;
    const View resized=split?View{a.resized.resource,a.resized.format}:none;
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
    const bool changed = a.lastWidth!=next.w || a.lastHeight!=next.h || a.lastUI!=bool(ui);
    reset=reset || !a.have || index!=a.last+1 || a.previous!=cfg || changed;
    if(split) {
        ResizePass(l,base+(kTablesPerFrame-6)*kTable,clean,resized,grid,next);
        PairExtent(p,next);
    }
    p->Set("DLSSNR.Color",split?resized.resource:clean.resource);
    p->Set("DLSSNR.Output",out.resource);
    p->Set("DLSSNR.Reset",unsigned(reset));
    ModelFillTunables(p,g_nr.model,cfg,mask);
    const int rc=PrivateCall("P2 evaluate", g_nr.core.evaluate, l,a.handle,p,nullptr);
    g_bound={};
    p->Set("DLSSNR.Color",proxy.resource);
    p->Set("DLSSNR.Output",first.resource);
    if(split) PairExtent(p,grid);
    const bool ok=rc==NVSDK_NGX_Result_Success;
    if (ok)
    {
        a.have=a.active=true;a.last=index;a.previous=cfg;a.errors=0;
        a.lastWidth=next.w;a.lastHeight=next.h;a.lastUI=bool(ui);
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
        if(split) {
            c.reserved|=NR_SPLIT_GRID;
            c.modelWidth=next.w; c.modelHeight=next.h;
        }
        c.mode=NR_MODE_LAYERS;
        WriteTable(t,{d,clean,proxy,out,mv,resized,packed},{a.layers.resource,a.layers.format},nullptr);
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
    if (split) LayerBarrier(l,a.resized.resource,read,uav);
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
