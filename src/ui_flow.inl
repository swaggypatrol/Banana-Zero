// All state below lives under the existing NR lock. Only opaque identities,
// copied pixels and numeric frame/recording keys survive a tag function.
struct UIShape {
    unsigned format{},mask{},role{},state{},flags{},known{};
    bool operator==(const UIShape&) const = default;
};
struct UITrial {
    Buffer read;
    uint64_t marker{};
    unsigned seq{},frame{},role{},mask{},format{},count{},known{};
    unsigned generation{};
    UIShape shape{};
    bool waiting{},complete{},wrote{},diagnostic{};
};
struct UIFlow {
    UITrial test;
    LateScope key{};
    uint64_t epoch{};
    unsigned serial{},w{},h{},mode{},request{},owner{},feature{},seen{},paired{},ended{},closed{},issues{},lastPair{};
    unsigned role{},stage{},hudCount{},uiCount{},order{};
    unsigned generation{},evidence{},lastEnd{},recoverAfter{},applied{},runs{},drops{},nextSample{},lastGood{};
    unsigned writtenTests{},changedTests{},channels{};
    uint64_t checkedUI{},checkedPeaks{},changedScene{},errors{};
    UIShape shape{};
    Texture scene{},depth{},motion{};
    UIWork work{};
    uintptr_t sceneId{},maskId{};
    DXGI_FORMAT color{},alpha{};
    bool watching{},sample{},invalid{},on{},found{},preview{},previous{},ready{};
    Evaluation eval{};
};
UIFlow uic;
void UIShutdown()
{
    uiEndInterest.store(nullptr);
    const auto& u=uic;
    if(u.paired)Log("UI totals: pairs=%u endpoints=%u nativeCalls=%u drops=%u sampled=%u visible=%u changed=%llu nearOpaque=%llu high=%llu errors=%llu",
        u.paired,u.ended,u.applied,u.drops,u.writtenTests,u.changedTests,u.changedScene,u.checkedUI,u.checkedPeaks,u.errors);
    DropBuffer(&uic.test.read);
    uic={};
}
unsigned UIEncoding(DXGI_FORMAT f)
{
    switch(ViewFormat(f))
    {
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 1;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: return 3;
    default:return 0;
    }
}
DXGI_FORMAT UIMaskFormat(DXGI_FORMAT f,unsigned role)
{
    if(role==69)
    {
        if(f==DXGI_FORMAT_R8_TYPELESS || f==DXGI_FORMAT_R8_UNORM) return DXGI_FORMAT_R8_UNORM;
        if(f==DXGI_FORMAT_R16_UNORM||f==DXGI_FORMAT_R16_FLOAT||f==DXGI_FORMAT_R32_FLOAT) return f;
    }
    return role==23 && UIEncoding(f) ? ViewFormat(f) : DXGI_FORMAT_UNKNOWN;
}
void UIInvalidate(const char* reason)
{
    auto& u=uic;
    uiEndInterest.store(nullptr);
    if (u.on || u.previous || u.lastPair==u.serial)
    {
        uiInfo={LogClock(),0,u.owner,reason};
        lateInfo=uiInfo;
    }
    if(u.on || u.previous)
    {
        if(++u.drops<=10 || u.drops%60==0)Log("UI fallback: %s (serial=%u, drops=%u)",reason,u.serial,u.drops);
        NoteReset(kResetEncode);
        u.recoverAfter=direct.serial+90;
        LateNote(reason);
    }
    u.ready=u.on=u.watching=u.previous=false;
    ++u.generation;
    u.lastEnd=u.runs=u.evidence=u.stage=0;
    u.nextSample=direct.serial;
    u.shape={};
    u.eval={};
}
bool UIVersion()
{
    const auto& m=g_nr.model;
    return m.major==310 && !m.revision && ((m.minor==8 && (m.build==0 || m.build==2)) ||
           (m.minor==9 && m.build==16));
}
bool UISupport(DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{fmt};
    constexpr UINT rw=D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD|D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    return SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support)) &&
           (support.Support2 & rw)==rw;
}
void UICollect()
{
    auto& t=uic.test;
    if(!t.waiting || !Landed(t.marker))return;
    t.waiting=false;
    if(!t.complete || t.generation!=uic.generation)return;
    const auto k=UiPixels::Measure(t.read.mapped,DXGI_FORMAT(t.format),DXGI_FORMAT(t.mask),t.role==69,
                                   t.wrote,false,t.diagnostic);
    ++t.count;
    if(t.count<=10 || t.wrote || t.count%20==0 || k.alphaError || k.solidErrors || k.peakErrors)
    Log("UI pixels: serial=%u frame=%u test=%u known=%u shape=%u/%u role=%u span=%u-%u clear=%u match=%u tiles=%u translucent=%u diff=%u opaque=%u diff=%u bad=%u mean=%.6f/%.6f applied=%u changed=%u alphaErr=%u uiErr=%u midChange=%u bright=%u brightErr=%u nearOpaque=%u solidErr=%u",
     t.seq,t.frame,t.count,t.known,t.format,t.mask,t.role,k.zero?k.dark:0,k.bright,k.zero,k.clean,k.busyTiles,k.semi,k.middle,k.opaque,k.inside,k.bad,
     k.diff/std::max(1u,k.zero),k.uiDiff/std::max(1u,k.opaque),unsigned(t.wrote),k.changed,k.alphaError,k.protectedUI,k.protectedMid,k.peaks,k.peakErrors,k.solid,k.solidErrors);
    auto& u=uic;
    if(t.wrote)
    {
        ++u.writtenTests;
        u.changedTests+=k.changed>0;
        u.changedScene+=k.changed;
        u.checkedUI+=k.solid;u.checkedPeaks+=k.peaks;
        u.errors+=k.alphaError+k.solidErrors+k.peakErrors;
    }
    if(t.wrote && (k.alphaError || k.solidErrors || k.peakErrors))
    {
        UIInvalidate("display invariant failed");
        return;
    }
    constexpr unsigned n=UiPixels::patches*UiPixels::edge*UiPixels::edge;
    const bool enough=k.zero>=n/4 && k.busyTiles>=UiPixels::patches/3;
    const bool consistent=UiPixels::Consistent(k,u.ready);
    const bool informative=enough && k.bright>k.dark+40 && (k.inside>=24 || k.middle>=64);
    if (consistent && k.clean*100<k.zero*99)
    {
        // Recheck a marginal pair sooner, without re-routing through RR.
        u.nextSample=direct.serial+30;
        Log("UI local guard: serial=%u clear=%u mismatch=%u",t.seq,k.zero,k.zero-k.clean);
    }
    if(!consistent || (!enough && !u.ready))
    {
        UIInvalidate("Scene and UI pixels disagree");
        u.nextSample=direct.serial+24;
        return;
    }
    // A loading fade, completely opaque overlay or a blank menu cannot
    // qualify. During an established run the per-frame GPU check bypasses it.
    if(!enough || (!informative && !u.ready))return;
    if(informative || (u.ready && consistent))u.lastGood=t.seq;
    if(u.ready)return;
    if(u.shape!=t.shape){u.evidence=0;u.shape=t.shape;}
    if(++u.evidence<3)return;
    const auto fmt=DXGI_FORMAT(t.format);
    u.stage=UIEncoding(fmt);
    u.ready=u.stage && UISupport(ViewFormat(fmt)) && UIVersion();
    Log("UI verification: serial=%u verified=%u evidence=%u transfer=%u role=%u state=%u flags=%u known=%u",
        t.seq,unsigned(u.ready),u.evidence,u.stage,t.role,u.shape.state,u.shape.flags,t.known);
}
bool UIAlloc(const Frame& f)
{
    auto& u=uic;
    const auto fmt=ViewFormat(DXGI_FORMAT(u.shape.format));
    const auto mask=UIMaskFormat(DXGI_FORMAT(u.shape.mask),u.shape.role);
    const auto& ds=f.depthDesc;
    const auto& mv=f.motionDesc;
    if(!f.depth || !f.motion || ds.MipLevels!=1 || mv.MipLevels!=1 ||
       DepthView(ds.Format,g_nr.typedDepth)==DXGI_FORMAT_UNKNOWN || MotionView(mv.Format)==DXGI_FORMAT_UNKNOWN ||
       !mask || !fmt || !NrNgx::SingleImage(ds) || !NrNgx::SingleImage(mv))return false;
    // Clone the entire depth plane including any padding around the viewport.
    bool failed=false;
    const auto flags=(ds.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        ds.Format==DXGI_FORMAT_R32G8X24_TYPELESS || ds.Format==DXGI_FORMAT_R24G8_TYPELESS ?
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
    return EnsureGuide(&u.depth,ds.Format,unsigned(ds.Width),ds.Height,&failed,"UI depth",flags,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
           LateImage(u.motion,mv.Format,unsigned(mv.Width),mv.Height,false) &&
           LateImage(u.scene,fmt,u.w,u.h,true) &&
           LateImage(u.work.original,fmt,u.w,u.h,false) &&
           LateImage(u.work.coverage,mask,u.w,u.h,false) &&
           LateImage(u.work.packed,DXGI_FORMAT_R16G16B16A16_FLOAT,u.w,u.h,true) &&
           LateImage(u.work.check,DXGI_FORMAT_R16G16B16A16_FLOAT,1,1,true);
}
bool UIBegin(ID3D12GraphicsCommandList* list,const ListState& game,const Evaluation& input,const NrSource& source,bool preview)
{
    auto& u=uic;
    uiEndInterest.store(nullptr);
    if(u.on)UIInvalidate("UI or display endpoint lost");
    UICollect();
    const auto& f=input.frame;
    if(!currentSL.valid || currentSL.command!=list || !game.epoch || f.reset || !direct.serial || u.errors ||
       !g_nr.markers.resource || FreezeActive()||FreezeWanted()|| nativeNR.load() || f.width<512 || f.height<320 ||
       list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        if(u.watching || u.ready || u.on)UIInvalidate("frame not eligible");
        return false;
    }
    if(u.watching && (u.key.frame+1!=currentSL.frame || u.key.viewport!=currentSL.viewport ||
       u.serial+1!=direct.serial || u.owner!=source.id || u.feature!=source.feature || u.w!=f.width ||
       u.h!=f.height || u.invalid || u.request!=input.settings.lateNR || (u.ready && direct.serial-u.lastGood>540)))
        UIInvalidate("Source or UI inputs changed");
    u.on=u.found=u.invalid=u.sample=false;
    u.key=currentSL;u.epoch=game.epoch;u.serial=direct.serial;u.request=input.settings.lateNR;
    u.mode=u.request==kStageAuto ? u.stage : u.request;
    u.owner=source.id;u.feature=source.feature;u.preview=preview;
    u.w=f.width;u.h=f.height;u.role=u.order=u.channels=0;u.sceneId=u.maskId=0;
    u.alpha=u.color=DXGI_FORMAT_UNKNOWN;
    u.watching=true;
    ++u.seen;
    if(!u.ready)return false;
    auto reason=DisplayGate(u.request,u.stage,DXGI_FORMAT(u.shape.format),u.w,u.h);
    if(!reason && u.recoverAfter && int32_t(u.serial-u.recoverAfter)<0) reason="Waiting for stable UI tags";
    lateInfo={LogClock(),u.stage,u.owner,reason};
    if(reason) {
        uiInfo=lateInfo;
        if(u.previous){NoteReset(kResetEncode);u.previous=false;}
        return false;
    }
    if(u.lastEnd+1!=u.serial || !UIAlloc(f))
    {
        UIInvalidate("guide or texture unavailable");
        return false;
    }
    u.eval=input;
    Frame& copy=u.eval.frame;
    copy.output=copy.depth=copy.motion=copy.exposure=nullptr;
    copy.exposureDesc={};copy.exposureView=DXGI_FORMAT_UNKNOWN;
    copy.preExposure=1.f;
    copy.havePreExposure=copy.inputs.preExposure=copy.inputs.texture=copy.inputs.badTexture=false;
    constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto dst=D3D12_RESOURCE_STATE_COPY_DEST;
    LateBarrier(list,u.depth.resource,read,dst);
    Clone(list,f.depth,u.depth);
    LateBarrier(list,u.motion.resource,read,dst);
    Clone(list,f.motion,u.motion);
    copy.depth=u.depth.resource;copy.motion=u.motion.resource;
    copy.depthDesc=copy.depth->GetDesc();copy.motionDesc=copy.motion->GetDesc();
    u.on=true;
    return true;
}
bool UIMatch(ID3D12GraphicsCommandList* list)
{
    const auto& u=uic;
    return u.watching && !u.invalid && !u.found && u.serial==direct.serial && list==u.key.command &&
      u.epoch && u.epoch==ListStateEpochIfTracked(list) && u.owner==g_nr.sourceId.load();
}
void UITiles(ID3D12GraphicsCommandList* list,ID3D12Resource* image,D3D12_RESOURCE_STATES from,unsigned which)
{
    using namespace UiPixels;
    auto& u=uic;
    auto& t=u.test;
    D3D12_TEXTURE_COPY_LOCATION src{},dest{};
    src.pResource=image;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dest.pResource=t.read.resource;dest.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dest.PlacedFootprint.Footprint={image->GetDesc().Format,edge,edge,1,pitch};
    LateBarrier(list,image,from,D3D12_RESOURCE_STATE_COPY_SOURCE);
    for(unsigned j=0;j<patches;++j)
    {
        const auto seed=t.seq*1664525u+j*1013904223u;
        const unsigned x=(j%cols)*u.w/cols+(seed>>16)%(u.w/cols-edge);
        const unsigned y=(j/cols)*u.h/rows+((seed^(seed>>13))*31u)%(u.h/rows-edge);
        D3D12_BOX box{x,y,0,x+edge,y+edge,1};
        dest.PlacedFootprint.Offset=bytes*which+block*j;
        list->CopyTextureRegion(&dest,0,0,0,&src,&box);
    }
    LateBarrier(list,image,D3D12_RESOURCE_STATE_COPY_SOURCE,from);
    t.marker=g_nr.recordings;
    t.waiting=MarkRecording(list);
    if(!t.waiting){u.invalid=true;Off("native UI readback marker unavailable");}
}
bool UIResource(ID3D12Resource* r,const D3D12_RESOURCE_DESC& d)
{
    if(!NrNgx::SingleImage(d) || d.MipLevels!=1 || d.Width!=uic.w || d.Height!=uic.h ||
       (d.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || !UiPixels::Bpp(d.Format))return false;
    ID3D12Device* device{};
    if(FAILED(r->GetDevice(IID_PPV_ARGS(&device)))||!device)return false;
    const bool ok=device==g_nr.device;
    device->Release();return ok;
}
// A valid-until-present tag must stay immutable. Copy it inside the public
// call. Only the verified final target is ever written, before its transition.
void UICopy(ID3D12GraphicsCommandList* l,ID3D12Resource* image,D3D12_RESOURCE_STATES state,
            const Texture& local,D3D12_RESOURCE_STATES localState,bool write=false)
{
    constexpr auto src=D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto dst=D3D12_RESOURCE_STATE_COPY_DEST;
    LateBarrier(l,image,state,write?dst:src);
    LateBarrier(l,local.resource,localState,write?src:dst);
    D3D12_TEXTURE_COPY_LOCATION a{},b{};
    a.pResource=image;b.pResource=local.resource;
    a.Type=b.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    if(write)l->CopyTextureRegion(&a,0,0,0,&b,nullptr);
    else l->CopyTextureRegion(&b,0,0,0,&a,nullptr);
    LateBarrier(l,local.resource,write?src:dst,localState);
    LateBarrier(l,image,write?dst:src,state);
}
void UIOnTag(const UITagSample& t)
{
    auto& u=uic;
    if(!u.watching || t.frame!=u.key.frame || t.viewport!=u.key.viewport || t.list!=u.key.command)return;
    auto* l=static_cast<ID3D12GraphicsCommandList*>(t.list);
    if(!UIMatch(l))return;
    const bool scene=t.role==2;
    if(!t.image || t.invalid)
    {
        if(t.invalid || (scene ? u.sceneId!=0 : u.role==t.role))u.invalid=true;
        return;
    }
    // DLSS-G permits both UI representations. Prefer the independent alpha
    // when present, also if the game submits the RGBA layer first.
    if(!scene)
    {
        const unsigned bit=t.role==69?1u:2u;
        if(u.channels&bit){u.invalid=true;return;}
        u.channels|=bit;
        if(t.role==23 && (u.role==69 || (u.ready && u.shape.role==69)))return;
        if(t.role==69 && u.role==23 && !u.ready)u.maskId=0;
    }
    const unsigned at=scene?++u.hudCount:++u.uiCount;
    const auto d=t.image->GetDesc();
    if(at<=4||at%600==0)Log("UI input: role=%u serial=%u frame=%u count=%u batchIndex=%u state=%u format=%u flags=%u size=%ux%u extent=%ux%u",
      t.role,u.serial,t.frame,at,u.order,t.state,unsigned(d.Format),unsigned(d.Flags),unsigned(d.Width),d.Height,t.width,t.height);
    if(!UIResource(t.image,d) || (t.width && t.width!=u.w) || (t.height && t.height!=u.h) ||
       (scene?!UIEncoding(d.Format):!UIMaskFormat(d.Format,t.role)) ||
       (u.ready && (scene ? unsigned(d.Format)!=u.shape.format : unsigned(d.Format)!=u.shape.mask || t.role!=u.shape.role)) ||
       (t.state!=4 && t.state!=8 && t.state!=64 && t.state!=128 && t.state!=192 && t.state!=2048) ||
       (scene?u.sceneId!=0:u.maskId!=0)){u.invalid=true;return;}
    if(!u.order++)
    {
        // A game with only HUD-less colour pays no recurring readback cost.
        u.sample=u.lastPair && u.lastPair+1==u.serial && !u.test.waiting &&
                 (int32_t(u.serial-u.nextSample)>=0 || (u.on && u.runs<2));
        if(u.sample)
        {
            if(!u.test.read.resource && !MakeBuffer(&u.test.read,D3D12_HEAP_TYPE_READBACK,UiPixels::bytes*4,"UI validation")){u.invalid=true;return;}
            u.test.complete=u.test.wrote=false;
            u.test.seq=u.serial;u.test.frame=t.frame;
            u.test.generation=u.generation;
            u.nextSample=u.serial+(u.ready ? 180u:5u);
        }
    }
    if(scene){
        u.sceneId=reinterpret_cast<uintptr_t>(t.image);u.color=d.Format;
    }else{
        u.maskId=reinterpret_cast<uintptr_t>(t.image);u.alpha=d.Format;u.role=t.role;
    }
    if(u.sample)UITiles(l,t.image,D3D12_RESOURCE_STATES(t.state),scene?0:1);
    if(u.on && !u.invalid)
        UICopy(l,t.image,D3D12_RESOURCE_STATES(t.state),scene?u.scene:u.work.coverage,
               scene?D3D12_RESOURCE_STATE_UNORDERED_ACCESS:D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if(!u.invalid && u.sceneId && u.maskId && u.sceneId!=u.maskId){
        if(u.lastPair!=u.serial)++u.paired;
        u.lastPair=u.serial;
        uiEndInterest.store(l);
    }
}
void UIEndCandidate(ID3D12GraphicsCommandList* l,ID3D12Resource* image,D3D12_RESOURCE_STATES before)
{
    auto& u=uic;
    if(!UIMatch(l))return;
    const auto d=image->GetDesc();
    const bool sameSize=d.Width==u.w&&d.Height==u.h;
    if(u.issues++<12||u.paired%900==0)Log("UI end: seq=%u n=%u state=%u fmt=%u flags=%u size=%ux%u known=%u sizeMatch=%u",
        u.serial,u.paired,unsigned(before),unsigned(d.Format),unsigned(d.Flags),unsigned(d.Width),d.Height,unsigned(KnownPresentationImage(image)),unsigned(sameSize));
    if(!sameSize || ViewFormat(d.Format)!=ViewFormat(u.color) || !UIResource(image,d) ||
       (d.Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)==0 ||
       uintptr_t(image)==u.maskId || uintptr_t(image)==u.sceneId)return;
    const bool known=KnownPresentationImage(image);
    // FG wrappers can expose a virtual backbuffer. Permit only its final
    // RT->PRESENT shape and require independent pixel confirmation.
    if(!known && before!=D3D12_RESOURCE_STATE_RENDER_TARGET)return;
    uiEndInterest.store(nullptr);
    u.found=true;
    ++u.ended;
    const UIShape shape{unsigned(u.color),unsigned(u.alpha),u.role,unsigned(before),unsigned(d.Flags),unsigned(known)};
    if(u.ready && u.shape!=shape){UIInvalidate("display endpoint changed");return;}
    u.lastEnd=u.serial;
    if(u.sample)
    {
        u.test.known=unsigned(known);u.test.shape=shape;
        u.test.format=unsigned(u.color);
        u.test.mask=unsigned(u.alpha);
        u.test.role=u.role;
        UITiles(l,image,before,2);
        u.test.complete=!u.invalid;
    }
    if(!u.ready)
    {
        if (u.errors || !UIVersion()) uiInfo={LogClock(),0,u.owner,"UI correction unsupported"};
        else if(!u.nextSample || int32_t(u.nextSample-u.serial)<20)
            uiInfo={LogClock(),0,u.owner,"Checking UI and scene pixels"};
        if(uiInfo.owner==u.owner && uiInfo.reason) lateInfo=uiInfo;
    }
    else if (const char* denial=DisplayGate(u.request,u.stage,d.Format,u.w,u.h,image))
    {
        lateInfo={LogClock(),u.stage,u.owner,denial};
        if (u.on) UIInvalidate(denial);
        return;
    }
    if(!u.on || u.invalid)return;
    ListState game{};
    const char* why=nullptr;
    if(!ListStateCapture(l,&game,&why) || game.epoch!=u.epoch)
    {
        if(why && u.drops<6)Log("UI list: %s",why);
        UIInvalidate("cannot restore current list state");
        return;
    }
    constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    UICopy(l,image,before,u.work.original,read);
    Frame& f=u.eval.frame;
    Settings& settings=u.eval.settings;
    f.output=u.scene.resource;
    f.outputDesc=f.output->GetDesc();
    f.baseX=f.baseY=0;
    f.hdr=u.mode!=3;
    f.displayFlags=u.mode==1 ? NR_FLAG_LATE_PQ : u.mode==2 ? NR_FLAG_LATE_SCRGB : 0;
    settings.inputType=InputType::Auto;
    settings.whiteSource=WhiteSource::Manual;
    settings.whiteEV=std::log2(203.0f/80.0f);
    u.work.red=u.role==69;
    if(!u.previous)NoteReset(kResetEncode);
    const auto completed=g_nr.frames.load();
    u.work.companion=StartFG(l,u.serial,settings,u.color,u.w,u.h,u.sceneId,u.maskId,uintptr_t(image));
    Run(l,f,settings,u.feature,u.preview,&u.work);
    const bool ok=g_nr.frames.load()!=completed;
    EndFG(l,u.work.companion,ok);
    u.work.companion=nullptr;
    if(ok)
    {
        UICopy(l,image,before,u.scene,uav,true);
        if(u.sample){
            UITiles(l,image,before,3);
            u.test.diagnostic=settings.compare || settings.showSky || LogClock()<g_nr.badgeUntil;
            u.test.wrote=true;
            u.test.complete=!u.invalid;
        }
        u.eval.lateStage=u.mode;u.eval.uiRole=u.role;
        u.previous=true;
        ++u.applied;
        if(++u.runs==1 || u.runs%600==0)
            Log("UI native: applied=%u serial=%u frame=%u viewport=%u %ux%u %s role=%u mask=%u known=%u UICorrection=1 split=%u at %.1f binding=%s",
                u.applied,u.serial,u.key.frame,u.key.viewport,u.w,u.h,u.mode==1?"HDR10 PQ":u.mode==2?"scRGB":"SDR",
                u.role,unsigned(u.alpha),unsigned(known),unsigned(settings.compare),double(settings.compareSplit),
                g_nr.modelWidth!=u.w || g_nr.modelHeight!=u.h ? "DLSSNR.UI (scaled)" :
                u.work.red && (u.work.coverage.format==DXGI_FORMAT_R8_UNORM || u.work.coverage.format==DXGI_FORMAT_R16_FLOAT) ?
                "DLSSNR.UIAlpha" : "DLSSNR.UI");
    }
    ListStateRestore(l,game);
    if(!MarkRecording(l))Off("no completion marker for native UI");
    PublishStatus(u.eval,u.feature,kSkipNone);
    f.output=f.depth=f.motion=nullptr;
    if(!ok)UIInvalidate("NR evaluation failed; display untouched");
    u.on=false;
}
void UICloseList(ID3D12GraphicsCommandList* l)
{
    if(!UIMatch(l))return;
    if(++uic.closed<=8 || uic.closed%60==0) Log("UI closed: seq=%u matched=%u found=%u misses=%u",uic.serial,uic.paired,uic.ended,uic.closed);
}
