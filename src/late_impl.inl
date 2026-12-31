// Included beside Evaluate(), under the existing NR lock. One pending recording
// for the same single SR/RR owner that drives Pure NR+. No GPU waits on this path.
struct LatePass
{
    Texture depth, motion, colour;
    Texture alignedDepth, alignedMotion, alignedMask, previousField;
    unsigned warped{}, targetWidth{}, targetHeight{};
    bool wasWarped{};
    LateScope scope{};
    Evaluation eval{};
    uint64_t epoch{};
    unsigned owner{}, feature{}, run{}, mode{}, stage{}, completed{}, priorFrame{}, priorViewport{}, recoverAfter{};
    bool valid{}, deferred{}, previous{}, preview{};
    bool supported{};
    DXGI_FORMAT format{};
};
// Last evaluated guide identities for diagnostics only. The numeric keys
// are never dereferenced and cannot enable deferred rendering.
struct DirectObservation
{
    uintptr_t command{}, depth{}, motion{}, output{};
    uint64_t epoch{};
    unsigned serial{}, thread{}, width{}, height{};
} direct;
LatePass late;
std::atomic<bool> nativeNR{};
void LateNote(const char* reason)
{
    lateInfo.reason = reason;
    lateInfo.when=LogClock();
    lateInfo.owner=g_nr.sourceId.load();
    static const char* last{};
    static unsigned notes{};
    if (reason != last && notes < 32)
    {
        Log("Late NR: %s", reason);
        last = reason;
        ++notes;
    }
}

bool LateImage(Texture& t, DXGI_FORMAT format, unsigned w, unsigned h, bool output)
{
    bool failed = false;
    return EnsureGuide(&t, format, w, h, &failed, output ? "late colour" : "late guide",
                       output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE,
                       output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void LateBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    Transition(&b, r, from, to);
    list->ResourceBarrier(1, &b);
}

void LateTransfer(ID3D12GraphicsCommandList* list, const LateTag& t, bool back);
// Output policy is separate from the transfer passed to the shader. All
// routes (including explicit transfers) must independently validate their
// scene, command list, guides and ownership before this check is relevant.
const char* DisplayGate(unsigned request,unsigned stage,DXGI_FORMAT fmt,unsigned width,unsigned height,
                        ID3D12Resource* endpoint=nullptr)
{
    if (!request) return "SR/RR pinned by user";
    if (!stage || (request!=kStageAuto && request!=stage)) return "Output format differs from selection";
    Presentation p{};
    UINT bytes=sizeof(p);
    const bool seen=SUCCEEDED(g_nr.device->GetPrivateData(kLastDisplay,&bytes,&p)) && bytes==sizeof(p) &&
                    GetTickCount64()-p.tick<750 && p.revision==displayRevision.load();
    if (!seen) return request==kStageAuto ? "Waiting for DXGI display signal" : nullptr;
    if (ViewFormat(p.format)!=ViewFormat(fmt) || p.width!=width || p.height!=height)
        return "Display size or format mismatch";
    const UINT id=endpoint ? PresentationId(endpoint) : 0;
    if (id && id!=p.chain) return "Different presentation chain";
    if (p.transfer==stage) return nullptr;
    if (p.declared) return "DXGI colour space conflicts with scene";
    if (request==kStageAuto) return stage==1 ? "10-bit output without confirmed PQ" : "Unknown display transfer";
    return nullptr;
}
void LateDrop(const char* why)
{
    if (late.deferred || late.previous)
    {
        NoteReset(kResetEncode);
        late.recoverAfter=direct.serial+90;
        g_nr.guideGap=true;
    }
    late.deferred=late.previous=false;
    late.run=0;
    LateNote(why);
}
#include "late_verify.inl"
#include "ui_flow.inl"

bool LatePrepare(ID3D12GraphicsCommandList* list, const ListState& game, const Evaluation& input,
                 const NrSource& source, bool preview)
{
    const Frame& f = input.frame;
    const auto& s = input.settings;
    direct = { reinterpret_cast<uintptr_t>(list), reinterpret_cast<uintptr_t>(f.depth),
               reinterpret_cast<uintptr_t>(f.motion), reinterpret_cast<uintptr_t>(f.output), game.epoch,
               direct.serial + 1u, unsigned(GetCurrentThreadId()), f.width, f.height };
    const bool scoped = currentSL.valid && currentSL.command == list && game.epoch;
    observers.Begin(scoped ? direct.command : 0, currentSL.frame, currentSL.viewport, direct.thread);
    fg.recent = fg.seen && unsigned(direct.serial - fg.lastSeen) < 12;
    if (fgObserved.exchange(false)) fgSeenUntil=12;
    else if(fgSeenUntil) --fgSeenUntil;
    if (auto* miss=rejectedHud.exchange(nullptr); miss && !pair.ready && !uic.ready &&
        (!lateInfo.candidate || LogClock()-lateInfo.when>.5))
        lateInfo={LogClock(),0,source.id,miss};
    if (FreezeActive() || FreezeWanted())
        lateInfo={LogClock(),0,source.id,"Frame frozen for tuning"};
    watchPresentation.store(s.lateNR!=0, std::memory_order_relaxed);
    if (UIBegin(list,game,input,source,preview))
    {
        LatePair::Begin();
        if (pair.previously || pair.observed) PairLose(nullptr);
        pair.eligible=false;
        late.valid=late.deferred=late.previous=false;
        late.run=0;
        return true;
    }
    if (PairPrepare(list,input,source,preview))
    {
        late.valid=late.deferred=late.previous=false;
        late.run=0;
        return true;
    }
    if (late.valid || !currentSL.valid || currentSL.viewport != late.priorViewport ||
        currentSL.frame != late.priorFrame + 1u || source.id != late.owner || s.lateNR != late.mode ||
        f.width != late.eval.frame.width || f.height != late.eval.frame.height ||
        f.reset || FreezeActive() || FreezeWanted())
    {
        if (late.deferred)
            LateDrop("Pre-UI write point disappeared");
        late.run = 0;
    }
    late.valid = currentSL.valid && currentSL.command == list && game.epoch && !FreezeActive() && !FreezeWanted() &&
                 list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT && !nativeNR.load();
    late.deferred = false;
    if (late.valid)
    {
        late.epoch = game.epoch;
        late.scope = currentSL;
        late.owner = source.id;
        late.feature = source.feature;
        late.mode = s.lateNR;

        late.priorFrame = currentSL.frame;
        late.priorViewport = currentSL.viewport;
        late.preview = preview;
        late.eval = input;
        auto& copy = late.eval.frame;
        copy.output = copy.depth = copy.motion = copy.exposure = nullptr;
        copy.exposureDesc = {};
        copy.exposureView = DXGI_FORMAT_UNKNOWN;
        copy.preExposure = 1.0f;
        copy.havePreExposure = copy.inputs.preExposure = copy.inputs.texture = copy.inputs.badTexture = false;
        const bool qualified=late.run>=3 && late.supported && s.lateNR;
        const char* denied=qualified ? DisplayGate(s.lateNR,late.stage,late.format,late.targetWidth,late.targetHeight) : nullptr;
        if (qualified && late.recoverAfter && int32_t(late.recoverAfter-direct.serial)>0) denied="Waiting for stable pre-UI tags";
        if (denied) LateNote(denied);
        if (qualified && !denied && f.depthDesc.MipLevels == 1 && f.motionDesc.MipLevels == 1 &&
            (f.depthDesc.Format == DXGI_FORMAT_R32_FLOAT || f.depthDesc.Format == DXGI_FORMAT_R32_TYPELESS ||
             f.depthDesc.Format == DXGI_FORMAT_R16_FLOAT || f.depthDesc.Format == DXGI_FORMAT_R16_UNORM) &&
            MotionView(f.motionDesc.Format) != DXGI_FORMAT_UNKNOWN &&
            LateImage(late.depth, f.depthDesc.Format, unsigned(f.depthDesc.Width), f.depthDesc.Height, false) &&
            LateImage(late.motion, f.motionDesc.Format, unsigned(f.motionDesc.Width), f.motionDesc.Height, false))
        {
            // Copy guides *now*. A volatile depth/MV may be reused before post-processing.
            constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            constexpr auto dst = D3D12_RESOURCE_STATE_COPY_DEST;
            LateBarrier(list, late.depth.resource, read, dst);
            Clone(list, f.depth, late.depth);
            LateBarrier(list, late.motion.resource, read, dst);
            Clone(list, f.motion, late.motion);
            copy.depth = late.depth.resource;
            copy.motion = late.motion.resource;
            copy.depthDesc = copy.depth->GetDesc();
            copy.motionDesc = copy.motion->GetDesc();
            late.deferred = true;
            return true;
        }
        if (qualified && !denied) LateNote("Cannot preserve depth or motion");
    }
    if (late.previous)
    {
        NoteReset(kResetEncode);
        late.previous = false;
    }
    return false;
}

// The tag describes scene content, not ownership. An offscreen copy, a cached
// immutable input, and an actual backbuffer cannot be treated interchangeably.
const char* CheckLate(const LateTag& t, const D3D12_RESOURCE_DESC& d)
{
    const auto& f = late.eval.frame;
    if (!t.volatileNow) return "stable reference/copy; no confirmed write point";
    if (t.ambiguous || t.ui) return "ambiguous or UI-bearing tag batch";

    if (!NrNgx::SingleImage(d) || d.MipLevels != 1 || d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
        return "unsupported texture layout";
    if ((t.width || t.height || t.x || t.y) ? (t.width != f.width || t.height != f.height)
                                            : (d.Width != f.width || d.Height != f.height))
        return "viewport size mismatch";
    if (uint64_t(t.x) + f.width > d.Width || uint64_t(t.y) + f.height > d.Height)
        return "subrect outside target";
    if (t.state != D3D12_RESOURCE_STATE_RENDER_TARGET && t.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
        t.state != D3D12_RESOURCE_STATE_COPY_SOURCE && t.state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE &&
        t.state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE &&
        t.state != (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
        return "unknown or unsafe resource state";

    return nullptr;
}

void LateTransfer(ID3D12GraphicsCommandList* list, const LateTag& t, bool back)
{
    auto* work = late.colour.resource;
    const auto state = D3D12_RESOURCE_STATES(t.state);
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto src = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto dst = D3D12_RESOURCE_STATE_COPY_DEST;
    LateBarrier(list, t.color, state, back ? dst : src);
    LateBarrier(list, work, uav, back ? src : dst);
    D3D12_TEXTURE_COPY_LOCATION a{}, b{};
    a.pResource = t.color;
    b.pResource = work;
    a.Type = b.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{t.x, t.y, 0, t.x + late.colour.width, t.y + late.colour.height, 1};
    if (back)
        list->CopyTextureRegion(&a, t.x, t.y, 0, &b, nullptr);
    else
        list->CopyTextureRegion(&b, 0, 0, 0, &a, &box);
    LateBarrier(list, work, back ? src : dst, uav);
    LateBarrier(list, t.color, back ? dst : src, state);
}

#include "late_lens.inl"

void LateRecord(const LateTag& t)
{
    static unsigned matched{};
    ++matched;
    // For a canonical, stable D3D12 tag, inspect its description during the
    // callback only. This does not grant write permission or change its state.
    if (g_nr.device && !t.volatileNow && !t.ambiguous && t.color && (matched <= 3 || matched % 600 == 0))
    {
        ID3D12Device* device{};
        if (SUCCEEDED(t.color->GetDevice(IID_PPV_ARGS(&device))) && device)
        {
            if (device == g_nr.device)
            {
                const auto d = t.color->GetDesc();
                Log("SL stable HUD: extent=%ux%u DXGI=%u flags=%u samples=%u", unsigned(d.Width), d.Height,
                    unsigned(d.Format), unsigned(d.Flags), d.SampleDesc.Count);
            }
            device->Release();
        }
    }
    if (matched == 1 || matched % 600 == 0)
        Log("SL pairing: hud=%u frame=%u hasSR=%u sameList=%u sameViewport=%u frameCheck=%d volatile=%u ambiguous=%u distorted=%u ui=%u",
            matched,t.frame,unsigned(late.valid),unsigned(t.command && late.scope.command == t.command),
            unsigned(t.viewport==late.scope.viewport),t.numbered ? int(t.frame == late.scope.frame) : -1,
            unsigned(t.volatileNow),unsigned(t.ambiguous),unsigned(t.distorted),unsigned(t.ui));
    if (!late.valid || nativeNR.load() || g_nr.off.load() || late.owner != g_nr.sourceId.load() ||
        !t.color || !t.command || t.command != late.scope.command || t.viewport != late.scope.viewport ||
        (t.numbered && t.frame != late.scope.frame))
    {
        if (!late.valid && !t.command && !t.volatileNow)
        {
            lateInfo = { LogClock(), 0, g_nr.sourceId.load(), nullptr };
            LateNote("HUD-less image has no command list");
        }
        else
            LateNote("No matching frame, viewport or list");
        return;
    }
    // This cast is used only when the NGX D3D12 list and the opaque SL command
    // buffer were the very same object, and the tag belongs to this recording.
    auto* list = static_cast<ID3D12GraphicsCommandList*>(t.command);
    ListState game{};
    if (!ListStateCapture(list, &game) || !game.epoch || game.epoch != late.epoch)
    {
        LateNote("command recording changed");
        return;
    }
    late.valid = false;
    const bool execute = late.deferred;
    late.deferred = false;
    lateInfo = { LogClock(), 0, late.owner, nullptr };
    auto reject = [execute](const char* reason) {
        if (execute) late.deferred=true;
        LateDrop(reason);
    };
    if (t.ambiguous) return reject("Ambiguous HUD-less tag");
    if (t.ui) return reject("UI present without a verified mask");
    if (!t.volatileNow) return reject("Read-only HUD-less image");

    ID3D12Device* device = nullptr;
    if (FAILED(t.color->GetDevice(IID_PPV_ARGS(&device))) || !device) return reject("no D3D12 device");
    const bool sameDevice = device == g_nr.device;
    device->Release();
    if (!sameDevice) return reject("different D3D12 device");
    const auto d = t.color->GetDesc();
    const auto fmt = ViewFormat(d.Format);
    if (matched <= 3 || matched % 600 == 0)
        Log("SL target: format=%u extent=%ux%u state=%u",unsigned(d.Format),unsigned(d.Width),d.Height,t.state);
    const auto why = CheckLate(t, d);
    if (why) return reject(why);
    lateInfo.candidate = fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u :
                         fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2u :
                         (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? 3u : 0u;
    if (!lateInfo.candidate) return reject("unsupported display format");
    const unsigned stage=lateInfo.candidate;
    if (auto reason=DisplayGate(late.mode,stage,fmt,unsigned(d.Width),d.Height,t.color))
        return reject(reason);
    if (late.recoverAfter && int32_t(late.recoverAfter-direct.serial)>0) return reject("Waiting for stable pre-UI tags");
    late.stage=stage;
    if (!t.backbuffer && !KnownPresentationImage(t.color))
        return reject("No verified pre-UI write target");
    D3D12_RESOURCE_DESC lens{};
    if (t.distorted)
    {
        const char* reason = CheckLens(t, late.eval.frame, lens);
        if (reason) return reject(reason);
    }
    if (late.format != fmt || late.targetWidth!=d.Width || late.targetHeight!=d.Height)
    {
        late.targetWidth=unsigned(d.Width);
        late.targetHeight=d.Height;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{fmt};
        constexpr UINT rw = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
        late.supported = SUCCEEDED(g_nr.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support)) &&
                         (support.Support2 & rw) == rw;
        late.format = fmt;
        late.run = 0;
        if (execute) return reject("Display format or size changed");
    }
    if (!late.supported) return reject("no typed load/store support for display format");
    if (!execute)
    {
        if (late.run < 3) ++late.run;
        LateNote("Checking pre-UI continuity");
        return;
    }
    if (!LateImage(late.colour, fmt, late.eval.frame.width, late.eval.frame.height, true))
        return reject("no supported colour workspace");
    Frame& f = late.eval.frame;
    Settings& s = late.eval.settings;
    f.output = late.colour.resource;
    f.outputDesc = f.output->GetDesc();
    f.baseX = f.baseY = 0;
    f.hdr = stage != 3;
    f.displayFlags = stage == 1 ? NR_FLAG_LATE_PQ : stage == 2 ? NR_FLAG_LATE_SCRGB : 0;
    s.inputType = InputType::Auto;
    s.whiteSource = WhiteSource::Manual;
    s.whiteEV = std::log2(203.0f / 80.0f);
    if (t.distorted && !AlignGuides(list, t, lens, f))
        return reject("no lens alignment workspace");
    if (!late.previous || late.wasWarped != t.distorted) NoteReset(kResetEncode);
    const auto before = g_nr.frames.load();
    LateTransfer(list, t, false);
    Run(list, f, s, late.feature, late.preview, nullptr, f.lensAligned ? &late.alignedMask : nullptr);
    if (f.lensAligned) LensAccess(list, false);
    if (g_nr.frames.load() != before)
    {
        LateTransfer(list, t, true);
        late.previous = true;
        late.wasWarped = t.distorted;
        late.eval.lateStage = stage;
        if (++late.completed == 1 || late.completed % 600 == 0)
            Log("Late NR: applied %u; frame %u viewport %u; %ux%u %s; UI has not been drawn",
                late.completed, late.scope.frame, t.viewport, f.width, f.height,
                stage == 1 ? "HDR10 PQ" : stage == 2 ? "scRGB" : "SDR");
    }
    else reject("model did not deliver; HUD-less colour left unchanged");
    ListStateRestore(list, game);
    if (!MarkRecording(list)) Off("no late completion marker");
    PublishStatus(late.eval, late.feature, kSkipNone);
    f.output = f.depth = f.motion = nullptr;
}
