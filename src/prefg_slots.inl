// DLSS-G reads an immutable SRV, on a possibly different queue. Never write
// Streamline's tagged textures. No address is retained for dereferencing.
struct FGSlot : NrFGUse
{
    Texture image{};
    Buffer completed{};
    uint64_t serial{};
    uintptr_t scene{},mask{},display{};
    D3D12_RESOURCE_STATES resting{};
    bool pending{};
};
struct FGPool
{
    static constexpr unsigned count=4;
    FGSlot slots[count]{};
    unsigned head{},seen{},lastSeen{},shared{},miss{},errors{},eligible{},prepared{};
    uint64_t current{},lastUsed{};
    D3D12_COMMAND_LIST_TYPE type{};
    bool recent{},failed{};
} fg;

// Session exclusion drains CPU borrowers. Cross-queue GPU reads may outlive
// both EvaluateFeature and Shutdown1, so keep the actual slots and stamps.
std::atomic<bool> fgRetiring{};
constexpr auto FGRead(D3D12_COMMAND_LIST_TYPE type)
{
    return type==D3D12_COMMAND_LIST_TYPE_COMPUTE ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE :
        D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
bool FGReturned(const FGSlot& slot)
{
    return slot.Returned(slot.completed.mapped, Landed);
}
Texture* StartFG(ID3D12GraphicsCommandList* list,unsigned serial,const Settings& s,DXGI_FORMAT fmt,
                 unsigned w,unsigned h,uintptr_t scene,uintptr_t mask,uintptr_t display)
{
    fg.current=serial;
    fg.recent=fg.seen && unsigned(serial-fg.lastSeen)<12;
    if(!s.preFG || !fg.recent || !fg.eligible || fg.failed || s.showSky || s.compare ||
       !scene || !display || !mask) return nullptr;
    const DXGI_FORMAT typed=ViewFormat(fmt);
    for(unsigned i=0;i<FGPool::count;++i)
    {
        const unsigned j=(fg.head+i+1)%FGPool::count;
        auto& slot=fg.slots[j];
        if (!FGReturned(slot)) continue;
        if (!slot.completed.resource && !MakeBuffer(&slot.completed,D3D12_HEAP_TYPE_READBACK,8,"Pre-FG completion"))
        { fg.failed=true;return nullptr; }
        if(slot.image.resource && (slot.image.format!=typed||slot.image.width!=w||slot.image.height!=h))
        {
            slot.image.resource->Release();slot.image={};slot.prepared=false;
        }
        if(!EnsureGuide(&slot.image,typed,w,h,&fg.failed,"Pre-FG scene")) return nullptr;
        if(slot.prepared) LayerBarrier(list,slot.image.resource,slot.resting,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        slot.resting=FGRead(fg.type);
        slot.prepared=false;
        slot.pending=false;
        slot.serial=serial;slot.display=display;slot.scene=scene;slot.mask=mask;
        fg.head=j;
        return &slot.image;
    }
    return nullptr;
}
void EndFG(ID3D12GraphicsCommandList* list,Texture* scene,bool ok)
{
    if (!scene) return;
    auto& slot=fg.slots[fg.head];
    LayerBarrier(list,scene->resource,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,slot.resting);
    slot.prepared=true;
    slot.writer=g_nr.recordings;
    slot.pending=ok;
    fg.prepared+=ok;
}
bool CollectFG()
{
    bool pending = false;
    for(auto& q:fg.slots)
    {
        if(!FGReturned(q)) { pending = true; continue; }
        if(q.image.resource)q.image.resource->Release();
        DropBuffer(&q.completed);
        q={};
    }
    if(!pending) fg={};
    return pending;
}
void CloseFG()
{
    Log("PreFG totals: calls=%u eligible=%u prepared=%u shared=%u errors=%u",fg.seen,fg.eligible,fg.prepared,fg.shared,fg.errors);
    if(CollectFG())
    {
        fgRetiring.store(true, std::memory_order_release);
        Log("PreFG: retaining in-flight images until producer and consumer markers land");
    }
}
