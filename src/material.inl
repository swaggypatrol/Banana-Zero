// Record in the RR evaluation's own list, before the engine can reclaim the
// guides. Native UI / late HDR carry only the ticket to our owned texture.
struct MaterialState {
    uint64_t ticket{},record[kRing]{},lastTick{};
    unsigned next{},reported{~0u},lastW{},lastH{},frames{},samples{},at{};
    float gpu[kTimingSamples]{},ms{};
} materialState;

#include "adaptive.inl"
void MaterialPrepare(ID3D12GraphicsCommandList* list,const NVSDK_NGX_Parameter* params,
                     const NrSource& source,Frame& f,const Settings& s,bool frozen)
{
    auto& a=materialState;
    ++a.ticket;
    f.materialTicket=0;
    f.materialAvailable=f.materialUsed=0;
    f.adaptiveFlags=f.adaptiveFX=0;
#ifdef BZ_CAPTURE
    adaptiveState.compareReady=false;
#endif
    if(frozen || FreezeActive() || FreezeWanted())return;
    const bool scoped=currentSL.valid && currentSL.command==list;
    const auto m=NrMaterial::Read(params,source,f,[](ID3D12Resource* r){return r->GetDesc();});
    auto in=Adaptive::Read(params,source,f,m,scoped?inlineGuides:nullptr,[](ID3D12Resource* r){return r->GetDesc();});
    f.materialAvailable=in.bits;
    f.adaptiveFX=in.fx;
    const bool allowed=s.materialMask && (in.bits & (NR_MAT_PRIMARY|NR_MAT_EFFECT)) && !g_nr.maskFailed &&
        !(ModelAutoMaskOn(s.model) && !g_nr.model.MaskBlend() && !SkyWanted(s));
    unsigned signature=in.bits | (allowed?0x1000u:0u);
    if(a.reported!=signature || a.lastW!=f.inputs.renderWidth || a.lastH!=f.inputs.renderHeight)
    {
        Log("RR material: enabled=%u available=0x%x render=%ux%u mask=%ux%u formats D/S/N/R/H/SSS=%u/%u/%u/%u/%u/%u roughnessMode=%d sky=%u",
            unsigned(allowed),in.bits,f.inputs.renderWidth,f.inputs.renderHeight,f.guideWidth,f.guideHeight,
            unsigned(m.diffuse.view),unsigned(m.specular.view),unsigned(m.normals.view),unsigned(m.roughness.view),
            unsigned(m.hit.view),unsigned(m.sss.view),source.roughnessMode,unsigned(f.inputs.Sky()));
        a.reported=signature;a.lastW=f.inputs.renderWidth;a.lastH=f.inputs.renderHeight;
    }
    if(!allowed) return;
    const unsigned slot=a.next++%kRing;
    if(a.record[slot] && !Landed(a.record[slot]-1)) return;
    if(!EnsureGuide(&g_nr.mask,DXGI_FORMAT_R16G16B16A16_FLOAT,f.guideWidth,f.guideHeight,
                   &g_nr.maskFailed,"RR control mask")) return;
    AdaptiveDispatch plan{};
    const bool use=PlanAdaptive(plan,in,params,f,source,s,slot,scoped);
    if(!use&&!(m.bits&NR_MAT_PRIMARY))return;
    Texture* legacy=use?nullptr:&g_nr.mask;
#ifdef BZ_CAPTURE
    if(use && (m.bits&NR_MAT_PRIMARY) &&
       EnsureGuide(&adaptiveState.legacy,DXGI_FORMAT_R16G16B16A16_FLOAT,f.guideWidth,f.guideHeight,
                   &adaptiveState.noLegacy,"reference RR01 mask")){
        legacy=&adaptiveState.legacy;
        adaptiveState.compareReady=true;
    }
#endif
    const unsigned table=slot*kDescriptorsPerFrame+16*kTable;
    const auto view=[](const NrMaterial::Guide& x){ return View{x.resource,x.view,x.resource!=nullptr}; };
    const auto depthFormat=DepthView(f.depthDesc.Format,g_nr.typedDepth);
    const bool sky=f.inputs.Sky() && depthFormat!=DXGI_FORMAT_UNKNOWN;
    const View depth=sky ? View{f.depth,depthFormat,true} : View{};
    if(legacy)WriteTable(table,{depth,view(m.diffuse),view(m.specular),view(m.roughness),view(m.normals),view(m.hit),view(m.sss)},
               {legacy->resource,legacy->format},nullptr);
    NrConstants c{};
    c.mode=NR_MODE_MATERIAL;c.reserved=m.bits|(sky?NR_MAT_DEPTH:0u);
    c.outWidth=f.guideWidth;c.outHeight=f.guideHeight;
    c.width=f.inputs.renderWidth;c.height=f.inputs.renderHeight;
    c.depthBaseX=f.depthBaseX;c.depthBaseY=f.depthBaseY;
    c.skyTone=s.skyTone;c.skyStructure=s.skyStructure;
    if(f.depthInverted)c.flags|=NR_FLAG_DEPTH_INVERTED;
    // Pass-local aliases keep the root signature and model interface unchanged.
    c.baseX=m.diffuse.x;c.baseY=m.diffuse.y;
    c.modelWidth=m.specular.x;c.modelHeight=m.specular.y;
    c.motionBaseX=m.normals.x;c.motionBaseY=m.normals.y;
    c.part=m.roughness.x;c.scale=m.roughness.y;
    c.guideWidth=m.hit.x;c.guideHeight=m.hit.y;
    c.lightCols=m.sss.x;c.lightRows=m.sss.y;
#ifdef BZ_CAPTURE
    if(use && legacy){
        g_bound={};
        Dispatch(list,g_nr.pipeline,table,c,Groups(c.outWidth,8),Groups(c.outHeight,8));
        g_bound={};
        D3D12_RESOURCE_BARRIER barrier{};UavBarrier(&barrier,legacy->resource);list->ResourceBarrier(1,&barrier);
    }
#endif
    const bool timed=EnsureTiming(list);
    const unsigned query=kRing*kTimestamps+2*slot;
    if(timed)
    {
        if(a.record[slot])
        {
            uint64_t t[2]{};
            memcpy(t,g_nr.timingReadback.mapped+uint64_t(query)*8,sizeof t);
            if(t[0]>a.lastTick && t[1]>=t[0] && double(t[1]-t[0])<g_nr.ticksPerMs*100.0)
            {
                a.lastTick=t[1];
                a.gpu[a.at++%kTimingSamples]=float(double(t[1]-t[0])/g_nr.ticksPerMs);
                if(a.samples<kTimingSamples)++a.samples;
                a.ms=Median(a.gpu,a.samples);
            }
        }
        list->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,query);
    }
    a.record[slot]=g_nr.recordings+1;
    g_bound={};
    if(use)RunAdaptive(list,plan);
    else Dispatch(list,g_nr.pipeline,table,c,Groups(c.outWidth,8),Groups(c.outHeight,8));
    g_bound={};
    D3D12_RESOURCE_BARRIER b{};
    UavBarrier(&b,g_nr.mask.resource);
    list->ResourceBarrier(1,&b);
    if(timed)
    {
        list->EndQuery(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,query+1);
        list->ResolveQueryData(g_nr.queries,D3D12_QUERY_TYPE_TIMESTAMP,query,2,g_nr.timingReadback.resource,uint64_t(query)*8);
    }
#ifdef BZ_CAPTURE
    if(use&&(plan.cb.flags&AD_PROBE))SampleNow(list,slot);
#endif
    f.materialTicket=a.ticket;
    f.materialUsed=use?in.bits:m.bits;
    ++a.frames;
    if(a.frames==1 || a.frames==32 || a.frames%180==0)
        Log("RR material: recorded=%u ticket=%llu bits=0x%x mask GPU %.4f ms (separate from NR)",a.frames,a.ticket,f.materialUsed,double(a.ms));
}
bool MaterialCurrent(const Frame& f)
{
    return f.materialTicket && f.materialTicket==materialState.ticket && f.materialUsed &&
        g_nr.mask.resource && g_nr.mask.width==f.guideWidth && g_nr.mask.height==f.guideHeight;
}
