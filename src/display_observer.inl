// The game receives the original factory and chain with their original COM
// identity. Observe native DXGI calls only. Never replace a third-party entry,
// wrap an object, change the colour space or retain references to the chain.
namespace DisplayObserver
{
HMODULE systemDxgi{};
using FactoryFn = HRESULT(WINAPI*)(REFIID,void**);
using Factory2Fn = HRESULT(WINAPI*)(UINT,REFIID,void**);
FactoryFn create[2]{};
Factory2Fn create2{};
SRWLOCK installLock=SRWLOCK_INIT;

bool Native(const void* p)
{
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(p,&info,sizeof(info)) && info.AllocationBase==systemDxgi;
}

// A skipped observer only reduces available evidence. A distinct entry
// point per implementation always dispatches to its own original function.
template<unsigned Slot,typename Fn> struct Method
{
    inline static DisplayTargets<Fn> targets{};
    static void Observe(void** table, const Fn (&observers)[DisplayTargets<Fn>::capacity])
    {
        if (!Native(table) || !Native(table+Slot)) return;
        static const bool pinned=[] {
            HMODULE self{};
            return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                      reinterpret_cast<LPCWSTR>(&Native),&self)!=FALSE;
        }();
        if (!pinned) return;
        // Read the function pointer under the same lock as our other installs.
        // The compare-exchange below still defers to outside writers.
        AcquireSRWLockExclusive(&installLock);
        void** slot=table+Slot;
        void* prior=*slot;
        if (Native(prior)) targets.Attach(table,reinterpret_cast<Fn>(prior),[&](unsigned i) {
            DWORD saved{},ignored{};
            if (!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&saved)) return false;
            const auto seen=InterlockedCompareExchangePointer(slot,reinterpret_cast<void*>(observers[i]),prior);
            VirtualProtect(slot,sizeof(void*),saved,&ignored);
            return seen==prior;
        });
        ReleaseSRWLockExclusive(&installLock);
    }
};

using SetSpace = Method<38,HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*,DXGI_COLOR_SPACE_TYPE)>;
template<unsigned Index>
HRESULT STDMETHODCALLTYPE Set(IDXGISwapChain3* chain, DXGI_COLOR_SPACE_TYPE space)
{
    const HRESULT hr=SetSpace::targets.original[Index].load()(chain,space);
    if (SUCCEEDED(hr))
    {
        DXGI_COLOR_SPACE_TYPE old{};
        UINT bytes=sizeof(old);
        if (FAILED(chain->GetPrivateData(kDisplaySpace,&bytes,&old)) || bytes!=sizeof(old) || old!=space)
        {
            if (FAILED(chain->SetPrivateData(kDisplaySpace,sizeof(space),&space)))
                chain->SetPrivateData(kDisplaySpace,0,nullptr);
            ++displayRevision;
        }
    }
    return hr;
}
void Chain(IDXGISwapChain* raw)
{
    if (!raw) return;
    IDXGISwapChain3* chain{};
    if (SUCCEEDED(raw->QueryInterface(IID_PPV_ARGS(&chain))) && chain)
    {
        SetSpace::Observe(*reinterpret_cast<void***>(chain),{Set<0>,Set<1>,Set<2>,Set<3>});
        chain->Release();
    }
}

template<unsigned Slot,typename Factory,typename ChainType,typename... Args>
struct Creation : Method<Slot,HRESULT(STDMETHODCALLTYPE*)(Factory*,IUnknown*,Args...,ChainType**)>
{
    template<unsigned Index>
    static HRESULT STDMETHODCALLTYPE Call(Factory* f,IUnknown* q,Args... args,ChainType** out)
    {
        const HRESULT hr=Creation::targets.original[Index].load()(f,q,args...,out);
        if (SUCCEEDED(hr) && out) Chain(*out);
        return hr;
    }
    static void Install(void** table) { Creation::Observe(table,{Call<0>,Call<1>,Call<2>,Call<3>}); }
};
HRESULT Factory(HRESULT hr,void** out)
{
    if (FAILED(hr) || !out || !*out) return hr;
    IDXGIFactory2* f{};
    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&f))) && f)
    {
        auto** t=*reinterpret_cast<void***>(f);
        using Desc = const DXGI_SWAP_CHAIN_DESC1*;
        Creation<10,IDXGIFactory,IDXGISwapChain,DXGI_SWAP_CHAIN_DESC*>::Install(t);
        Creation<15,IDXGIFactory2,IDXGISwapChain1,HWND,Desc,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,IDXGIOutput*>::Install(t);
        Creation<16,IDXGIFactory2,IDXGISwapChain1,IUnknown*,Desc,IDXGIOutput*>::Install(t);
        Creation<24,IDXGIFactory2,IDXGISwapChain1,Desc,IDXGIOutput*>::Install(t);
        f->Release();
    }
    return hr;
}
HRESULT WINAPI Create(REFIID iid,void** out) {return Factory(create[0](iid,out),out);}
HRESULT WINAPI Create1(REFIID iid,void** out) {return Factory(create[1](iid,out),out);}
HRESULT WINAPI Create2(UINT flags,REFIID iid,void** out) {return Factory(create2(flags,iid,out),out);}
void* Forward(HMODULE system,const char* name,FARPROC target)
{
    systemDxgi=system;
    if (name && !strcmp(name,"CreateDXGIFactory"))
    {
        create[0]=reinterpret_cast<FactoryFn>(target);
        return reinterpret_cast<void*>(&Create);
    }
    if (name && !strcmp(name,"CreateDXGIFactory1"))
    {
        create[1]=reinterpret_cast<FactoryFn>(target);
        return reinterpret_cast<void*>(&Create1);
    }
    if (name && !strcmp(name,"CreateDXGIFactory2"))
    {
        create2=reinterpret_cast<Factory2Fn>(target);
        return reinterpret_cast<void*>(&Create2);
    }
    return reinterpret_cast<void*>(target);
}
} // namespace DisplayObserver
