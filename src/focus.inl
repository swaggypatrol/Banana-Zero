// Included next to Run. Search replays one clean, encoded scene, with its
// depth and optional control mask. Never submit a trial to the live handles,
// range histogram, preview, HUD or frame generator.
using FocusPhase = NrBudget::Phase;
struct FocusPool
{
    NVSDK_NGX_Handle* handles[3]{}; // P1, P2 matching P1, optional alternate P2
    Texture frozen{},depth{},motion{},mask{},proxy{},first{},next{},bands{},resized{};
    unsigned preset{};
    uint64_t used{};
};
struct FocusState
{
    FocusPool pool{};
    Buffer samples{},read{};
    NrFocus::Search search{};
    NrBudget::FocusStatus status{};
    FocusPhase failure{};
    uint64_t recording{},lastTick{};
    unsigned ticket{},age{},iteration{},tag{};
    bool automatic{},inFlight{},discard{},capturedNow{},dual{};
    Frame guides{}; // no borrowed resources
    ModelSettings first{},next{};
    ModelSkyMask sky{false,0.f,0.f}; // FocusCapture fills all fields before replay.
    float detail{},light{},timings[3+NrFocus::extra]{},encode[3]{},firstTime[3]{};
} focus;

void RetireFocus()
{
    auto& a=focus.pool;
    ID3D12Resource* input[]={a.frozen.resource,a.depth.resource,a.motion.resource,a.mask.resource};
    ID3D12Resource* outputs[]={a.proxy.resource,a.first.resource,a.next.resource,a.bands.resource};
    Park(a.handles[0],input,4);
    Park(a.handles[1],outputs,4);
    Park(a.handles[2],&a.resized.resource,1);
    a={};
}
void CancelFocus()
{
    RetireFocus();
    focus.status={};
    focus.failure={};
    focus.discard=focus.inFlight; // don't overwrite the shared readback until its marker lands
}

// The game may load us through its own dxgi.dll, so query only the native
// module already mapped by D3D12. Missing budget information fails closed.
bool FocusRoom(const Frame& f,bool dual,const D3D12_RESOURCE_DESC& d,bool& mixed)
{
    wchar_t path[MAX_PATH]{};
    const auto length=GetSystemDirectoryW(path,MAX_PATH);
    if(!length || length>=MAX_PATH-10) return false;
    wcscat_s(path,L"\\dxgi.dll");
    HMODULE dxgi=GetModuleHandleW(path);
    if(!dxgi) return false;
    auto create=reinterpret_cast<decltype(&CreateDXGIFactory2)>(GetProcAddress(dxgi,"CreateDXGIFactory2"));
    IDXGIFactory4* factory{};
    if(!create || FAILED(create(0,IID_PPV_ARGS(&factory)))) return false;
    IDXGIAdapter3* adapter{};
    const auto result=factory->EnumAdapterByLuid(g_nr.device->GetAdapterLuid(),IID_PPV_ARGS(&adapter));
    factory->Release();
    if(FAILED(result)) return false;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    const auto hr=adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&info);
    adapter->Release();
    if(FAILED(hr)) return false;
    constexpr uint64_t mb=1024*1024;
    const uint64_t area=uint64_t(f.width)*f.height;
    const uint64_t minimum=area*128;
    const uint64_t feature=g_nr.modelStats.bytes>minimum ? g_nr.modelStats.bytes : minimum;
    const uint64_t need=(dual?2:1)*feature+(dual?56:32)*area+
        d.Width*d.Height*8+uint64_t(f.motionWidth)*f.motionHeight*4+
        uint64_t(f.guideWidth)*f.guideHeight*8+256*mb;
    const auto free=info.Budget>info.CurrentUsage?info.Budget-info.CurrentUsage:0;
    // Reserve the alternate private history and room for a live feature on
    // promotion. A tight card can still compare grids with the same weights.
    mixed=mixed && free>=need+2*feature;
    Log("NR focus: free=%llu MiB reserve=%llu MiB mixed=%u",free/mb,need/mb,unsigned(mixed));
    return need<=free;
}

constexpr unsigned focusBase=(kTablesPerFrame-5)*kTable;
constexpr auto focusRead=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto focusWrite=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

FocusPhase PrepareFocus(ID3D12GraphicsCommandList* l,const Frame& f,const Settings& s,
                        ID3D12Resource* depth,const Texture* mask)
{
    auto& r=focus;
    auto& a=r.pool;
    const auto d=depth->GetDesc();
    if(!g_nr.queries || !f.motionWidth || !f.motionHeight ||
       d.SampleDesc.Count!=1 || d.DepthOrArraySize!=1) return FocusPhase::Failed;
    const auto format=DepthView(d.Format,g_nr.typedDepth);
    if(format==DXGI_FORMAT_UNKNOWN) return FocusPhase::Failed;
    // Reuse a recent allocation across successive mouse releases. Reset both
    // histories at each new size, including the first native measurement.
    if(a.handles[0])
    {
        if(a.preset==g_nr.createdPreset && a.frozen.width==f.width && a.frozen.height==f.height &&
           a.motion.width==f.motionWidth && a.motion.height==f.motionHeight &&
           a.depth.width==d.Width && a.depth.height==d.Height && a.depth.format==format &&
           bool(a.handles[1])==r.dual && bool(a.mask.resource)==bool(mask) &&
           (!mask || (a.mask.width==mask->width && a.mask.height==mask->height && a.mask.format==mask->format)))
        {
            LayerBarrier(l,a.depth.resource,focusRead,D3D12_RESOURCE_STATE_COPY_DEST);
            if(mask) LayerBarrier(l,a.mask.resource,focusRead,D3D12_RESOURCE_STATE_COPY_DEST);
            LayerBarrier(l,a.frozen.resource,focusRead,focusWrite);
            LayerBarrier(l,a.motion.resource,focusRead,focusWrite);
            if(!a.handles[2]) r.search.DropMixed();
            return FocusPhase::Testing;
        }
        RetireFocus();
    }
    if(g_nr.creates>=kMaxCreates-5) return FocusPhase::Failed;
    bool mixed=r.dual && r.search.allowMixed;
    if(!FocusRoom(f,r.dual,d,mixed)) return FocusPhase::NoMemory;
    if(!mixed) r.search.DropMixed();
    auto image=[&](Texture& t,const char* what) {
        return MakeTexture(&t,DXGI_FORMAT_R16G16B16A16_FLOAT,f.width,f.height,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,focusWrite,what);
    };
    if(!image(a.frozen,"focus scene") || !image(a.proxy,"focus proxy") || !image(a.first,"focus P1") ||
       !image(a.next,"focus P2 / reconstruction") ||
       (r.dual && (!image(a.bands,"focus layers") || !image(a.resized,"focus P2 input"))) ||
       !MakeTexture(&a.depth,format,unsigned(d.Width),d.Height,D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_COPY_DEST,"focus depth") ||
       !MakeTexture(&a.motion,DXGI_FORMAT_R16G16_FLOAT,f.motionWidth,f.motionHeight,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,focusWrite,"focus motion") ||
       (mask && !MakeTexture(&a.mask,mask->format,mask->width,mask->height,D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_COPY_DEST,"focus mask")) ||
       (!r.samples.resource && !MakeBuffer(&r.samples,D3D12_HEAP_TYPE_DEFAULT,
                                            NR_FOCUS_SCORES+NR_FOCUS_BYTES,"focus errors")) ||
       (!r.read.resource && !MakeBuffer(&r.read,D3D12_HEAP_TYPE_READBACK,NR_FOCUS_BYTES+32,"focus totals")))
        return FocusPhase::NoMemory;
    a.preset=g_nr.createdPreset;
    ModelSettings cfg=s.model;
    cfg.preset={true,g_nr.createdPreset};
    for(unsigned i=0;i<(mixed?3u:r.dual?2u:1u);++i)
    {
        if(i==2) cfg.preset={true,3u-g_nr.budget.profile.testedPreset};
        ModelFillCreate(g_nr.createParams,f.width,f.height,cfg);
        NVSDK_NGX_Handle* h{};
        ++g_nr.creates;
        const int rc=PrivateCall("focus create", g_nr.core.create, l,kFeatureNR,g_nr.createParams,&h);
        g_bound={};
        if(rc!=NVSDK_NGX_Result_Success || !h || h==g_nr.handle || h==g_nr.otherPreset ||
           h==second.handle || h==second.other || h==a.handles[0] || h==a.handles[1])
        {
            Log("NR focus: independent history %u unavailable (0x%08X)",i+1,unsigned(rc));
            if(i==2) { r.search.DropMixed(); break; }
            return FocusPhase::Failed;
        }
        a.handles[i]=h;
    }
    return FocusPhase::Testing;
}

void FocusFinish(FocusPhase phase)
{
    auto& r=focus;
    auto& b=g_nr.budget;
    const auto& p=b.profile;
    const unsigned winner=phase==FocusPhase::Locked?r.search.Select():0;
    const auto planned=p.Grid(p.Choose(b.applied));
    NrBudget::Size result=planned;
    NrBudget::Size next{};
    unsigned preset=0;
    if(phase==FocusPhase::Locked)
    {
        for(unsigned i=0;i<r.search.count;++i) {
            const auto& t=r.search.trials[i];
            Log("NR focus %u: %ux%u GPU=%.3f cost=%.3f rgb=%.6f edge=%.6f drift=%.6f score=%.6f",
                i,t.grid.w,t.grid.h,double(t.ms),double(r.search.Cost(i)),double(t.rgb),double(t.edge),
                double(t.drift),double(t.loss));
            if(r.dual) Log("NR focus pair %u: P1=%u@%ux%u P2=%u@%ux%u",
                i,p.testedPreset,t.grid.w,t.grid.h,t.preset,t.second.w,t.second.h);
        }
        // Over budget even at the minimum? Pick the cheapest observed
        // candidate, but report the miss rather than claiming a hard cap.
        unsigned selected=winner;
        if(!selected && r.search.count>1) {
            phase=FocusPhase::NoFit;
            selected=r.search.Cheapest();
            if(!selected) return FocusFinish(FocusPhase::Failed);
        }
        const auto& pick=r.search.trials[selected];
        result=pick.grid;
        if(r.dual) {
            next=pick.second; preset=pick.preset;
            Log("NR focus selected %u: P1=%u@%ux%u P2=%u@%ux%u",selected,
                p.testedPreset,result.w,result.h,preset,next.w,next.h);
        }
        r.status.projected=r.search.Cost(selected);
    }
    else RetireFocus();
    r.discard=r.inFlight;
    r.status.phase=phase;
    r.failure={};
    b.Commit(result,next,preset);
    const char* outcome=phase==FocusPhase::Locked?"locked":phase==FocusPhase::NoFit?"over budget":
        phase==FocusPhase::NoScene?"low contrast":phase==FocusPhase::NoMemory?"VRAM":"unavailable";
    Log("NR focus: %s %ux%u target=%.2f planned=%ux%u estimated=%.3f frames=%u",
        outcome,result.w,result.h,double(b.applied),planned.w,planned.h,double(r.status.projected),r.age);
}

// Called before the live size is chosen. Even on failure, never change the
// size in the middle of a frame. Never wait for the GPU or borrow a fence.
void FocusControl(const Settings& s,float previous)
{
    auto& b=g_nr.budget;
    auto& r=focus;
    const auto ticket=NrBudget::focusRequest.load(std::memory_order_relaxed);
    r.capturedNow=false;
    if(r.inFlight && r.discard && Landed(r.recording)) r.discard=r.inFlight=false;
    if(!b.applied)
    {
        if(r.status.phase!=FocusPhase::Idle) CancelFocus();
        return;
    }
    if(previous!=b.applied || ticket!=r.ticket || s.budgetAuto!=r.automatic)
    {
        if(r.failure!=FocusPhase::Idle) RetireFocus();
        r.ticket=ticket; r.automatic=s.budgetAuto;
        r.age=r.iteration=0;
        r.failure={};
        r.status={};
        r.discard=r.inFlight;
        r.search.Plan(b.profile,b.applied,WantsSecond(s));
        if(!s.budgetAuto || !r.search.count)
        {
            b.Commit(b.profile.Grid(b.profile.Choose(b.applied)));
            if(r.pool.handles[0]) RetireFocus();
            return;
        }
        r.status={FocusPhase::Waiting,0,r.search.count};
    }
    if(r.status.phase!=FocusPhase::Waiting && r.status.phase!=FocusPhase::Testing)
    {
        if(r.pool.handles[0] && g_nr.frame-r.pool.used>120) RetireFocus();
        return;
    }
    if(r.failure!=FocusPhase::Idle) {
        // The same-model controls precede optional trials. If the other
        // network rejects a size, keep the completed baseline measurements.
        if(r.dual && r.search.mixedStart && r.status.done>=r.search.mixedStart) {
            r.search.DropMixed();
            r.status.done=r.status.count=r.search.count;
            RetireFocus();
            return FocusFinish(FocusPhase::Locked);
        }
        return FocusFinish(r.failure);
    }
    if(++r.age>(r.dual?720u:480u)) return FocusFinish(FocusPhase::Failed);
    if(!r.inFlight || r.discard || !Landed(r.recording)) return;
    r.inFlight=false;
    uint64_t ticks[4];
    memcpy(ticks,r.read.mapped+NR_FOCUS_BYTES,sizeof(ticks));
    if(ticks[0]<=r.lastTick || ticks[1]<ticks[0] || ticks[2]<=ticks[1] ||
       ticks[3]<ticks[2] || ticks[3]-ticks[0]>1000.*g_nr.ticksPerMs) return FocusFinish(FocusPhase::Failed);
    r.lastTick=ticks[3];
    if(r.iteration>=NrFocus::repeats-3)
    {
        const unsigned j=r.iteration-(NrFocus::repeats-3);
        r.timings[j]=float(double(ticks[3]-ticks[0])/g_nr.ticksPerMs);
        if(j<3) {
            r.encode[j]=float(double(ticks[1]-ticks[0])/g_nr.ticksPerMs);
            r.firstTime[j]=float(double(ticks[2]-ticks[1])/g_nr.ticksPerMs);
        }
    }
    if(++r.iteration<NrFocus::repeats) return;
    // Compare every image at the same history age. Two extra timing-only
    // iterations help decide a close call without giving it more warm-up
    // in the fidelity metric.
    const float first=NrFocus::Median3(r.timings[0],r.timings[1],r.timings[2]);
    if(r.status.done && r.iteration<NrFocus::repeats+NrFocus::extra && r.search.NearLimit(first)) return;
    unsigned tag{};
    memcpy(&tag,r.read.mapped+NR_FOCUS_POINTS*16,4);
    if(tag!=r.tag) return FocusFinish(FocusPhase::Failed);
    auto& t=r.search.trials[r.status.done];
    if(!NrFocus::Measure(reinterpret_cast<const NrFocus::Patch*>(r.read.mapped),t))
        return FocusFinish(FocusPhase::NoScene);
    t.ms=r.iteration==NrFocus::repeats ? first : Median(r.timings,3+NrFocus::extra);
    if(!r.status.done) {
        r.search.extras=std::fmax(0.f,b.nativeExtras-NrFocus::Median3(r.encode[0],r.encode[1],r.encode[2]));
        r.search.Reprice(b.profile,b.NativeReference()?g_nr.passMs:0.f,
            NrFocus::Median3(r.firstTime[0],r.firstTime[1],r.firstTime[2]));
    }
    r.search.RefinePairs(b.profile,r.status.done);
    r.status.count=r.search.count;
    r.iteration=0;
    if(++r.status.done==r.search.count) FocusFinish(FocusPhase::Locked);
}

void FocusCapture(ID3D12GraphicsCommandList* l,unsigned base,const Frame& f,const Settings& s,
                  NrConstants c,View frame,View exposure,ID3D12Resource* depth,const Texture* mask,
                  ModelSkyMask sky,bool layered)
{
    auto& r=focus;
    if(r.age<4 || r.inFlight) return;
    r.dual=WantsSecond(s);
    if(r.dual && (!layered || !layerMeter.Current().locked || !layerMeter.Current().fade)) {
        if(second.failed || r.age>300) r.failure=FocusPhase::Failed;
        return;
    }
    r.capturedNow=true;
    const auto phase=PrepareFocus(l,f,s,depth,mask);
    if(phase!=FocusPhase::Testing) { r.failure=phase; return; }
    r.status.count=r.search.count;
    auto& a=r.pool;
    a.used=g_nr.frame;
    r.first=s.model;
    r.next=second.previous;
    r.sky=sky;
    r.detail=s.passDetail;
    r.light=s.passLight;
    r.guides=f;
    r.guides.output=r.guides.depth=r.guides.motion=r.guides.exposure=nullptr;
    Clone(l,depth,a.depth);
    if(mask) Clone(l,mask->resource,a.mask);
    const unsigned t=base+focusBase;
    // Re-encode exactly once at full size, even if already on a subrect.
    // This bakes the current exposure and HDR transform into the test frame.
    c.mode=NR_MODE_ENCODE;
    c.flags&=~NR_FLAG_SCALED;
    c.modelWidth=c.width;c.modelHeight=c.height;
    c.stepX=c.stepY=1;
    const View none{};
    WriteTable(t,{frame,none,none,exposure,none,none,none},{a.frozen.resource,a.frozen.format},nullptr);
    Dispatch(l,g_nr.pipeline,t,c,Groups(c.width,8),Groups(c.height,8));
    LayerBarrier(l,a.frozen.resource,focusWrite,focusRead);
    c.mode=NR_MODE_STILL;
    c.width=f.motionWidth; c.height=f.motionHeight;
    WriteTable(t+kTable,{none,none,none,none,none,none,none},{a.motion.resource,a.motion.format},nullptr);
    Dispatch(l,g_nr.pipeline,t+kTable,c,Groups(c.width,8),Groups(c.height,8));
    LayerBarrier(l,a.motion.resource,focusWrite,focusRead);
    r.status.phase=phase;
    Log("NR focus: frozen %ux%u preset=%u passes=%u initialTrials=%u repeats=%u mask=%u",
        f.width,f.height,g_nr.budget.profile.testedPreset,1u+unsigned(r.dual),r.search.count,
        NrFocus::repeats,unsigned(mask!=nullptr));
}

// At most one private step every two live frames. No trial work contributes
// to the ordinary NR timestamps. The timestamp interval excludes scoring.
void FocusReplay(ID3D12GraphicsCommandList* l,unsigned base)
{
    auto& r=focus;
    auto& a=r.pool;
    if(r.capturedNow || r.inFlight || g_nr.frame-a.used<2) return;
    a.used=g_nr.frame;
    const auto& f=r.guides;
    const auto& trial=r.search.trials[r.status.done];
    const auto size=trial.grid;
    const bool split=r.dual && trial.second!=size;
    const bool other=r.dual && trial.preset!=g_nr.budget.profile.testedPreset;
    NrConstants c{};
    c.width=f.width; c.height=f.height;
    c.modelWidth=size.w; c.modelHeight=size.h;
    c.stepX=float(f.width)/size.w; c.stepY=float(f.height)/size.h;
    if(size.w!=f.width || size.h!=f.height) c.flags=NR_FLAG_SCALED;
    c.mode=NR_MODE_ENCODE;
    const unsigned t=base+focusBase,x=Groups(size.w,8),y=Groups(size.h,8);
    const View none{},frozen{a.frozen.resource,a.frozen.format},proxy{a.proxy.resource,a.proxy.format};
    const View first{a.first.resource,a.first.format},next{a.next.resource,a.next.format};
    const View bands{a.bands.resource,a.bands.format};
    const View resized=split?View{a.resized.resource,a.resized.format}:none;
    constexpr unsigned q=kRing*(kTimestamps+2);
    l->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,q);
    WriteTable(t,{frozen,none,none,none,none,none,none},proxy,nullptr);
    Dispatch(l,g_nr.pipeline,t,c,x,y);
    LayerBarrier(l,proxy.resource,focusWrite,focusRead);
    l->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,q+1);
    auto* p=g_nr.evalParams;
    FillEvaluate(p,f,size.w,size.h,a.depth.resource,f.depthBaseX,f.depthBaseY,a.motion.resource,0,0,
                 unsigned(!r.iteration));
    FillMask(p,a.mask.resource?&a.mask:nullptr);
    ModelSetUI(p,{});
    for(unsigned i=0;i<(r.dual?2u:1u);++i)
    {
        if(i && split) {
            ResizePass(l,t+3*kTable,first,resized,size,trial.second);
            PairExtent(p,trial.second);
        }
        auto* result=i?next.resource:first.resource;
        p->Set("DLSSNR.Color",i?(split?resized.resource:first.resource):proxy.resource);
        p->Set("DLSSNR.Output",result);
        ModelFillTunables(p,g_nr.model,i?r.next:r.first,r.sky);
        const int rc=PrivateCall("focus evaluate", g_nr.core.evaluate, l,a.handles[i && other?2:i],p,nullptr);
        g_bound={};
        if(rc!=NVSDK_NGX_Result_Success) {
            Log("NR focus: independent %ux%u P%u failed 0x%08X",size.w,size.h,i+1,unsigned(rc));
            r.failure=FocusPhase::Failed; // park all private resources, no retries on these handles
            return;
        }
        LayerBarrier(l,result,focusWrite,focusRead);
        if(!i) l->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,q+2);
    }
    if(r.dual)
    {
        auto m=c;
        m.mode=NR_MODE_LAYERS;
        m.width=size.w; m.height=size.h;
        if(split) {
            m.reserved|=NR_SPLIT_GRID;
            m.modelWidth=trial.second.w; m.modelHeight=trial.second.h;
        }
        m.guideWidth=f.guideWidth; m.guideHeight=f.guideHeight;
        m.depthBaseX=f.depthBaseX; m.depthBaseY=f.depthBaseY;
        if(f.depthInverted) m.flags|=NR_FLAG_DEPTH_INVERTED;
        if(f.inputs.depth!=NrDepth::None) m.flags|=NR_FLAG_STABLE_DEPTH;
        const View depth{a.depth.resource,a.depth.format};
        WriteTable(t+kTable,{depth,first,proxy,next,none,resized,none},bands,nullptr);
        Dispatch(l,g_nr.pipeline,t+kTable,m,x,y);
        LayerBarrier(l,next.resource,focusRead,focusWrite);
        if(split) LayerBarrier(l,resized.resource,focusRead,focusWrite);
        LayerBarrier(l,bands.resource,focusWrite,focusRead);
        c.reserved|=NR_COMBINE_LAYERS;
        c.outWidth=unsigned(1000.f*r.detail+.5f);
        c.outHeight=unsigned(1000.f*r.light+.5f);
    }
    // Charge the four-tap reconstruction at the actual output resolution.
    // Reuse the P2 output once the layer extractor has finished reading it.
    const bool scoring=r.iteration>=NrFocus::repeats-2 && r.iteration<NrFocus::repeats;
    const bool reconstruct=(c.flags&NR_FLAG_SCALED) && r.iteration>=NrFocus::repeats-3;
    if(scoring || reconstruct) {
        c.mode=NR_MODE_FOCUS;
        WriteTable(t+2*kTable,{frozen,first,proxy,none,none,none,bands},next,scoring?&r.samples:nullptr);
        if(scoring) LayerBarrier(l,r.samples.resource,D3D12_RESOURCE_STATE_COMMON,focusWrite);
    }
    if(reconstruct) {
        c.part=3;
        Dispatch(l,g_nr.pipeline,t+2*kTable,c,Groups(f.width,8),Groups(f.height,8));
        D3D12_RESOURCE_BARRIER barrier;
        UavBarrier(&barrier,next.resource);
        l->ResourceBarrier(1,&barrier);
    }
    l->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,q+3);
    l->ResolveQueryData(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,q,4,r.read.resource,NR_FOCUS_BYTES);
    if(scoring)
    {
        const bool last=r.iteration==NrFocus::repeats-1;
        c.frame=++r.tag;
        c.part=!last?1:r.status.done?2:0;
        Dispatch(l,g_nr.pipeline,t+2*kTable,c,Groups(NR_FOCUS_COLS,8),Groups(NR_FOCUS_ROWS,8));
        if(last) CopyOut(l,r.samples,r.read,0,NR_FOCUS_SCORES,NR_FOCUS_BYTES);
        else LayerBarrier(l,r.samples.resource,focusWrite,D3D12_RESOURCE_STATE_COMMON);
    }
    if(r.dual) LayerBarrier(l,bands.resource,focusRead,focusWrite);
    LayerBarrier(l,first.resource,focusRead,focusWrite);
    LayerBarrier(l,proxy.resource,focusRead,focusWrite);
    r.inFlight=true;
    r.recording=g_nr.recordings;
}
