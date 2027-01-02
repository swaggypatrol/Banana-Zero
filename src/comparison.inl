// Optional test writer. Absent from normal builds. A request in an explicitly
// created local proof directory exports one exact PQ game frame. No hotkeys,
// HT A and HT B each see the identical input and own their independent history.
#ifdef BZ_CAPTURE
struct Comparison {
    Texture pristine{},ht{};
    Buffer lighting{};
    NVSDK_NGX_Handle* handle{};
    unsigned altTable{},maskTable{},warm{};
    bool control{};
    uint64_t last{};
    double nextArm{};
    bool paired{};
    Buffer read{};
    wchar_t file[MAX_PATH]{};
    unsigned index{},w{},h{},pitch{};
    uint64_t marker{};
    double next{};
    bool waiting{},failed{};
} proof;
void CloseComparisons()
{
    if (proof.pristine.resource) proof.pristine.resource->Release();
    if(proof.ht.resource)proof.ht.resource->Release();
    if(proof.handle)PrivateCall("comparison release", g_nr.core.release, proof.handle);
    DropBuffer(&proof.lighting);
    DropBuffer(&proof.read);
    proof={};
}
bool WantPair(ID3D12GraphicsCommandList* list,const Frame& f, uint64_t index,const Settings& s)
{
    auto& v=proof;
    if(v.failed || v.waiting || v.index>=6 || SkyWanted(s) || s.secondPass ||
        g_nr.createdPreset!=1 || f.width!=3840 || f.height!=2160) return false;
    if(v.warm && v.last+1!=index)v.warm=0;
    if(!v.warm)
    {
        const double now=LogClock();
        if(now<v.nextArm)return false;
        v.nextArm=now+.25;
        wchar_t dir[MAX_PATH]{},request[MAX_PATH]{};
        if(!ModuleDirectory(dir,MAX_PATH)||wcslen(dir)>MAX_PATH-55)return false;
        swprintf_s(request,L"%sBZReview\\%u.request",dir,v.index+1);
        if(!FileExists(request))return false;
        if(!EnsureGuide(&v.ht,DXGI_FORMAT_R16G16B16A16_FLOAT,f.width,f.height,&v.failed,"HT output"))return false;
        if(!v.lighting.resource && !MakeBuffer(&v.lighting,D3D12_HEAP_TYPE_DEFAULT,NR_STABILITY_BYTES,"HT regional lighting")){v.failed=true;return false;}
        swprintf_s(request,L"%sBZReview\\%u.control",dir,v.index+1);
        v.control=FileExists(request);
        if(!v.handle)
        {
            if(g_nr.creates>=kMaxCreates-2){v.failed=true;return false;}
            ModelSettings cfg=s.model;
            cfg.preset={true,1};
            ModelFillCreate(g_nr.createParams,f.width,f.height,cfg);
            NVSDK_NGX_Handle* handle{};
            ++g_nr.creates;
            const int rc=PrivateCall("comparison create", g_nr.core.create, list,kFeatureNR,g_nr.createParams,&handle);
            g_bound={};
            if(rc!=NVSDK_NGX_Result_Success || !handle || handle==g_nr.handle || handle==g_nr.otherPreset || handle==second.handle)
            {v.failed=true;Log("Review: no independent HT history 0x%08X",unsigned(rc));return false;}
            v.handle=handle;
        }
        g_nr.resetNext=true;
        Log("Review: HT B=%p HT A=%p synced, control=%u guides=0x%x",g_nr.handle,v.handle,unsigned(v.control),f.materialUsed);
    }
    v.last=index;
    return true;
}
void RenderComparisons(ID3D12GraphicsCommandList* l,const UIWork* ui,const Frame& f,
                       NrConstants c,unsigned table,unsigned w,unsigned h)
{
    auto& v=proof;
    if(v.waiting && Landed(v.marker))
    {
        v.waiting=false;
        DWORD written{};
        HANDLE stream=CreateFileW(v.file,GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        const DWORD bytes=DWORD(v.read.size);
        const bool ok=stream!=INVALID_HANDLE_VALUE && WriteFile(stream,v.read.mapped,bytes,&written,nullptr) && bytes==written;
        if(stream!=INVALID_HANDLE_VALUE)CloseHandle(stream);
        Log("Review: shot=%u %ux%u pitch=%u bytes=%lu ok=%u",v.index,v.w,v.h,v.pitch,written,unsigned(ok));
        if(!ok)v.failed=true;
    }
    const auto now=LogClock();
    if(!v.paired || v.warm<96 || v.failed || v.waiting || v.index>=6 || now<v.next || !ui || !(c.flags&NR_FLAG_LATE_PQ) ||
       (c.reserved&NR_COMBINE_LAYERS) || c.splitX || f.baseX || f.baseY ||
       f.width>4096 || f.height>2304 || ViewFormat(f.outputDesc.Format)!=DXGI_FORMAT_R10G10B10A2_UNORM)return;
    v.next=now+.35;
    wchar_t dir[MAX_PATH]{},request[MAX_PATH]{};
    if(!ModuleDirectory(dir,MAX_PATH)||wcslen(dir)>MAX_PATH-55)return;
    swprintf_s(request,L"%sBZReview\\%u.request",dir,v.index+1);
    if(!FileExists(request))return;
    ++v.index;
    swprintf_s(v.file,L"%sBZReview\\%u.pq10",dir,v.index);
    v.pitch=(f.width*4+255)&~255u;v.w=f.width;v.h=f.height;
    const uint64_t bytes=uint64_t(v.pitch)*v.h;
    if(v.read.resource && v.read.size!=4*bytes)DropBuffer(&v.read);
    if(!v.read.resource && !MakeBuffer(&v.read,D3D12_HEAP_TYPE_READBACK,4*bytes,"matched capture"))
    {v.failed=true;return;}
    constexpr auto uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto src=D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto dst=D3D12_RESOURCE_STATE_COPY_DEST;
    if(!EnsureGuide(&v.pristine,DXGI_FORMAT_R10G10B10A2_UNORM,f.width,f.height,&v.failed,"review source",
                    D3D12_RESOURCE_FLAG_NONE,dst)) return;
    auto save=[&](ID3D12Resource* r,unsigned i){
        D3D12_TEXTURE_COPY_LOCATION from{},to{};
        from.pResource=r;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource=v.read.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Offset=bytes*i;
        to.PlacedFootprint.Footprint={DXGI_FORMAT_R10G10B10A2_UNORM,v.w,v.h,1,v.pitch};
        l->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    };
    LayerBarrier(l,ui->original.resource,srv,src);
    save(ui->original.resource,0);
    LayerBarrier(l,ui->original.resource,src,srv);
    LayerBarrier(l,f.output,uav,src);
    l->CopyResource(v.pristine.resource,f.output);
    LayerBarrier(l,f.output,src,uav);
    LayerBarrier(l,v.pristine.resource,dst,src);
    for(unsigned k=1;k<=3;++k)
    {
        NrConstants alt=c;
        alt.reserved=0; // no companion writes
        if(k==3)
        {
            alt.mode=NR_MODE_MAT_VIEW;
            alt.outWidth=f.guideWidth;alt.outHeight=f.guideHeight;
            WriteTable(v.maskTable,{{g_nr.mask.resource,g_nr.mask.format},{},{},{},{},{},{}},
                       {f.output,ViewFormat(f.outputDesc.Format),true},nullptr);
        }
        Dispatch(l,g_nr.pipeline,k==1?v.altTable:k==2?table:v.maskTable,alt,w,h);
        LayerBarrier(l,f.output,uav,src);
        save(f.output,k);
        LayerBarrier(l,f.output,src,dst);
        l->CopyResource(f.output,v.pristine.resource);
        LayerBarrier(l,f.output,dst,uav);
    }
    LayerBarrier(l,v.pristine.resource,src,dst);
    Log("Review: completed %u matched frames; HT/HT control=%u A=%s B=adaptive C=material XYZ bits=0x%x flags=0x%x",
        v.warm,unsigned(v.control),v.control?"adaptive":"rr01",f.materialUsed,c.flags);
    v.warm=0;
    v.marker=g_nr.recordings;
    v.waiting=MarkRecording(l);
    if(!v.waiting)v.failed=true;
    Log("Review: recording=%u frame=%u scene=%ux%u",v.index,c.frame,f.width,f.height);
}
#else
// Shipping builds never read back full images.
inline void RenderComparisons(ID3D12GraphicsCommandList*, const UIWork*,const Frame&,NrConstants,unsigned,unsigned,unsigned){}
inline void CloseComparisons(){}
#endif
