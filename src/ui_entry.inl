// All calls borrow the game's resources synchronously. No wait in a hook.
void NrUITag(const UITagSample& t)
{
    if(!observers.Tag(uintptr_t(t.list), t.frame, t.viewport) || !TryAcquireSRWLockExclusive(&g_lock))return;
    if(g_nr.device && g_nr.ready && !g_nr.off.load() && !nativeNR.load())
        UIOnTag(t);
    ReleaseSRWLockExclusive(&g_lock);
}
void NrUIClose(ID3D12GraphicsCommandList* l)
{
    if(!l || uiEndInterest.load()!=l || !TryAcquireSRWLockExclusive(&g_lock))return;
    if(uiEndInterest.load()==l) {
        uiEndInterest.store(nullptr);
        UICloseList(l);
    }
    ReleaseSRWLockExclusive(&g_lock);
}
void NrUIBarrier(ID3D12GraphicsCommandList* l,UINT n,const D3D12_RESOURCE_BARRIER* all)
{
    if(!l || !n || n>256 || !all)return;
    ID3D12Resource* image{};
    D3D12_RESOURCE_STATES before{};
    for(UINT j=0;j<n;++j){
        const auto& b=all[j];
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION||b.Flags||b.Transition.StateAfter!=D3D12_RESOURCE_STATE_PRESENT||
           (b.Transition.Subresource && b.Transition.Subresource!=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))continue;
        const auto state=b.Transition.StateBefore;
        if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET && state!=D3D12_RESOURCE_STATE_COPY_DEST &&
           state!=D3D12_RESOURCE_STATE_COPY_SOURCE && state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS)continue;
        auto* r=b.Transition.pResource;
        if(!r)continue;
        const auto desc=r->GetDesc();
        if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D)continue;
        if(image)return;
        image=r;before=state;
    }
    if(!image || uiEndInterest.load()!=l || !TryAcquireSRWLockExclusive(&g_lock))return;
    if(uiEndInterest.load()==l && g_nr.device && g_nr.ready && !g_nr.off.load() && !nativeNR.load())
    {
        UIEndCandidate(l,image,before);
        if(uic.lastEnd && uic.lastEnd==direct.serial && uic.serial==direct.serial && !uic.invalid)
            observers.PublishScene(uic.sceneId);
    }
    ReleaseSRWLockExclusive(&g_lock);
}
