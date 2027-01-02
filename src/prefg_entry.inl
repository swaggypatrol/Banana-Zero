// Only a verified UI render can publish a serial. Mere shape or timing
// similarity never authorizes a substitution. Use the same scene on MFG
// repeats and retire it by a marker on the *consumer* command list.
NrFGToken NrBeforeFG(ID3D12GraphicsCommandList* list,NVSDK_NGX_Parameter* p)
{
    if(!list || !p)return {};
    fgObserved.store(true,std::memory_order_relaxed);
    const auto expected=observers.Scene();
    if(!expected || uintptr_t(NrNgx::Resource(p,"DLSSG.HUDLess"))!=expected)
    {
        observers.unpairedFG.fetch_add(1,std::memory_order_relaxed);
        return {};
    }
    if(!TryAcquireSRWLockExclusive(&g_lock))return {};
    NrFGToken token{};
    if(g_nr.ready && !g_nr.off.load() && !nativeNR.load() && direct.serial)
    {
        const auto type=list->GetType();
        const auto back=NrNgx::Resource(p,"DLSSG.Backbuffer");
        const auto scene=NrNgx::Resource(p,"DLSSG.HUDLess");
        const auto alpha=NrNgx::Resource(p,"DLSSG.UIAlpha");
        const auto layer=NrNgx::Resource(p,"DLSSG.UI");
        const auto d=NrNgx::Resource(p,"DLSSG.Depth");
        const auto m=NrNgx::Resource(p,"DLSSG.MVecs");
        const unsigned idx=NrNgx::Unsigned(p,"DLSSG.MultiFrameIndex");
        const bool render=NrNgx::Unsigned(p,"DLSSG.NotRenderingGameFrames")==0;
        const bool available=back && scene && back!=scene && d && m && render &&
            (type==D3D12_COMMAND_LIST_TYPE_DIRECT||type==D3D12_COMMAND_LIST_TYPE_COMPUTE);
        ++fg.seen;fg.recent=true;fg.type=type;fg.lastSeen=direct.serial;
        const bool tagged=scene && uic.sceneId==uintptr_t(scene);
        const bool mask=uic.maskId && (uintptr_t(alpha)==uic.maskId || uintptr_t(layer)==uic.maskId);
        const bool paired=tagged && uic.lastEnd==direct.serial && uic.serial==direct.serial;
        if(available && paired)++fg.eligible;
        auto& slot=fg.slots[fg.head];
        const bool match=available && paired && slot.pending && !slot.busy && slot.serial==direct.serial &&
             slot.serial==fg.current && slot.scene==uintptr_t(scene) && slot.resting==FGRead(type) &&
             (slot.display==uintptr_t(back) || (mask && slot.mask==uic.maskId)) &&
             slot.image.resource && uic.previous && !uic.invalid;
        if(fg.seen<=5 || fg.seen%300==0 || (paired && fg.eligible<4))
            Log("PreFG: serial=%u type=%u idx=%u inputs B/H/A/UI/D/M=%d%d%d%d%d%d live=%d same H/M/B=%d%d%d eligible=%u shared=%u",
                direct.serial,unsigned(type),idx,!!back,!!scene,!!alpha,!!layer,!!d,!!m,render,tagged,mask,
                back && slot.display==uintptr_t(back),fg.eligible,fg.shared);
        if(match && !fg.failed)
        {
            ID3D12GraphicsCommandList2* two{};
            if(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&two))) && two)
            {
                two->Release();
                p->Set("DLSSG.HUDLess",slot.image.resource);
                if(NrNgx::Resource(p,"DLSSG.HUDLess")==slot.image.resource)
                {
                    slot.busy=true;
                    ++fgBorrowers;
                    token={scene,fg.head,slot.serial};
                }
                else p->Set("DLSSG.HUDLess",scene);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return token;
}
void NrAfterFG(ID3D12GraphicsCommandList* list,NVSDK_NGX_Parameter* p,NrFGToken t,bool ok)
{
    // Restore even if NGX declined the evaluate. A racing recorder must
    // never see a GUI resource or an add-on texture in the game's block.
    p->Set("DLSSG.HUDLess",t.original);
    const bool restored=NrNgx::Resource(p,"DLSSG.HUDLess")==t.original;
    AcquireSRWLockExclusive(&g_lock);
    auto& slot=fg.slots[t.slot];
    if(slot.busy && slot.serial==t.serial)
    {
        ID3D12GraphicsCommandList2* two{};
        if(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&two))) && two)
        {
            if(++slot.stamp==0) ++slot.stamp;
            const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER stamp{slot.completed.resource->GetGPUVirtualAddress(),slot.stamp};
            const D3D12_WRITEBUFFERIMMEDIATE_MODE mode=D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
            two->WriteBufferImmediate(1,&stamp,&mode);
            two->Release();
            slot.busy=false;
        }
        if(ok && restored && !slot.busy)
        {
            fg.lastUsed=t.serial;
            if (t.serial==direct.serial && TryAcquireSRWLockExclusive(&g_statusLock))
            {
                if(g_status.uiRole && !g_status.pending)g_status.preFGSeen=g_status.preFGUsed=true;
                ReleaseSRWLockExclusive(&g_statusLock);
            }
            if(++fg.shared<=3 || fg.shared%300==0)
                Log("PreFG shared: serial=%llu used=%u restored=1",t.serial,fg.shared);
        }
        else
        {
            ++fg.errors; fg.failed=true;
            Log("PreFG disabled: evaluate=%u restored=%u marker=%u",unsigned(ok),unsigned(restored),unsigned(!slot.busy));
        }
    }
    if (--fgBorrowers == 0 && g_nr.off.load(std::memory_order_relaxed))
        WakeAllConditionVariable(&fgReturned);
    ReleaseSRWLockExclusive(&g_lock);
}
