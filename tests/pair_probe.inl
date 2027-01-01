// Compile the proxy with /DBZ_PAIR_BENCH for tools/river/pair_bench.py.
// No runtime switch in a shipping binary. Only the offline host may force a pair.
void ProbePair(const Frame& f,const Settings& s,bool fresh)
{
    struct Test { unsigned a{},b{},x{},y{},u{},v{}; };
    static const Test experiment=[]{
        wchar_t path[MAX_PATH]{},text[128]{};
        const unsigned len=GetModuleFileNameW(nullptr,path,MAX_PATH);
        if(!len || len>=MAX_PATH || !wcsrchr(path,L'\\') || _wcsicmp(wcsrchr(path,L'\\')+1,L"nrhost.exe")) return Test{};
        const auto n=GetEnvironmentVariableW(L"BZ_PAIR",text,128);
        Test t;
        if(n && n<128 && swscanf_s(text,L"%u,%u,%u,%u,%u,%u",&t.a,&t.b,&t.x,&t.y,&t.u,&t.v)==6)
            return t;
        return Test{};
    }();
    const auto& t=experiment;
    if(!t.a || !WantsSecond(s) || !g_nr.model.KnownMulti() || s.budgetMs ||
       t.a!=ModelPresetKey(g_nr.model,g_nr.createdPreset) || (t.b!=1 && t.b!=2) ||
       t.x<64 || t.y<64 || t.u<64 || t.v<64 ||
       t.x>f.width || t.u>f.width || t.y>f.height || t.v>f.height) return;
    auto& cal=layerMeter.Current();
    cal.locked=true; cal.fade=56; cal.visibility=1;
    auto& b=g_nr.budget;
    if(!b.secondPreset) Log("NR pair: p1=%u@%ux%u p2=%u@%ux%u",t.a,t.x,t.y,t.b,t.u,t.v);
    b.Commit({t.x,t.y},{t.u,t.v},t.b);
    if(fresh && g_nr.samples==kTimingSamples) {
        const unsigned i=(g_nr.nextSample+kTimingSamples-1)%kTimingSamples;
        Log("NR pair timing: total=%.4f first=%.4f",double(g_nr.passSamples[i]),double(g_nr.modelSamples[i]));
    }
}
