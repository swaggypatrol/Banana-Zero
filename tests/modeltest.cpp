// No GPU/model execution: parameter types, retained defaults, version profiles and feature rebuild decisions.
#include <cstdio>
#include <atomic>
#include <thread>
#include <cwchar>
#include <initializer_list>
#include <string>
#include <unordered_map>

#include "model_config.h"
#include "nr_budget.h"
#include "nr_focus.h"
#include "nr_layer_calibration.h"
#include "ui_pixels.h"
#include "nr_runtime.h"
#include "nvsdk_ngx_params.h"
#include "ngx_search.h"
#include "ngx_lifetime.h"

namespace
{
int checks = 0, failures = 0;
void Check(bool ok, const char* name)
{
    ++checks;
    failures += !ok;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
}
struct Value { char type; double number; };
struct Parameters : NVSDK_NGX_Parameter
{
    std::unordered_map<std::string, Value> values;
    void Put(const char* key, char type, double v) { values[key] = { type, v }; }
    void Set(const char* k, unsigned long long v) override { Put(k, 'q', double(v)); }
    void Set(const char* k, float v) override { Put(k, 'f', v); }
    void Set(const char* k, double v) override { Put(k, 'd', v); }
    void Set(const char* k, unsigned v) override { Put(k, 'u', v); }
    void Set(const char* k, int v) override { Put(k, 'i', v); }
    void Set(const char* k, ID3D11Resource*) override { Put(k, 'a', 0); }
    void Set(const char* k, ID3D12Resource* resource) override { Put(k, 'b', resource ? 1 : 0); }
    void Set(const char* k, void*) override { Put(k, 'p', 0); }
#define GET(T) NVSDK_NGX_Result Get(const char*, T*) const override { return NVSDK_NGX_Result_FAIL_UnsupportedParameter; }
    GET(float) GET(double)
    GET(ID3D11Resource*) GET(ID3D12Resource*)
#undef GET
    template<class T> NVSDK_NGX_Result Read(const char* k, T* v, char type) const
    {
        auto i = values.find(k);
        if (i == values.end() || i->second.type != type) return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *v = T(i->second.number);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result Get(const char* k, unsigned* v) const override { return Read(k, v, 'u'); }
    NVSDK_NGX_Result Get(const char* k, int* v) const override { return Read(k, v, 'i'); }
    NVSDK_NGX_Result Get(const char* k, unsigned long long* v) const override { return Read(k, v, 'q'); }
    void* callback{};
    NVSDK_NGX_Result Get(const char* k, void** v) const override
    {
        if (!callback || std::string(k) != "DLSSNRGetStatsCallback")
            return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *v = callback;
        return NVSDK_NGX_Result_Success;
    }
    void Reset() override { values.clear(); }
    bool Is(const char* k, char type, double number) const
    {
        const auto i = values.find(k);
        return i != values.end() && i->second.type == type && i->second.number == number;
    }
};

unsigned callbacks{};
NVSDK_NGX_Result __cdecl FakeStats(NVSDK_NGX_Parameter* p)
{
    ++callbacks;
    p->Set(NVSDK_NGX_Parameter_SizeInBytes, 5ull << 30);
    p->Set(NVSDK_NGX_Parameter_OptLevel, 40u);
    p->Set(NVSDK_NGX_Parameter_IsDevSnippetBranch, 0u);
    return NVSDK_NGX_Result_Success;
}

void NVSDK_CONV SearchLog(const char*, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {}

void SearchTests()
{
    using Info = NVSDK_NGX_FeatureCommonInfo;
    constexpr unsigned api = NVSDK_NGX_Version_API;
    const wchar_t* const paths[] = { L"D:\\Game\\DLSS", L"D:\\Game\\SL" };
    const auto matches = [](const Info* info, std::initializer_list<const wchar_t*> expected) {
        if (!info || !info->PathListInfo.Path || info->PathListInfo.Length != expected.size()) return false;
        unsigned i = 0;
        for (const auto* path : expected)
        {
            const auto* value = info->PathListInfo.Path[i++];
            if (!value || std::wcscmp(value, path)) return false;
        }
        return true;
    };
    Info game{};
    game.PathListInfo = { paths, 2 };
    game.InternalData = reinterpret_cast<NVSDK_NGX_FeatureCommonInfo_Internal*>(&game);
    game.LoggingInfo = { &SearchLog, NVSDK_NGX_LOGGING_LEVEL_VERBOSE, true };
    NgxSearch s{};
    for (unsigned version : { 0x14u, 0x15u })
    {
        const auto* r = s.Extend(&game, version, L"D:\\Game\\Bin", L"D:\\Game\\NR");
        Check(r != &game && matches(r, { paths[0], paths[1], L"D:\\Game\\Bin", L"D:\\Game\\NR" }) &&
              r->InternalData == game.InternalData && r->LoggingInfo.LoggingCallback == &SearchLog &&
              r->LoggingInfo.MinimumLoggingLevel == NVSDK_NGX_LOGGING_LEVEL_VERBOSE &&
              r->LoggingInfo.DisableOtherLoggingSinks, "NGX search: keep host paths first, internal data and logging");
    }
    const auto* legacy = s.Extend(&game, 0x13, nullptr, L"D:\\Game\\NR");
    Check(matches(legacy, { paths[0], paths[1], L"D:\\Game\\NR" }) && legacy->InternalData == game.InternalData &&
          !legacy->LoggingInfo.LoggingCallback && !legacy->LoggingInfo.DisableOtherLoggingSinks &&
          legacy->LoggingInfo.MinimumLoggingLevel == NVSDK_NGX_LOGGING_LEVEL_OFF,
          "NGX search: 0x13 ends at InternalData, no stale logger");
    Check(s.Extend(&game, api, L"d:\\GAME\\dlss\\", L"d:\\game\\sl") == &game &&
          s.Extend(&game, api, L"", nullptr) == &game && !s.Extend(nullptr, api, nullptr, L""),
          "NGX search: duplicate or missing folders pass through");
    Check(matches(s.Extend(nullptr, api, L"D:\\Game", L"d:\\GAME\\"), { L"D:\\Game" }) &&
          matches(s.Extend(nullptr, api, L"", L"D:\\NR"), { L"D:\\NR" }),
          "NGX search: null host, append only distinct nonempty folders");
    Check(s.Extend(&game, api + 1, nullptr, L"D:\\NR") == &game &&
          game.PathListInfo.Path == paths && matches(&game, { L"D:\\Game\\DLSS", L"D:\\Game\\SL" }) &&
          game.LoggingInfo.LoggingCallback == &SearchLog, "NGX search: future ABI passes through, original untouched");
    Info bad{};
    bad.PathListInfo = { nullptr, 1 };
    Check(s.Extend(&bad, api, nullptr, L"D:\\NR") == &bad, "NGX search: missing host array passes through");
    const wchar_t* full[65];
    for (auto& path : full) path = paths[0];
    bad.PathListInfo = { full, 65 };
    Check(s.Extend(&bad, api, nullptr, L"D:\\NR") == &bad, "NGX search: oversized host array passes through");
    bad.PathListInfo.Length = 64;
    const auto* limit = s.Extend(&bad, api, L"D:\\Game", L"D:\\NR");
    Check(limit && limit->PathListInfo.Length == 66 && limit->PathListInfo.Path &&
          !std::wcscmp(limit->PathListInfo.Path[64], L"D:\\Game") &&
          !std::wcscmp(limit->PathListInfo.Path[65], L"D:\\NR"), "NGX search: room for both folders at the limit");

    NgxPathStore store;
    wchar_t host[] = L"A:\\Host", caller[] = L"A:\\Caller", local[] = L"A:\\Local";
    const wchar_t* array[]{host, nullptr};
    game.PathListInfo = {array, 2};
    s.Extend(&game, api, caller, local);
    auto* first = store.Copy(s, &game);
    store.Commit(first, true);
    host[0] = caller[0] = local[0] = L'B';
    array[0] = nullptr;
    s.Extend(nullptr, api, caller, local);
    auto* second = store.Copy(s, &bad);
    store.Commit(second, true);
    store.Commit(store.Copy(s, &game), false);
    const auto* p = first ? first->search.info.PathListInfo.Path : nullptr;
    Check(p && first->search.info.PathListInfo.Length == 4 && p[0] && !p[1] && p[2] && p[3] &&
          !wcscmp(p[0], L"A:\\Host") && !wcscmp(p[2], L"A:\\Caller") && !wcscmp(p[3], L"A:\\Local") &&
          first->search.info.LoggingInfo.LoggingCallback == &SearchLog && store.first == second,
          "NGX search: retained strings, array, null entries and logger survive caller reuse and a failed Init");
    store.Close(&game);
    Check(second && store.first == second && !second->next &&
          matches(&second->search.info, {L"B:\\Caller", L"B:\\Local"}),
          "NGX search: closing a device preserves another device's Init");
    store.Commit(store.Copy(s, &bad), true);
    store.Close(&bad, true);
    Check(store.first && store.first->next == second && second && second->deferred &&
          matches(&second->search.info, {L"B:\\Caller", L"B:\\Local"}),
          "NGX search: nonzero shutdown output retains both snapshots");
    auto* reused = store.Copy(s, &bad);
    store.Commit(reused, true);
    store.Commit(store.Copy(s, &game), true);
    store.Close(&game);
    Check(reused && store.first == reused && !reused->next && !reused->deferred,
          "NGX search: final shutdown drains deferred paths without draining a new Init");
    store.Close(&bad, true);
    store.Close(&bad);
    Check(!store.first, "NGX search: final shutdown can also use the original device");
    store.Commit(store.Copy(s, &game), true);
    store.Close(&game, true);
    store.Close(nullptr);
    Check(!store.first && !NgxSearch::Supported(0x11) && !NgxSearch::Supported(0x16),
          "NGX search: global shutdown drains paths, no assumed future layout");
}

void ConcurrencyTests()
{
    using namespace NgxLife;
    // First hold a real host read in another thread. Verify the two separate
    // locks at each boundary without relying on a scheduler delay.
    std::atomic<int> step{};
    const auto advance = [&](int k) { step.store(k); step.notify_all(); };
    const auto wait = [&](int k) { while (step.load() < k) step.wait(k - 1); };
    std::thread host([&] {
        Session([&] {
            Driver<false>([&] {
                advance(1);
                wait(2);
                return NVSDK_NGX_Result_Success;
            });
            advance(3); // core has returned, but the borrowed parameter has not
            wait(4);
            return NVSDK_NGX_Result_Success;
        });
    });
    const auto available = [](SRWLOCK& lock) {
        if (!TryAcquireSRWLockExclusive(&lock)) return false;
        ReleaseSRWLockExclusive(&lock);
        return true;
    };
    wait(1);
    Check(!available(driver) && !available(sessions), "NGX: active host call excludes private work and shutdown");
    advance(2);
    wait(3);
    Check(available(driver) && !available(sessions), "NGX: restoration drops driver lock but still excludes shutdown");
    advance(4);
    host.join();
    const auto ok = [] { return NVSDK_NGX_Result_Success; };
    Check(Session<true>(ok) == NVSDK_NGX_Result_Success &&
          Driver<true>([&] { return Session<true>(ok); }) == NVSDK_NGX_Result_FAIL_Denied &&
          available(sessions) && available(driver), "NGX: shutdown after drain works, never waits on its own call");

    std::atomic<int> active{};
    std::atomic<unsigned> overlaps{};
    const auto render = [&] {
        for (int i = 0; i < 2000; ++i)
            Session([&] { return Driver<false>([&] {
                if (active.fetch_add(1) < 0) ++overlaps;
                if (active.fetch_sub(1) <= 0) ++overlaps;
                return NVSDK_NGX_Result_Success;
            }); });
    };
    std::thread a(render), b(render);
    for (int i = 0; i < 2000; ++i)
        Driver<true>([&] {
            if (active.exchange(-1) != 0) ++overlaps;
            if (active.exchange(0) != -1) ++overlaps;
            return NVSDK_NGX_Result_Success;
        });
    a.join();
    b.join();
    Check(!overlaps && !active, "NGX: 4000 host and 2000 private calls never overlap across the boundary");
}

void RuntimeTests()
{
    Parameters p;
    const auto missing = ReadNrCaps(&p);
    Check(missing.available < 0 && missing.update < 0 && !missing.HasMinimum() && !missing.initKnown,
          "runtime: missing values stay unknown");
    p.Set("DLSSNR.Available", 0);
    p.Set("DLSSNR.NeedsUpdatedDriver", 1u);
    p.Set("DLSSNR.MinDriverVersionMajor", 615u);
    p.Set("DLSSNR.MinDriverVersionMinor", 0);
    p.Set("DLSSNR.FeatureInitResult", 0xbad00004u);
    const auto registry = ReadNrCaps(&p);
    Check(registry.available == 0 && registry.DriverWarning(false) && !registry.DriverWarning(true) &&
          registry.HasMinimum() && registry.major == 615 && registry.minor == 0 && registry.initKnown &&
          registry.init == 0xbad00004u, "runtime: signed/unsigned, registry advisory only");
    p.Set("DLSSNR.Available", 2u);
    p.Set("DLSSNR.NeedsUpdatedDriver", -1);
    p.Set("DLSSNR.MinDriverVersionMinor", -1);
    const auto bad = ReadNrCaps(&p);
    Check(bad.available < 0 && bad.update < 0 && !bad.HasMinimum(), "runtime: invalid values ignored");
    const auto owner = GetModuleHandleW(nullptr);
    ModelCapabilities cc{310, 9, 16, 0};
    Check(!NrModelIdentity(L"arbitrary.dll", cc, true), "runtime: a version alone does not identify a snippet");
    cc.weightsCcSmall = true;
    Check(NrModelIdentity(L"nvngx_dlssnr_310.9.16.dll", cc, true) &&
          !NrModelIdentity(L"nvngx_dlssnr_310.9.16.dll", cc, false) &&
          NrModelIdentity(L"NVNGX_DLSSNR.DLL", {}, false), "runtime: versioned owner requires callback and weights");
    Parameters old, create, evaluate;
    void* addr{};
    Check(!NrStatsOwner(&old, addr) && !NrFreshCaps(nullptr, &old, &create, &evaluate) &&
          !NrFreshCaps(&create, &old, &create, &evaluate) && !NrFreshCaps(&evaluate, &old, &create, &evaluate) &&
          !NrFreshCaps(&old, &old, &create, &evaluate) && NrFreshCaps(&p, &old, &create, &evaluate),
          "runtime: lazy capability refresh cannot alias create, evaluate or the previous snapshot");
    p.callback = &p;
    Check(!ReadNrStats(&p, owner).statsKnown, "runtime: never call a data address");
    p.callback = reinterpret_cast<void*>(&FakeStats);
    Check(NrStatsOwner(&p, addr) == owner && callbacks == 0,
          "runtime: inspect a newly published callback without calling it");
    Check(!ReadNrStats(&p, nullptr).statsKnown && !ReadNrStats(&p, GetModuleHandleW(L"kernel32.dll")).statsKnown &&
          callbacks == 0, "runtime: unknown or wrong module cannot be called");
    const auto measured = ReadNrStats(&p, owner);
    Check(callbacks == 1 && measured.statsKnown && measured.bytesKnown && measured.MiB() == 5120 &&
          measured.opt == 40 && measured.dev == 0, "runtime: validated callback and 64-bit allocation");
    BindNrDistortion(&p, {reinterpret_cast<ID3D12Resource*>(&p), 1, 2, 50, 64});
    Check(p.Is("DLSSNR.BidirectionalDistortionField", 'b', 1) &&
          p.Is("DLSSNR.BidirectionalDistortionFieldSubrectWidth", 'u', 50), "runtime: typed lens input");
    BindNrDistortion(&p);
    Check(p.Is("DLSSNR.BidirectionalDistortionField", 'b', 0) &&
          p.Is("DLSSNR.BidirectionalDistortionFieldSubrectBaseX", 'u', 0) &&
          p.Is("DLSSNR.BidirectionalDistortionFieldSubrectBaseY", 'u', 0) &&
          p.Is("DLSSNR.BidirectionalDistortionFieldSubrectWidth", 'u', 0) &&
          p.Is("DLSSNR.BidirectionalDistortionFieldSubrectHeight", 'u', 0), "runtime: fully clear a reused block");
}
}

void FocusTests()
{
    using namespace NrBudget;
    using namespace NrFocus;
    Controller c{};
    c.Configure(3840,2160,2,0,Block::None,true);
    for(unsigned i=0;i<30;++i) c.Update(3.2f,true,5.4f,true);
    Search s{};
    s.Plan(c.profile,c.applied);
    const Size native{3840,2160};
    const auto estimated=s.trials[1].grid;
    Check(s.count>=5 && s.count<=capacity && s.trials[0].grid==native && c.locked==native,
          "focus: hold live grid pending independent comparison");
    s.extras=.4f; s.trials[0].ms=3.8f;
    Check(s.NearLimit(2.82f) && s.NearLimit(2.75f) && !s.NearLimit(3.2f),
          "focus: retime candidates close to either side of the target including overhead");
    s.Reprice(c.profile,4.1f);
    bool guarded=true, retained=false;
    for(unsigned i=1;i<s.count;++i) {
        const auto grid=s.trials[i].grid;
        retained|=grid==estimated;
        guarded&=grid==Screen(grid,2) && grid.w%8==0 && grid.h%8==0;
        for(unsigned j=0;j<i;++j) guarded&=grid!=s.trials[j].grid;
    }
    Check(s.trials[1].grid!=estimated && retained && guarded && c.profile.nativeMs==5.4f && c.locked==native,
          "focus: warm prices recenter guarded unique candidates without moving the slider");
    Search a=s;
    a.count=5;
    a.trials[1]={{2048,1152},2.6f,.01f,.002f,.001f};
    a.trials[2]={{3072,1728},2.7f,.008f,.002f,.010f};
    a.trials[3]={{3200,1800},2.9f,.003f,.001f,.001f};
    a.trials[4]={{1920,1080},2.2f,.009f,.020f,.001f};
    Check(a.Select()==1,"focus: reject unstable, over-budget and false-edge wins");
    auto tmp=a.trials[2];a.trials[2]=a.trials[1];a.trials[1]=tmp;
    Check(a.Select()==2, "focus: image scores ignore candidate order and resolution");
    a.trials[4].edge=.002f;a.trials[4].rgb=.0101f;
    Check(a.Select()==4,"focus: insignificant error difference buys the cheaper candidate");
    a.target=1.f;
    Check(!a.Select(),"focus: no fabricated fit when the whole sweep exceeds budget");
    a.target=5.f;
    a.Reprice(c.profile,4.2f);
    Check(a.count==1,"focus: an affordable warm native reference needs no scaling");
    c.Commit({2456,1384});
    for(unsigned i=0;i<600;++i) c.Update(3.2f,true,i%2?19.f:.4f,true);
    Check(c.locked==Size{2456,1384},"focus: real-time load cannot move a between-tier winner");
    c.Update(0,false,0,true);
    Check(c.locked==native,"focus: off cancels even a deferred request");
    for(unsigned i=0;i<16;++i) c.Update(0,true,5.f,true);
    for(float target:{0.f,.1f,6.f}) {
        s.Plan(c.profile,target);
        Check(!s.count,"focus: skip disabled, floor and native requests");
    }
    auto unknown=c.profile;
    unknown.testedPreset=0;
    s.Plan(unknown,3.7f);
    Check(!s.count,"focus: unverified model gets the original screened budget path");
    static Patch patches[NR_FOCUS_POINTS]{};
    Trial t{};
    Check(!Measure(patches,t),"focus: a blank screen cannot pick a size");
    for(auto& v:patches) v={.02f,.04f,.01f,.08f};
    Check(Measure(patches,t) && std::fabs(t.rgb-.02f)<.00001f && std::fabs(t.edge-.04f)<.00001f,
          "focus: reduce 2304 sites at constant error");
    patches[37].drift=NAN;
    Check(!Measure(patches,t),"focus: invalid GPU statistics fall back");
    Check(Median3(11,2,3)==3 && Median3(2,3,11)==3 && Median3(3,11,2)==3,
          "focus: one timing outlier cannot dominate the median");
}
void PairFocusTests()
{
    using namespace NrBudget;
    using namespace NrFocus;
    Profile p{3840,2160,full,1,Block::None,10.f,.30f};
    const Size native{p.width,p.height};
    Search s{};
    s.Plan(p,3.f,true);
    Check(s.count>=3 && s.mixedStart && s.trials[s.mixedStart].preset==2 &&
          s.trials[s.mixedStart].second==Size{1920,1080},
          "dual focus: test the alternate model even below the estimated floor");
    s.Plan(p,7.2f,true);
    Check(s.count<=14 && s.count>2 && s.trials[0].grid==native && s.trials[0].second==native &&
          s.trials[0].preset==1,"dual focus: full same-model reference on the selected P1 preset");
    s.trials[0].ms=9.f;
    s.extras=1.f;
    s.Reprice(p,10.f,4.5f);
    Search limited=s;
    limited.DropMixed();
    bool sameOnly=limited.count<s.count, split=false;
    for(unsigned i=1;i<limited.count;++i)
    {
        auto& t=limited.trials[i];
        t.ms=6.f;
        limited.RefinePairs(p,i);
        sameOnly&=t.preset==1;
        split|=t.grid!=t.second;
    }
    Check(sameOnly && split,"dual focus: losing mixed-model headroom keeps independent size search");

    // A known synthetic price curve. Both passes cost 3.5 ms at full
    // resolution, the alternate P2 costs half that. No fixed ratio in Plan.
    bool preserved=true, firstBigger=false, secondBigger=false;
    float sameArea=0,mixedArea=0;
    for(unsigned i=1;i<s.count;++i)
    {
        auto& t=s.trials[i];
        const float a=Search::Area(p,t.grid), b=Search::Area(p,t.second);
        t.ms=2+3.5f*a+(t.preset==1 ? 3.5f : 1.75f)*b;
        const Trial measured=t;
        s.RefinePairs(p,i);
        preserved&=i<s.count && t.grid==measured.grid && t.second==measured.second &&
                   t.preset==measured.preset && t.ms==measured.ms;
        firstBigger|=a>b;
        secondBigger|=b>a;
        if(t.grid==t.second && t.ms+s.extras<=s.target+.05f)
        {
            auto& best=t.preset==1?sameArea:mixedArea;
            best=std::fmax(best,a);
        }
    }
    Check(preserved && s.trials[0].ms==9.f && firstBigger && secondBigger && mixedArea>sameArea+.10f,
          "dual focus: measured P2 savings buy pixels, both directions tested, finished trials untouched");
    for(unsigned i=1;i<s.count;++i) s.trials[i].ms=0;
    auto& mixed=s.trials[s.mixedStart];
    mixed.ms=6.f;
    mixed.rgb=.002f;
    s.trials[1].ms=5.8f;
    s.trials[1].rgb=.009f;
    s.trials[2].ms=1.f;
    s.trials[2].drift=NAN;
    Check(s.Select()==s.mixedStart && s.Cheapest()==1,"dual focus: invalid statistics and skipped candidates cannot win");
    mixed.ms=6.34f;
    Check(s.Select()==s.mixedStart,"dual focus: a large fidelity win may use the 3 percent retimed margin");
    mixed.ms=6.46f;
    Check(s.Select()==1,"dual focus: outside the retimed margin keep the in-budget pair");
    mixed.ms=6.f;
    s.target=3.f;
    Check(!s.Select() && s.Cheapest()==1,"dual focus: no fit reports fastest valid candidate");
    mixed.ms=s.trials[1].ms=0;
    Check(!s.Cheapest(),"dual focus: no measured fallback if every candidate failed");

    bool safe=true;
    for(Size out : {native,Size{3440,1440},Size{1920,1080},Size{1366,768},Size{320,180}})
        for(unsigned preset : {1u,2u})
            for(float target : {4.8f,7.3f,9.9f})
            {
                p.width=out.w;p.height=out.h;p.testedPreset=preset;
                s.Plan(p,target,true);
                s.trials[0].ms=11;
                s.Reprice(p,11.f,3.f);
                safe&=s.count>=2 && s.count<=14;
                auto legal=[&](Size grid,unsigned model) {
                    return grid==out || (grid.w*2>=out.w && grid.h*2>=out.h &&
                        grid.w<out.w && grid.h<out.h && grid.w%8==0 && grid.h%8==0 &&
                        Screen(grid,model)==grid);
                };
                for(unsigned i=0;i<s.count;++i)
                {
                    const auto& t=s.trials[i];
                    safe&=(t.preset==1 || t.preset==2) && legal(t.grid,preset) && legal(t.second,t.preset);
                    for(unsigned j=0;j<i;++j)
                        safe&=t.grid!=s.trials[j].grid || t.second!=s.trials[j].second || t.preset!=s.trials[j].preset;
                }
            }
    Check(safe,"dual focus: bounded, distinct and aligned pairs with per-model exclusions on each axis");
    s.Plan(p,7.3f,false);
    Check(s.count<=8 && !s.trials[1].preset && s.trials[1].second==Size{},"dual focus: single pass keeps its old cap");
}
void BudgetTests()
{
    using namespace NrBudget;
    Controller c{};
    {
        Controller pair{};
        const unsigned ui=Route(0,false,true,Mode(true,true));
        const unsigned early=Route(0,false,true,Mode(false,true));
        pair.Configure(3840,2160,1,ui,Block::None,true);
        pair.profile.nativeMs=20; pair.applied=12;
        pair.Commit({3840,2160},{2560,1440},2);
        Check(!pair.NativeReference() && pair.profile.tier!=full,
              "dual focus: a smaller P2 must not reprice the full reference");
        pair.Configure(3840,2160,1,early,Block::None,true);
        for(unsigned i=0;i<80;++i) pair.Update(12,true,i%2?3.f:30.f,true);
        Check(pair.locked==Size{3840,2160} && pair.second==Size{2560,1440} && pair.secondPreset==2,
              "dual focus: P2 and native P1 survive route fallback and cost swings");
        pair.Update(0,true,10);
        Check(pair.locked==Size{3840,2160} && !pair.second.w && !pair.secondPreset,
              "dual focus: budget off restores the shared full-size pair");
    }
    auto feed = [&](unsigned n, float ms, float request = 4.f) {
        for (unsigned j = 0; j < n; ++j) c.Update(request, true, ms);
    };
    c.Configure(3840,2160,1,0,Block::None,true);
    feed(15,7);
    Check(c.profile.tier == full, "warm up native before budgeting");
    feed(1,7);
    const unsigned start = c.profile.tier;
    Check(start > 0 && start < full && c.profile.Estimate(start) <= 4.01f, "select affordable subrect");
    const auto grid=c.locked;
    const float blue=MarkCost(c.profile,4);
    Check(Hint(c.profile,4)==Mark::Speed && c.profile.Grid(4)==Size{2560,1440} &&
          c.profile.Choose(Snap(c.profile,blue-.02f,.04f))==4, "4K speed mark snaps to 2560x1440");
    Check(Hint(c.profile,6)==Mark::None && Hint(c.profile,7)==Mark::None &&
          Hint(c.profile,8)==Mark::None, "4K one-sided and inconsistent wins have no mark");
    feed(512,10);
    feed(512,1);
    Check(c.profile.tier==start && c.locked==grid && MarkCost(c.profile,4)==blue,
          "sustained load shifts neither the texture grid nor the slider detents");
    c.Update(.1f,false,0);
    Check(c.profile.tier==0,"committed target applies immediately on the calibrated curve");
    for (int n=0;n<240;++n) c.Update(.1f,false,0);
    Check(c.profile.tier == 0 && c.profile.nativeMs==7, "missing samples do not move a locked grid");
    c.Update(0,false,0);
    Check(c.profile.tier == full && !c.profile.nativeMs, "off restores native and requests fresh calibration");
    for (Block block : {Block::Timing,Block::TypedLoad,Block::Model,Block::Size,Block::Rejected})
    {
        c.Configure(3840,2160,1,0,block);
        feed(200,8);
        Check(c.profile.tier == full, "unsupported paths stay native");
    }
    c.Configure(2560,1440,2,0,Block::None,true);
    feed(16,4,0);
    const auto& p = c.profile;
    const float mark = MarkCost(p,9);
    Check(p.Choose(Snap(p,mark-.02f,.04f)) == 9 && Hint(p,9)==Mark::Fidelity &&
          p.Grid(9)==Size{2240,1264}, "1440p gold beats both neighbors");
    Check(Hint(p,4)==Mark::None && Hint(p,6)==Mark::None && Hint(p,7)==Mark::Speed &&
          p.Grid(7)==Size{2048,1152}, "1440p 8/10 quality wins fail, 10/10 speed wins qualify");
    Check(Snap(p,mark-.05f,.04f)==mark-.05f, "dragging outside detent is continuous");
    c.Configure(2560,1440,1,0,Block::None);
    Check(!p.testedPreset && Hint(p,9)==Mark::None && p.Grid(9)==p.Raw(9),
          "other DLLs inherit neither marks nor substitutions");
    c.Configure(3440,1440,2,0,Block::None,true);
    Check(!p.nativeMs && Hint(p,4)==Mark::None && Side(3440,full)==3440, "no invented ultrawide hints");
    feed(16,7,.1f);
    Check(p.Raw(0)==Size{1720,720} && p.Grid(0)==Size{1712,720} && c.locked==p.Grid(0) &&
          p.Area(0)==float(1712*720)/float(3440*1440), "ultrawide avoids measured outlier and prices the replacement");
    for (unsigned i=0;i<1024;++i)
    {
        c.Configure(3440,1440,2,Route(0,true,true,Mode(i%3==0,false)),Block::None,true);
        c.Update(.1f,i%4!=0,i%2?77.f:.3f);
    }
    Check(c.locked==Size{1712,720} && p.nativeMs==7 && p.tier==0,
          "substituted grid survives UI route churn, stalls and sustained load");
    c.Update(0,false,0);
    Check(c.locked==Size{3440,1440} && !p.nativeMs, "off always restores exact native dimensions");
    c.Configure(1920,1080,2,0,Block::None,true);
    feed(16,10,0);
    Check(p.Raw(10)==Size{1728,976} && p.Grid(10)==Size{1712,960} && p.Choose(p.Estimate(10))==10,
          "1080p FP8 prices the measured substitute in the 90 percent tier");
    c.Update(p.Estimate(10),false,0);
    Check(c.locked==p.Grid(10) && p.tier==10, "exact budget selects the previewed pair");
    c.Configure(1920,1080,1,0,Block::None,true);
    Check(p.Grid(10)==p.Raw(10) && !p.nativeMs, "an FP8-only guard cannot remove an HT size");
    c.Configure(1720,720,2,0,Block::None,true);
    Check(p.Grid(full)==Size{1720,720}, "excluded subrect is still legal as a native output");
    Check(Screen({1704,960},1)==Size{1704,960} && Screen({1704,952},1)==Size{1696,944} &&
          Screen({1704,968},2)==Size{1696,960} && Screen({2248,1264},1)==Size{2240,1264} &&
          Screen({3072,1720},2)==Size{3072,1712} && Screen({3072,1736},1)==Size{3072,1728} &&
          Screen({1720,720},0)==Size{1720,720}, "bad pairs do not blacklist entire widths, heights or model builds");
    bool consistent=true;
    for (unsigned y=64;y<=2160;y+=8)
        for (unsigned x=64;x<=3840;x+=8)
            for (unsigned model : {1u,2u})
            {
                const auto [a,b]=Screen({x,y},model);
                consistent &= a<=x && b<=y && x-a<=16 && y-b<=16 && a%8==0 && b%8==0 &&
                              Screen({a,b},model)==Size{a,b};
            }
    Check(consistent,"through 4K all repairs are bounded, aligned, never more expensive in pixels and idempotent");
    bool reachable=true;
    for (const auto& r : repairs)
        for (unsigned model : {1u,2u})
            if (r.presets & model)
            {
                c.Configure(2u*r.w,2u*r.h,model,0,Block::None,true);
                feed(16,6,.1f);
                reachable &= p.tier==0 && c.locked==Size{r.x,r.y} && c.locked==p.Grid(0);
                for (unsigned j=1;j<=full;++j)
                    reachable &= p.Estimate(j)>p.Estimate(j-1);
            }
    Check(reachable,"every measured replacement is reachable and preserves tier ordering");
    c.Configure(3440,1440,2,0,Block::None);
    feed(16,7);
    c.Configure(3440,1440,1,0,Block::None);
    Check(!p.nativeMs && p.tier==full, "preset changes invalidate timing");
    feed(16,7);
    // Replay the HDR10 -> RR -> HDR10 fallback sequence from a 4K UI trace.
    for (bool two : {false,true})
    {
        const float target=two?7.29f:3.66f;
        const unsigned late=Route(0x08000000u,true,true,Mode(true,two));
        const unsigned early=Route(0,true,true,Mode(false,two));
        Check(c.Configure(3840,2160,2,late,Block::None) && !p.nativeMs && p.tier==full,
              "pass count and output changes need fresh calibration");
        feed(16,two?9.243f:4.698f,target);
        const unsigned before=p.tier;
        Check(before!=full && c.Configure(3840,2160,2,early,Block::None) && p.tier==before,
              "UI loss keeps the exact grid on the first fallback frame");
        feed(90,two?8.866f:4.392f,target);
        Check(c.Configure(3840,2160,2,late,Block::None) && p.tier==before,
              "UI restoration has no intermediate full-size frame");
        feed(240,two?9.047f:4.664f,target);
        Check(p.tier==before && p.Choose(target)==before,"restored route keeps locked size");
    }
    c.Configure(3840,2160,2,Route(0,true,true,Mode(false,true)),Block::None);
    c.Update(0,false,0);
    feed(16,8.618f,7.02f);
    const float reference=p.Estimate(8);
    feed(320,14.183f,7.02f);
    feed(320,6.228f,7.02f);
    Check(p.tier==8 && p.Estimate(8)==reference && Side(p.width,p.tier)==3200,
          "4K dual 7.02 ms calibration holds the unmarked 3200x1800 tier across load changes");
    Check(!UiPixels::PeakError(0, .75f, 12.f/1023.f, false, false) &&
          !UiPixels::PeakError(0, 8.f, .80f, true, false) &&
          UiPixels::PeakError(0, .75f, 16.f/1023.f, false, false) &&
          UiPixels::PeakError(0, 8.f, 1.f, true, false),
          "native UI accepts bounded HDR scene detail but rejects a broken peak");
    Check(UiPixels::PeakError(.01f, .75f, 1.f/1023.f, false, false) &&
          UiPixels::PeakError(.5f, 8.f, .001f, true, true) &&
          !UiPixels::PeakError(0, 8.f, 8.f, true, true),
          "even partial bright UI stays exact while the split marker can change the scene");
    UiPixels::Metrics k{};
    k.zero=89945;k.clean=88965;k.busyTiles=156;k.diff=k.zero*.000346;
    Check(!UiPixels::Consistent(k,false) && UiPixels::Consistent(k,true),"marginal 4K pair can only sustain a verified route");
    k.zero=88505;k.clean=87395;k.busyTiles=153;k.diff=k.zero*.000636;
    Check(UiPixels::Consistent(k,true),"second 4K local discrepancy keeps its pairing");
    k.bad=1;
    Check(!UiPixels::Consistent(k,true),"invalid samples fail even after verification");
    k.bad=0;k.clean=86000;
    Check(!UiPixels::Consistent(k,true),"larger disagreement rejects the pair");
    k.clean=87400;k.busyTiles=80;
    Check(!UiPixels::Consistent(k,true),"insufficient spatial support rejects marginal pairs");
    k.busyTiles=153;k.diff=k.zero*.002;
    Check(!UiPixels::Consistent(k,true),"excessive average discrepancy rejects marginal pairs");
}

int wmain(int argc, wchar_t** argv)
{
    SearchTests();
    ConcurrencyTests();
    RuntimeTests();
    BudgetTests();
    FocusTests();
    PairFocusTests();
    {
        using namespace NrLayers;
        Calibration cal{};
        uint32_t data[points]{};
        auto fill=[&](int fine,int broad,bool dc) {
            for(unsigned i=0;i<points;++i) {
                const int sign=i%2?1:-1;
                data[i]=unsigned(256+fine*sign)|(unsigned(256+broad*(dc?1:sign))<<9)|((10+i%25)<<18);
            }
        };
        cal.Accept(data);
        Check(!cal.count,"pass 2 ignores empty or masked frames");
        fill(10,100,true);
        for(auto& v:data) v=(v&0x3ffffu)|(15u<<18);
        cal.Accept(data);
        Check(!cal.count,"pass 2 ignores flat loading screens");
        fill(10,30,false);
        for(unsigned i=0;i<frames-1;++i) cal.Accept(data);
        Check(!cal.locked && cal.visibility==0 && cal.model.tone==1,"no partial fit during acquisition");
        fill(160,190,true);
        cal.Accept(data);
        Check(cal.locked && !cal.fallback && cal.model.structure==1 && cal.model.tone==1 && cal.model.intensity==1,
              "pass 2 median ignores an extreme frame without boosting weak detail");
        Calibration over{};
        fill(20,85,true);
        for(unsigned i=0;i<frames;++i) over.Accept(data);
        Check(over.model.structure==1 && over.model.tone==.75f,"coherent exposure overshoot limits only lighting");
        bool smooth=true;
        for(unsigned i=0;i<56;++i) {
            const float old=over.visibility;
            over.Advance();
            smooth &= old<=over.visibility && over.visibility-old<.032f && (i>=8 || over.visibility==0);
        }
        Check(smooth && over.visibility==1,"hidden history warm-up followed by monotone bounded fade");
        const auto held=over.model;
        fill(150,200,false);
        for(unsigned i=0;i<600;++i) { over.Accept(data); over.Advance(); }
        Check(over.model.tone==held.tone && over.model.structure==held.structure && over.attempts==frames && over.visibility==1,
              "pass 2 stays locked after a scene change");
        Calibration detail{};
        fill(145,20,false);
        for(unsigned i=0;i<frames;++i) detail.Accept(data);
        Check(detail.model.structure==.90f && detail.model.tone==1 && detail.model.intensity==1,"strong texture leaves lighting independent");
        Calibration clipped{};
        fill(110,120,false);
        for(unsigned i=0;i<frames;++i) clipped.Accept(data);
        Check(clipped.model.intensity==.94f && clipped.model.tone==1 && clipped.model.structure==1,
              "unit-mix clipping damps the second inference without moving either slider");
        Calibration resets{};
        for(unsigned i=0;i<240;++i) resets.StartFrame(true);
        Check(resets.fallback && resets.visibility==1,"constant game resets cannot starve the second pass");
        Calibration empty{};
        fill(0,0,false);
        for(unsigned i=0;i<maxAttempts;++i) empty.Accept(data);
        Check(empty.fallback && empty.locked && empty.model.tone==1 && empty.model.structure==1,
              "no useful signal locks unchanged baseline");
    }
    const ModelCapabilities old { 310, 8, 0, 0 }, fresh { 310, 9, 16, 0 }, unknown { 310, 10, 0, 0 };
    Check(old.Known() && !old.MaskBlend() && old.DefaultPreset() == 1, "310.8 legacy capabilities");
    Check(fresh.Known() && fresh.MaskBlend() && fresh.DefaultPreset() == 2, "310.9 capabilities");
    Check(!unknown.Known() && !unknown.MaskBlend() && unknown.DefaultPreset() == 0, "unknown version is conservative");
    Check(!ModelCapabilities { 310, 9, 16, 1 }.Known(), "do not extrapolate to another revision");
    Check(!ModelCapabilities { 310, 9, 16, 1 }.MultiPreset() && !ModelCapabilities { 310, 9, 16, 1 }.MaskBlend(),
          "another revision without content evidence gets no new controls");
    // A later build whose content still carries both weight sets and the key name: controls on, profile unverified.
    ModelCapabilities later { 310, 9, 20, 0 };
    later.probed = later.weightsHt = later.weightsCcSmall = later.maskBlendKey = true;
    Check(!later.Known() && later.MultiPreset() && later.MaskBlend() && later.DefaultPreset() == 0,
          "unknown build with both weights and the key: controls from content, default unknown");
    Check(later.ResolvePreset(1) == 1 && later.ResolvePreset(2) == 2 && later.ResolvePreset(0) == 0 &&
              later.ResolvePreset(3) == 0, "unknown build resolves only explicit 1/2");
    ModelCapabilities htOnly { 310, 9, 20, 0 };
    htOnly.probed = htOnly.weightsHt = true;
    Check(!htOnly.MultiPreset() && !htOnly.MaskBlend(), "one weight set and no key: no new controls");
    ModelCapabilities legacyContent = old;
    legacyContent.probed = legacyContent.weightsHt = legacyContent.weightsCcSmall = legacyContent.maskBlendKey = true;
    Check(!legacyContent.MultiPreset() && !legacyContent.MaskBlend(), "the 310.8 profile is never widened by content");
    Check(std::string(ModelPresetName(1)) == "HT" && std::string(ModelPresetName(2)) == "CC Small FP8" &&
              std::string(ModelPresetName(0)) == "unknown", "preset names");
    for (unsigned p : { 0u, 1u, 2u, 3u, 0xffffffffu })
    {
        Check(old.ResolvePreset(p) == 1, "legacy fallback is always 1");
        Check(fresh.ResolvePreset(p) == ((p & 0x7fffffff) == 1 ? 1u : 2u), "new shipping fallback is 2");
    }
    ModelSettings m;
    Parameters params;
    params.Set("Sentinel", 99);
    m.preset = { true, 1 };
    ModelFillCreate(&params, 1920, 1080, m);
    Check(params.Is("DLSSNR.Hint.Render.Preset", 'i', 1), "preset is a creation int");
    m.preset = { true, 2 };
    ModelFillCreate(&params, 1920, 1080, m);
    Check(params.Is("DLSSNR.Hint.Render.Preset", 'i', 2), "preset 2 overwrites preset 1");
    m.preset.set = false;
    ModelFillCreate(&params, 1920, 1080, m);
    Check(params.Is("DLSSNR.Hint.Render.Preset", 'i', 0), "default explicitly clears a retained preset");
    Check(params.Is("Sentinel", 'i', 99), "never reset the parameter block or erase callbacks");
    Check(params.Is("DLSSNR.Width", 'u', 1920) && params.Is("DLSSNR.Height", 'u', 1080), "creation dimensions unchanged");

    const ModelSkyMask noSky, sky { true, 0.5f };
    params.values.clear();
    m = {};
    m.maskBlendMode = { true, 3 };
    ModelFillTunables(&params, fresh, m, noSky);
    Check(params.Is("DLSSNR.MaskBlendMode", 'i', 3), "mask blend uses the int overload");
    Check(!params.values.contains("DLSSNR.Hint.Render.Preset"), "never switch presets in the evaluate block");
    m.maskBlendMode.set = false;
    ModelFillTunables(&params, fresh, m, noSky);
    Check(params.Is("DLSSNR.MaskBlendMode", 'i', 0), "Auto with no sky mask explicitly overwrites retained mode 3 with 0");
    Check(params.Is("DLSSNR.UseAutoMask", 'i', 0) && params.Is("DLSSNR.LocalToneStrength", 'f', 1), "legacy per-frame defaults preserved");
    m.maskBlendMode = { true, 0xffffffffu };
    ModelFillTunables(&params, fresh, m, noSky);
    Check(params.Is("DLSSNR.MaskBlendMode", 'i', 0), "invalid blend falls back to 0, not 3");
    for (const auto& caps : { old, unknown })
    {
        Parameters p;
        ModelFillTunables(&p, caps, m, sky);
        Check(!p.values.contains("DLSSNR.MaskBlendMode"), "no new parameter for legacy/unknown profiles");
    }
    for (unsigned mode = 0; mode <= 3; ++mode)
    {
        m.maskBlendMode = { true, mode };
        Check(ModelExternalExcludesAuto(fresh, m, sky) == (mode == 0), "new external mask gating follows mode");
        Check(ModelExternalExcludesAuto(old, m, sky), "legacy external mask always excludes automatic mask");
        Check(!ModelExternalExcludesAuto(fresh, m, noSky), "without an external mask automatic mask is allowed");
    }
    m = {};
    const auto initial = ModelCreateKey(fresh, 1920, 1080, m);
    m.style = { true, 2 }; m.localTone = { true, 0.5f }; m.maskBlendMode = { true, 2 };
    Check(initial == ModelCreateKey(fresh, 1920, 1080, m), "per-evaluate sliders do not change the creation key");
    m.preset = { true, 2 };
    Check(ModelCreateKey(fresh, 1920, 1080, m) == initial,
          "310.9.16.0: default and explicit 2 select the same weights, so no rebuild");
    for (unsigned p : { 1u, 2u, 7u })
    {
        m.preset = { true, p };
        Check(ModelCreateKey(old, 1920, 1080, m) == ModelCreateKey(old, 1920, 1080, ModelSettings {}),
              "310.8: every request selects HT, so no rebuild");
    }
    m.preset = { true, 2 };
    Check(ModelCreateKey(later, 1920, 1080, m) != ModelCreateKey(later, 1920, 1080, ModelSettings {}),
          "unknown build: the raw request is the key");
    m.preset = { true, 1 };
    const auto presetHt = ModelCreateKey(fresh, 1920, 1080, m);
    Check(initial != presetHt, "preset changes the creation key");
    Check(ModelPlanRebuild(fresh, initial, presetHt, 29, 30, false) == ModelRebuild::Keep,
          "cold preset waits with the old model running");
    Check(ModelPlanRebuild(fresh, initial, presetHt, 30, 30, false) == ModelRebuild::SwitchPreset,
          "cold preset keeps the first feature and shares its textures at the throttle boundary");
    Check(ModelPlanRebuild(fresh, presetHt, initial, 1, 30, true) == ModelRebuild::SwitchPreset &&
          ModelPlanRebuild(fresh, initial, presetHt, 2, 30, true) == ModelRebuild::SwitchPreset,
          "either warm preset can be selected before another creation is allowed");
    Check(ModelPlanRebuild(fresh, presetHt, presetHt, 100, 30, true) == ModelRebuild::Keep,
          "stable model never swaps with the cached model");
    Check(ModelPlanRebuild(later, initial, presetHt, 30, 30, false) == ModelRebuild::Recreate,
          "unverified models still rebuild even when both weight resources were detected");
    const auto resized = ModelCreateKey(fresh, 1280, 720, m);
    Check(ModelPlanRebuild(fresh, initial, resized, 29, 30, true) == ModelRebuild::WaitForGeometry,
          "a cached preset cannot bypass the wait for new geometry");
    Check(ModelPlanRebuild(fresh, initial, resized, 30, 30, true) == ModelRebuild::Recreate,
          "new geometry retires both presets");
    m.preset.set = false;
    Check(ModelCreateKey(fresh, 1920, 1080, m) == initial, "restoring default changes creation key back");
    m.autoMask = { true, 1 };
    m.maskBlendMode = { true, 2 };
    Check(ModelMaskBlendActive(fresh, m, sky), "blend acts with an external mask, auto mask and nonzero mode");
    Check(!ModelMaskBlendActive(fresh, m, noSky), "blend needs the external mask");
    Check(!ModelMaskBlendActive(old, m, sky), "blend never acts on 310.8");
    m.autoMask = { true, 0 };
    Check(!ModelMaskBlendActive(fresh, m, sky), "blend needs the auto mask's strengths");
    m.autoMask = { true, 1 };
    m.maskBlendMode = { true, 0 };
    Check(!ModelMaskBlendActive(fresh, m, sky), "mode 0 never blends");

    // Auto (not set): the mode that keeps what the sky and skin sliders ask for.
    auto resolve = [&](float skyStructure, float skin, unsigned automatic, bool present = true) {
        ModelSettings a;
        a.autoMask = { true, automatic };
        if (skin >= 0.0f)
            a.skinStructure = { true, skin };
        return ModelMaskBlendResolve(fresh, a, ModelSkyMask { present, skyStructure });
    };
    Check(resolve(0.6f, 0.5f, 1).mode == 2 && resolve(0.6f, 0.5f, 1).why == ModelBlendWhy::BothDown,
          "Auto: sky and skin both down keep the lower");
    Check(resolve(0.6f, -1.0f, 1).mode == 2, "Auto: sky down, skin following local structure: the lower");
    Check(resolve(1.0f, 0.5f, 1).mode == 2, "Auto: only skin down (sky tone moved): the lower");
    Check(resolve(1.3f, 1.2f, 1).mode == 3 && resolve(1.3f, 1.2f, 1).why == ModelBlendWhy::BothUp,
          "Auto: both up keep the higher");
    Check(resolve(1.3f, -1.0f, 1).mode == 3, "Auto: only sky up: the higher");
    Check(resolve(0.6f, 1.2f, 1).mode == 1 && resolve(1.3f, 0.5f, 1).mode == 1 &&
              resolve(0.6f, 1.2f, 1).why == ModelBlendWhy::Opposite, "Auto: opposite ways average");
    Check(resolve(1.0f, -1.0f, 1).mode == 2 && resolve(1.0f, -1.0f, 1).why == ModelBlendWhy::Untouched,
          "Auto: nothing moved still combines, so the auto mask stays on");
    Check(resolve(0.6f, 0.5f, 0).mode == 0 && resolve(0.6f, 0.5f, 0).why == ModelBlendWhy::NoAutoMask,
          "Auto: auto mask off sends 0 (identical picture, nrprobe T11)");
    Check(resolve(0.6f, 0.5f, 1, false).mode == 0 && resolve(0.6f, 0.5f, 1, false).why == ModelBlendWhy::NoSky,
          "Auto: no sky mask sends 0");
    {
        ModelSettings a;
        a.autoMask = { true, 1 };
        a.localStructure = { true, 0.8f };
        a.skinStructure = { true, 0.9f }; // above local structure: up, even though below 1
        Check(ModelMaskBlendResolve(fresh, a, ModelSkyMask { true, 0.6f }).mode == 1,
              "Auto: skin direction is relative to Local structure");
        Check(!ModelExternalExcludesAuto(fresh, ModelSettings {}, sky),
              "Auto never turns the auto mask off, so it can be switched on with a sky mask");
        Check(ModelMaskBlendResolve(old, a, sky).why == ModelBlendWhy::Unsupported, "Auto on 310.8: unsupported");
        a.maskBlendMode = { true, 3 };
        Check(ModelMaskBlendResolve(fresh, a, ModelSkyMask { true, 0.6f }).mode == 3 &&
                  ModelMaskBlendResolve(fresh, a, ModelSkyMask { true, 0.6f }).why == ModelBlendWhy::Manual,
              "a mode set by hand wins over Auto");
        Parameters p;
        a.maskBlendMode = {};
        ModelFillTunables(&p, fresh, a, ModelSkyMask { true, 0.6f });
        Check(p.Is("DLSSNR.MaskBlendMode", 'i', 1), "Auto's mode is what reaches the model");
    }
    {
        Settings s;
        auto& cfg=s.model;
        const ModelCapabilities tested{310,9,16,0};
        Check(ModelMaterialScale(tested,s)==1.f,"material: no correction without AutoMask");
        cfg.autoMask={true,1u};
        cfg.skinStructure={true,.75f};
        Parameters p;
        ModelFillTunables(&p,tested,cfg,{true,1.f,ModelMaterialScale(tested,s)});
        Check(p.Is("DLSSNR.LocalStructureStrength",'f',2) && p.Is("DLSSNR.SkinStructureStrength",'f',.75) &&
              p.Is("DLSSNR.MaskBlendMode",'i',2),"material: min preserves the absolute skin control");
        cfg.skinStructure={true,1.25f};
        ModelFillTunables(&p,tested,cfg,{true,1.f,ModelMaterialScale(tested,s)});
        Check(p.Is("DLSSNR.LocalStructureStrength",'f',.5) && p.Is("DLSSNR.SkinStructureStrength",'f',1.25) &&
              p.Is("DLSSNR.MaskBlendMode",'i',3),"material: max does not flatten protective B values");
        s.secondPass=true;s.passStructure=1.5f;
        Check(ModelMaterialScale(tested,s)==1.f,"material: conflicting passes preserve the original shared mask");
        s.passStructure=1.f;
        Check(ModelMaterialScale(tested,s)==.5f,"material: two compatible passes");
        cfg.maskBlendMode={true,2};
        Check(ModelMaterialScale(tested,s)==1.f,"material: manual mode untouched");
        cfg.maskBlendMode={};cfg.skinStructure={};s.secondPass=false;
        ModelFillTunables(&p,tested,cfg,{true,1.f,ModelMaterialScale(tested,s)});
        Check(p.Is("DLSSNR.SkinStructureStrength",'f',1),"material: inherited skin uses the original local value");
        Check(ModelMaterialScale(old,s)==1.f && ModelMaterialScale({310,9,17,0},s)==1.f,
              "material: do not assume another model has identical bounds");
        cfg.localStructure={true,2.5f};
        Check(ModelMaterialScale(tested,s)==1.f,"material: outside measured range");
    }
    Check(!ModelInspectFile(L"does-not-exist.dll").Known(), "unreadable file has no experimental capabilities");
    if (argc == 3)
    {
        const ModelCapabilities a = ModelInspectFile(argv[1]), b = ModelInspectFile(argv[2]);
        Check(a.Legacy(), "old fixture version read without loading DLL code");
        Check(b.KnownMulti() && b.MultiPreset(), "new fixture version read without loading DLL code");
        Check(a.probed && a.weightsHt && !a.weightsCcSmall && !a.maskBlendKey,
              "old fixture content: WEIGHTS_HT only, no MaskBlendMode key");
        Check(b.probed && b.weightsHt && b.weightsCcSmall && b.maskBlendKey,
              "new fixture content: both weight sets and the MaskBlendMode key");
    }
    else if (argc != 1)
        Check(false, "usage: modeltest [old-dll new-dll]");
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
