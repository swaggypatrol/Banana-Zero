// Paired-colour path for frame-tagged D3D12 integrations.
// Everything here is under g_lock. No command, tag, game image, or token is
// carried across SL calls. A recording that does not qualify gets no writes.
struct PairTrial
{
    static constexpr unsigned pitch=256, tile=16, span=pitch*32, points=8;
    Buffer read;
    uint64_t first{}, last{};
    unsigned frame{}, view{}, generation{}, scaledW{}, scaledH{}, serial{};
    DXGI_FORMAT format{};
    bool occupied{}, recorded{}, finished{}, wrote{}, unavailable{};
};
struct PairFlow
{
    Evaluation eval{};
    PairTrial trial{};
    unsigned serial{}, owner{}, feature{}, mode{}, width{}, height{}, frame{}, view{}, total{};
    unsigned lastHud{}, lastBack{}, observed{}, accepted{}, batch{}, nextSample{}, generation{}, applied{};
    unsigned outW{}, outH{}, stage{}, lastNotice{}, scopeFrame{}, scopeView{}, recoverAfter{};
    unsigned drops{}, tests{}, exact{}, peakCode{}, protectedPixels{}, changedPeaks{}, alphaErrors{};
    bool scoped{};
    DXGI_FORMAT format{};
    bool eligible{}, prepared{}, previously{}, preview{}, ready{}, seen{};
} pair;

void PairLose(const char* reason)
{
    if (pair.previously || pair.prepared)
    {
        ++pair.drops;
        pair.recoverAfter=direct.serial+90; // Avoid oscillating in and out on intermittent data.
        NoteReset(kResetEncode);
    }
    pair.observed=pair.accepted=pair.stage=pair.lastHud=pair.lastBack=pair.nextSample=0;
    pair.previously=pair.prepared=pair.ready=false;
    ++pair.generation;
    if (reason)
    {
        lateInfo={LogClock(),0,g_nr.sourceId.load(),nullptr};
        LateNote(reason);
    }
}
void PairCollect();
bool PairPrepare(ID3D12GraphicsCommandList* list, const Evaluation& input, const NrSource& source, bool preview)
{
    using namespace LatePair;
    const auto& f=input.frame;
    const unsigned id=direct.serial;
    pair.eligible=false;
    Begin();
    if (!pair.seen) return false;
    if (id-pair.lastNotice>2)
    {
        PairLose(nullptr);
        pair.seen=false;
        return false;
    }
    PairCollect();
    if (pair.prepared || (pair.lastHud && pair.lastBack!=pair.lastHud))
        PairLose("Incomplete scene and display pair");
    // Read-only trials may continue while the lower priority path runs.
    // LatePrepare grants exactly one of the three routes a write for this frame.
    if (nativeNR.load() || FreezeWanted() || FreezeActive() || list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT ||
        f.reset || !direct.epoch || !id || f.width<256 || f.height<144 || f.width>16384 || f.height>16384)
    {
        if (pair.observed || pair.previously) PairLose(nullptr);
        return false;
    }
    if (source.id!=pair.owner || f.width!=pair.width || f.height!=pair.height ||
        (pair.serial && pair.serial+1!=id) || (pair.lastHud && pair.lastHud+1!=id))
        PairLose(nullptr);
    pair.eligible=true;
    pair.scoped=currentSL.valid;
    pair.scopeFrame=currentSL.frame;
    pair.scopeView=currentSL.viewport;
    pair.serial=id;
    pair.owner=source.id;
    pair.feature=source.feature;
    pair.width=f.width;
    pair.height=f.height;
    const unsigned request=input.settings.lateNR;
    pair.mode=request==kStageAuto ? pair.stage : request;
    pair.preview=preview;
    pair.eval=input;
    auto& copy=pair.eval.frame;
    copy.depth=copy.motion=copy.exposure=copy.output=nullptr;
    copy.exposureDesc={};
    copy.exposureView=DXGI_FORMAT_UNKNOWN;
    copy.preExposure=1.f;
    copy.havePreExposure=copy.inputs.preExposure=copy.inputs.texture=copy.inputs.badTexture=false;
    Begin(id,f.width,f.height);
    const char* reason=pair.ready ? DisplayGate(request,pair.stage,pair.format,pair.outW,pair.outH) : nullptr;
    if (reason) LateNote(reason);
    pair.prepared=pair.ready && pair.stage && !reason && pair.lastBack+1==id && pair.lastHud+1==id &&
                  (!pair.recoverAfter || int32_t(id-pair.recoverAfter)>=0);
    if (!pair.prepared && pair.previously)
    {
        NoteReset(kResetEncode);
        pair.previously=false;
    }
    return pair.prepared;
}
// Sixteen-pixel tiles remain local to the process. A single in-flight
// readback (320 KiB), never a GPU wait. On a lost or stale recording, the
// buffer is not reused until ALL of its users have retired.
bool TrialBegin(bool active)
{
    auto& q=pair.trial;
    if (q.occupied || q.unavailable || int32_t(direct.serial-pair.nextSample)<0) return false;
    if (!q.read.resource && !MakeBuffer(&q.read,D3D12_HEAP_TYPE_READBACK,5*PairTrial::points*PairTrial::span,
                                         "post-tone verification"))
    {
        q.unavailable=true;
        return false;
    }
    q.occupied=true;
    q.recorded=q.finished=q.wrote=false;
    q.generation=pair.generation;
    q.format=pair.format;
    q.frame=pair.frame;
    q.view=pair.view;
    q.serial=direct.serial;
    pair.nextSample=direct.serial+(pair.ready?(active && pair.applied<2 ? 2u:180u):3u);
    return true;
}
void TrialTiles(ID3D12GraphicsCommandList* list,ID3D12Resource* image,unsigned which,unsigned w,unsigned h,
                unsigned tw=16,unsigned th=16)
{
    using Q=PairTrial;
    D3D12_TEXTURE_COPY_LOCATION src{},dst{};
    src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource=image;
    dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.pResource=pair.trial.read.resource;
    dst.PlacedFootprint.Footprint={pair.trial.format,tw,th,1,Q::pitch};
    for(unsigned a=0;a<Q::points;++a)
    {
        const unsigned x=((1+2*(a%4))*w+4)/8-tw/2;
        const unsigned y=((a<4?5u:11u)*h+8)/16-th/2;
        const D3D12_BOX box{x,y,0,x+tw,y+th,1};
        dst.PlacedFootprint.Offset=Q::span*(which*Q::points+a);
        list->CopyTextureRegion(&dst,0,0,0,&src,&box);
    }
}
void TrialPair(ID3D12GraphicsCommandList* list,ID3D12Resource* hud,ID3D12Resource* scene,unsigned which)
{
    constexpr auto rt=D3D12_RESOURCE_STATE_RENDER_TARGET, read=D3D12_RESOURCE_STATE_COPY_SOURCE;
    LateBarrier(list,scene,rt,read);
    TrialTiles(list,hud,which,pair.width,pair.height);
    TrialTiles(list,scene,which+1,pair.width,pair.height);
    LateBarrier(list,scene,read,rt);
}
bool TrialStamp(ID3D12GraphicsCommandList* list, bool last)
{
    auto& q=pair.trial;
    auto& stamp=last?q.last:q.first;
    stamp=g_nr.recordings;
    if (!MarkRecording(list))
    {
        q.unavailable=true;
        Off("verification command list lacks completion markers");
        return false;
    }
    (last?q.finished:q.recorded)=true;
    return true;
}
float PairComponent(const uint8_t* bytes, DXGI_FORMAT format,unsigned component)
{
    // Raw encoded scale, used for correspondence only. Colour conversion is
    // performed separately by the post-tone shader.
    if (format==DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        uint32_t rgb{};
        memcpy(&rgb,bytes,4);
        return float((rgb>>(component*10))&1023)/1023.0f;
    }
    if (format==DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        uint16_t raw{};
        memcpy(&raw,bytes+2*component,2);
        const unsigned power=(raw>>10)&31;
        if (power==31) return NAN;
        const float m=float((raw&1023)+(power?1024:0));
        return std::ldexp(raw&0x8000?-m:m,(power?int(power):1)-25);
    }
    return float(bytes[component])/255.0f;
}
void PairCollect()
{
    using Q=PairTrial;
    auto& q=pair.trial;
    if (!q.occupied || q.unavailable || !q.recorded || !Landed(q.first) || (q.finished && !Landed(q.last))) return;
    q.occupied=false;
    if (!q.finished || q.generation!=pair.generation) return;
    const unsigned pixel=q.format==DXGI_FORMAT_R16G16B16A16_FLOAT?8:4;
    unsigned same{}, verified{}, changed{}, matched{}, peak{}, highlights{}, altered{}, alpha{};
    float first=1.e9f,last=-1.e9f;
    double diffBefore{},diffAfter{};
    auto ptr=[&](unsigned i,unsigned a,unsigned x,unsigned y) {
        return q.read.mapped+Q::span*(i*Q::points+a)+y*Q::pitch+x*pixel;
    };
    constexpr unsigned total=Q::tile*Q::tile*Q::points;
    for(unsigned a=0;a<Q::points;++a)
    {
        double original[3]{},mixed[3]{},final[3]{};
        for(unsigned y=0;y<Q::tile;++y) for(unsigned x=0;x<Q::tile;++x)
        {
            const auto* in=ptr(0,a,x,y);
            const auto* out=q.wrote?ptr(2,a,x,y):in;
            if (!memcmp(in,ptr(1,a,x,y),pixel)) ++same;
            if (!q.wrote || !memcmp(out,ptr(3,a,x,y),pixel)) ++verified;
            const bool moved=memcmp(in,out,pixel)!=0;
            if (moved) ++changed;
            if (q.wrote)
            {
                if (q.format==DXGI_FORMAT_R10G10B10A2_UNORM)
                {
                    uint32_t code{},post{};
                    memcpy(&code,in,4);
                    memcpy(&post,out,4);
                    alpha+=unsigned((code>>30)!=(post>>30));
                    const auto highest=(std::max)((std::max)(code&1023u,(code>>10)&1023u),(code>>20)&1023u);
                    if (highest>peak) peak=highest;
                    // 406 cd/m2 maps to 669.22 on a full-range 10-bit PQ axis.
                    // BT.709 -> BT.2020 is a convex mix, so at least one
                    // working-space channel reaches the preservation floor.
                    if (highest>=670u) { ++highlights; altered+=unsigned(moved); }
                }
                else
                    alpha+=unsigned(memcmp(in+3*pixel/4,out+3*pixel/4,pixel/4)!=0);
            }
            for(unsigned k=0;k<3;++k)
            {
                const float v=PairComponent(in,q.format,k);
                if (v<first) first=v;
                if (v>last) last=v;
                original[k]+=v;
                mixed[k]+=PairComponent(out,q.format,k);
            }
        }
        for(unsigned y=0;y<q.scaledH;++y) for(unsigned x=0;x<q.scaledW;++x)
            for(unsigned k=0;k<3;++k)
                final[k]+=PairComponent(ptr(4,a,x,y),q.format,k);
        double worst{};
        for(unsigned k=0;k<3;++k)
        {
            double base=original[k]/(Q::tile*Q::tile);
            double after=mixed[k]/(Q::tile*Q::tile);
            double observed=final[k]/(q.scaledW*q.scaledH);
            double aerr=std::abs(observed-after);
            if (!std::isfinite(observed) || !std::isfinite(after) || !std::isfinite(base)) worst=1.e9;
            else if (aerr>worst) worst=aerr;
            diffBefore+=std::abs(observed-base);
            diffAfter+=aerr;
        }
        if (worst<=(pixel==4 ? 0.030 : 0.1)) ++matched;
    }
    ++pair.batch;
    const bool varied=last-first>0.02f;
    const bool good=same==total && verified==total && matched>=5 && varied;
    if (pair.batch<=6 || q.wrote || !good)
        if (pair.batch<12 || pair.batch%10==0 || pair.ready)
            Log("SL colour check: frame=%u pre=%u/%u applied=%u post=%u/%u changed=%u back=%u/8 preError=%.6f postError=%.6f varied=%d",
                q.frame,same,total,unsigned(q.wrote),q.wrote?verified:0,total,changed,matched,
                diffBefore/(3*Q::points),diffAfter/(3*Q::points),int(varied));
    if (q.wrote)
    {
        ++pair.tests;
        pair.exact+=unsigned(same==total && verified==total);
        if (peak>pair.peakCode) pair.peakCode=peak;
        pair.protectedPixels+=highlights;
        pair.changedPeaks+=altered;
        pair.alphaErrors+=alpha;
        if (pair.tests<=2 || pair.tests%10==0 || altered || alpha)
            Log("SL colour audit: checks=%u exact=%u alphaError=%u peakCode=%u protected=%u changedPeaks=%u",
                pair.tests,pair.exact,pair.alphaErrors,pair.peakCode,pair.protectedPixels,pair.changedPeaks);
        if (altered || alpha)
        {
            PairLose("HDR or alpha preservation check failed");
            return;
        }
    }
    if (same!=total || verified!=total)
    {
        PairLose("Colour copies disagree; using SR/RR");
        return;
    }
    if (good)
    {
        if (pair.accepted<3) ++pair.accepted;
        pair.ready=pair.accepted>=3 && pair.observed>=6;
    }
    else if (!pair.ready)
    {
        pair.accepted=0;
        pair.nextSample=direct.serial+12;
    }
    // Opaque fades and menus alone do not disqualify an established path.
    else if (varied && matched<3)
        PairLose("Output no longer matches the HUD-less image");
}
// A noncanonical wrapper alone is never enough. Require the live D3D12
// resources, immediate tag state, device, recording, camera, paired transition,
// and a separate display tag, all in the same numbered viewport.
bool PairDescription(ID3D12Resource* r,D3D12_RESOURCE_DESC& d)
{
    if (!r) return false;
    ID3D12Device* device{};
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
    bool good=device==g_nr.device;
    device->Release();
    if (!good) return false;
    d=r->GetDesc();
    return NrNgx::SingleImage(d) && d.MipLevels==1;
}
bool PairOutputFormat(DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{fmt};
    constexpr auto access=D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD|D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    return SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&s,sizeof s)) &&
        (s.Support2&access)==access;
}
void PairBack(const SlInputSample& s, ID3D12GraphicsCommandList* list)
{
    if (pair.lastHud!=direct.serial || !pair.lastHud) return;
    auto* r=static_cast<ID3D12Resource*>(s.back);
    D3D12_RESOURCE_DESC d{};
    if (pair.lastBack==pair.lastHud || pair.frame!=s.frame || pair.view!=s.viewport ||
        s.state!=D3D12_RESOURCE_STATE_COPY_SOURCE || !PairDescription(r,d) ||
        s.width!=d.Width || s.height!=d.Height || d.Format!=pair.format ||
        s.width<pair.width || s.height<pair.height || s.width>pair.width*2 || s.height>pair.height*2 ||
        std::abs(double(s.width)*pair.height-double(s.height)*pair.width)>2.0*(s.width+s.height) ||
        (pair.observed>1 && (s.width!=pair.outW || s.height!=pair.outH)))
        return PairLose("Incompatible or missing display image");
    pair.outW=s.width;
    pair.outH=s.height;
    pair.lastBack=direct.serial;
    auto& q=pair.trial;
    if (q.occupied && !q.finished && q.recorded && !q.unavailable && q.serial==direct.serial &&
        q.generation==pair.generation && q.frame==s.frame && q.view==s.viewport)
    {
        q.scaledW=(16*s.width+pair.width/2)/pair.width;
        q.scaledH=(16*s.height+pair.height/2)/pair.height;
        TrialTiles(list,r,4,s.width,s.height,q.scaledW,q.scaledH);
        TrialStamp(list,true);
    }
}
bool PairGuides(const SlInputSample& s,const LatePair::Camera& cam,Frame& f)
{
    if (!cam.present || cam.inverted<0 || cam.inverted>1 || cam.reset!=0 || cam.included!=1 || cam.threeD!=0 ||
        cam.ortho!=0 || cam.jittered!=0 || !s.depth || !s.motion || s.motion==s.depth ||
        s.ds.width!=f.inputs.renderWidth || s.ds.height!=f.inputs.renderHeight ||
        s.mv.width!=s.ds.width || s.mv.height!=s.ds.height || !s.ds.width || !s.ds.height ||
        s.ds.width>f.width || s.ds.height>f.height || s.mv.state!=D3D12_RESOURCE_STATE_COPY_SOURCE ||
        !(s.ds.state&D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
        (s.ds.state&~unsigned(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|
                              D3D12_RESOURCE_STATE_COPY_SOURCE|D3D12_RESOURCE_STATE_DEPTH_READ)) ||
        g_nr.depthClone.resource || g_nr.motionClone.resource) return false;
    auto* depth=reinterpret_cast<ID3D12Resource*>(s.depth);
    auto* motion=reinterpret_cast<ID3D12Resource*>(s.motion);
    D3D12_RESOURCE_DESC dd{},md{};
    if (!PairDescription(depth,dd) || !PairDescription(motion,md) || !NrNgx::Readable(dd) || !NrNgx::Readable(md) ||
        !(dd.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || DepthView(dd.Format,g_nr.typedDepth)==DXGI_FORMAT_UNKNOWN ||
        MotionView(md.Format)==DXGI_FORMAT_UNKNOWN || TypedFormat(md.Format)!=md.Format ||
        dd.Width<s.ds.width || dd.Height<s.ds.height || md.Width<s.mv.width || md.Height<s.mv.height ||
        dd.Width>s.ds.width+64 || dd.Height>s.ds.height+64 || md.Width>s.mv.width+64 || md.Height>s.mv.height+64) return false;
    float sx=cam.scaleX*float(s.mv.width),sy=cam.scaleY*float(s.mv.height);
    if (!std::isfinite(sx) || !std::isfinite(sy) || std::abs(sx)<0.001f || std::abs(sy)<0.001f ||
        std::abs(sx)>32768 || std::abs(sy)>32768) return false;
    f.depth=depth;
    f.depthDesc=dd;
    f.motion=motion;
    f.motionDesc=md;
    f.guideWidth=f.inputs.depthWidth=f.motionWidth=f.inputs.motionWidth=s.ds.width;
    f.guideHeight=f.inputs.depthHeight=f.motionHeight=f.inputs.motionHeight=s.ds.height;
    f.depthBaseX=f.depthBaseY=f.motionBaseX=f.motionBaseY=0;
    f.mvScaleX=sx;
    f.mvScaleY=sy;
    f.inputs.projection=f.inputs.jittered=f.inputs.highResDepth=f.inputs.inferredMotion=f.inputs.renderScale=false;
    f.depthInverted=f.inputs.inverted=cam.inverted!=0;
    f.inputs.depth=NrDepth::Hardware;
    f.inputs.motion=NrMotion::Scaled;
    f.lowResMotion=f.inputs.lowResMotion=s.ds.width!=f.width || s.ds.height!=f.height;
    return true;
}
void PairProcess(const SlInputSample& s,uint64_t epoch)
{
    if (!s.command || !epoch || !direct.serial || direct.thread!=GetCurrentThreadId() ||
        g_nr.off.load() || nativeNR.load()) return;
    if (s.hud && s.depth && s.motion && s.width==direct.width && s.height==direct.height)
    {
        pair.seen=true;
        pair.lastNotice=direct.serial;
    }
    if (!pair.eligible || pair.serial!=direct.serial || pair.owner!=g_nr.sourceId.load()) return;
    auto* list=static_cast<ID3D12GraphicsCommandList*>(s.command);
    if (list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    if (!s.hud) return PairBack(s,list);
    const bool render=pair.prepared;
    LatePair::Borrowed peer;
    if ((pair.scoped && (pair.scopeFrame!=s.frame || pair.scopeView!=s.viewport)) ||
        !LatePair::Take(peer,s.command,s.hud,epoch,direct.serial) || s.count!=3 || s.state!=D3D12_RESOURCE_STATE_COPY_SOURCE ||
        s.width!=pair.width || s.height!=pair.height || !g_nr.markers.resource || s.conflict ||
        (pair.lastHud && (pair.lastHud+1!=direct.serial || pair.view!=s.viewport || pair.frame+1!=s.frame)))
        return PairLose("No continuous pre-UI target");
    LatePair::Begin();
    auto* hud=static_cast<ID3D12Resource*>(s.hud);
    auto* image=peer.image;
    D3D12_RESOURCE_DESC d{},copy{};
    if (!PairDescription(image,d) || !PairDescription(hud,copy) || d.Width!=s.width || d.Height!=s.height ||
        copy.Width!=d.Width || copy.Height!=d.Height || copy.Format!=d.Format || !LatePair::Matching(d,{direct.serial,s.width,s.height}) ||
        (pair.observed && pair.format!=d.Format) || KnownPresentationImage(hud))
        return PairLose("Inconsistent or unsupported paired textures");
    ListState game{};
    if (!ListStateCapture(list,&game) || game.epoch!=epoch)
        return PairLose("Cannot restore the HUD command list");
    const auto cam=LatePair::Find(s.frame,s.viewport);
    Evaluation eval=pair.eval;
    Frame& f=eval.frame;
    if (!PairGuides(s,cam,f))
        return PairLose("No matching depth, motion or camera");
    if (!pair.observed && !PairOutputFormat(d.Format))
        return PairLose("No typed UAV support for this display format");
    pair.format=d.Format;
    pair.stage=d.Format==DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : d.Format==DXGI_FORMAT_R16G16B16A16_FLOAT ? 2u : 3u;
    pair.lastHud=direct.serial;
    pair.view=s.viewport;
    pair.frame=s.frame;
    ++pair.observed;
    ++pair.total;
    lateInfo={LogClock(),pair.ready?pair.stage:0u,pair.owner,nullptr};
    if (pair.total<=2 || pair.total%600==0)
        Log("SL pair: matched=%u confirmed=%u continuous=%u frame=%u vp=%u size=%ux%u dxgi=%u depth=%u reversed=%u mv=%u scale=%.4f,%.4f",
             pair.total,pair.accepted,pair.observed,s.frame,s.viewport,s.width,s.height,unsigned(d.Format),unsigned(f.depthDesc.Format),
             unsigned(f.depthInverted),unsigned(f.motionDesc.Format),double(f.mvScaleX),double(f.mvScaleY));
    const char* denied=pair.ready ? DisplayGate(eval.settings.lateNR,pair.stage,pair.format,pair.outW,pair.outH) : nullptr;
    if (render && denied) return PairLose(denied);
    if (render && (!pair.ready || pair.stage!=pair.mode ||
        !LateImage(late.colour,d.Format,pair.width,pair.height,true)))
        return PairLose("Display path changed or could not allocate colour workspace");
    const bool trial=TrialBegin(render);
    if (trial) TrialPair(list,hud,image,0);
    if (!render)
    {
        if (trial) TrialStamp(list,false);
        LateNote(!pair.ready ? "Checking scene and display pixels" : denied ? denied :
                 pair.recoverAfter && int32_t(direct.serial-pair.recoverAfter)<0 ? "Waiting for stable frame tags" :
                 "Paired scene verified");
        return;
    }
    Settings& settings=eval.settings;
    settings.whiteSource=WhiteSource::Manual;
    settings.inputType=InputType::Auto;
    settings.whiteEV=std::log2(203.0f/80.0f);
    if (cam.dilated) settings.dilateMotion=false;
    f.output=late.colour.resource;
    f.outputDesc=f.output->GetDesc();
    f.baseX=f.baseY=0;
    f.hdr=pair.mode!=3;
    f.displayFlags=pair.mode==1 ? NR_FLAG_LATE_PQ : pair.mode==2 ? NR_FLAG_LATE_SCRGB : 0;
    LateTag source{};
    source.color=hud;
    source.state=D3D12_RESOURCE_STATE_COPY_SOURCE;
    LateTag target{};
    target.color=image;
    target.state=D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (!pair.previously) NoteReset(kResetEncode);
    const auto before=g_nr.frames.load();
    LateTransfer(list,source,false);
    LateBarrier(list,f.motion,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Run(list,f,settings,pair.feature,pair.preview);
    LateBarrier(list,f.motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    const bool delivered=g_nr.frames.load()!=before;
    if (delivered)
    {
        // An eOnlyValidNow copy destined for frame generation and the live
        // pre-UI render target receive exactly the same model evaluation.
        LateTransfer(list,source,true);
        LateTransfer(list,target,true);
        if (trial)
        {
            TrialPair(list,hud,image,2);
            pair.trial.wrote=true;
        }
        pair.prepared=false;
        pair.previously=true;
        eval.lateStage=pair.mode;
        eval.paired=true;
        lateInfo.reason="Paired scene and frame generation share one NR result";
        if (++pair.applied<=2 || pair.applied%300==0)
            Log("Late NR: paired applied %u; frame %u viewport %u; %ux%u %s; guide=SL target+FG verified=%u",
                pair.applied,pair.frame,pair.view,pair.width,pair.height,
                pair.mode==1 ? "HDR10 PQ" : pair.mode==2 ? "scRGB" : "SDR",pair.accepted);
    }
    else
    {
        eval.block=NrBlock::Model;
        PairLose("Model did not deliver; pre-UI scene left unchanged");
    }
    ListStateRestore(list,game);
    if (trial) TrialStamp(list,false);
    else if (!MarkRecording(list)) Off("no post-tone completion marker");
    PublishStatus(eval,pair.feature,kSkipNone);
}
