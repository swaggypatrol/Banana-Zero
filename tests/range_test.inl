// Exercise the actual single-group meter, including the game texture fallback,
// stability across frames, and the encoder that consumes both fitted values.
void TestInputFit()
{
    constexpr UINT w = 256, h = 128;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr UINT64 bytes = NR_STABILITY_BYTES + NR_RANGE_BYTES;
    Scene s = MakeSceneOf(kHalf, w, h, 4, [](UINT, UINT) { return Pixel{}; });
    auto* meter = MakeTexture(DXGI_FORMAT_R32_FLOAT, NR_INPUT_TEXELS, 1, uav);
    auto* history = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(history, D3D12_RESOURCE_STATE_COMMON, uav);
    const View curve{meter, DXGI_FORMAT_R32_FLOAT};
    Setup u;
    u.linear = u.useExposure = true;
    u.exposure = u.whiteScale = 1;
    u.frame = 1;
    const auto draw = [&](float level, UINT lamps, bool cut, float elapsed=1.f/60) {
        ++u.frame;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
            {
                const float v = level * u.whiteScale * (x >= w - lamps ? 32.f : x < 205 ? 1.f : 2.f);
                Encode(kHalf, Pixel{v,v,v,1}, s.bytes.data() + 8 * ((s.baseY+y) * s.textureWidth+s.baseX+x));
            }
        Reset(s, u);
        Barrier(s.output, uav, srv);
        const auto table = Table(OutputView(s), {}, {}, ExposureView(s,u), curve, history, bytes);
        auto c = Constants(s, u, NR_STATS_INPUT_FIT);
        c.flags |= NR_FLAG_AUTO_INPUT;
        if (cut) c.flags |= NR_FLAG_SCENE_RESET;
        c.seconds = elapsed;
        Dispatch(g.stats, table, c, 1, 1);
        Barrier(meter, uav, srv);
        c.mode = NR_MODE_ENCODE;
        c.flags |= NR_FLAG_EXPOSURE;
        c.whiteScale = 1;
        c.shoulder = .95f; // stale INI value must be ignored
        Dispatch(g.nr, Table(OutputView(s), {}, {}, curve, {s.proxy,kHalf.dxgi}), c, Groups(w,8), Groups(h,8));
        Barrier(s.output, srv, uav);
        Barrier(meter, srv, uav);
        UavBarrier(s.proxy);
        const auto raw = Read(meter, 4, uav);
        std::array<float, NR_INPUT_TEXELS> a{};
        std::memcpy(a.data(), raw.data(), sizeof(a));
        return a;
    };
    const auto high = draw(1, 0, true);
    const auto stripe = draw(1, 1, false);
    Check(high[2] > 1.85f && high[2] < 2.15f && high[0] == stripe[0] && high[1] == stripe[1],
          "auto HDR: broad highlights %+.3f EV, single hot stripe ignored", high[2]);
    std::vector<uint32_t> prior(bytes / 4);
    constexpr unsigned at = NR_RANGE_OFFSET / 4;
    prior[at] = u.frame;
    prior[at+1] = NR_FLAG_AUTO_INPUT;
    prior[at+3] = 1;
    float excess = -.6f;
    std::memcpy(&prior[at+10], &excess, 4);
    UploadBuffer(history, prior, uav);
    const auto feedback = draw(1, 0, false);
    const auto stale = draw(1, 0, false);
    Check(feedback[2] > high[2] && feedback[2] - high[2] < .01f && stale[2] == feedback[2],
          "auto HDR: prior NR excess adds %.5f EV, stale feedback ignored", feedback[2]-high[2]);
    const auto headroom = draw(1, 10, true);
    const auto proxy = Read(s.proxy, 8, uav);
    const float code = Decode(kHalf, proxy.data()+8*(w-1)).r;
    const float expected = ref::SrgbEncode1(ref::Shoulder(32.f * headroom[0], headroom[1]));
    Check(headroom[1] < high[1] - .08f && std::fabs(code-expected) < .001f,
          "auto HDR: shoulder %.3f -> %.3f, encoded %.5f vs %.5f", high[1], headroom[1], code, expected);
    const auto night = draw(.015625f, 0, true);
    u.useExposure = false;
    const auto gap = draw(.015625f, 0, false);
    u.useExposure = true;
    const auto resumed = draw(.015625f, 0, false);
    Check(night[0] == gap[0] && resumed[0] == night[0] && gap[3] == 0,
          "auto HDR: loss and recovery of game exposure do not move stationary white");
    u.exposure = .125f;
    const auto pulse = draw(.015625f, 1, false);
    Check(night[2] == 0 && std::fabs(std::log2(pulse[0]/night[0])) <= .019f,
          "auto HDR: dark cut, three-stop exposure pulse limited to %.4f EV", std::log2(pulse[0]/night[0]));
    const auto blank = draw(0, 0, false);
    Check(blank[0] == pulse[0] && blank[1] == pulse[1], "auto HDR: black transition holds curve");
    u.exposure = 0;
    const auto invalid = draw(.125f, 0, true);
    u.useExposure = false;
    u.whiteScale = 4;
    const auto missing = draw(.125f, 0, false);
    Check(invalid[0] > 0 && invalid[3] == 0 && invalid[0] == 4 * missing[0] && missing[1] == invalid[1],
          "auto HDR: invalid and missing exposure fall back, pre-exposure follows exactly");
    const auto reveal = draw(.125f, 84, false, .40f);
    const auto step = std::log2(missing[0]/reveal[0]);
    Check(step > 0 && step <= .0551f && std::fabs(reveal[1]-missing[1]) < .012f,
          "auto HDR: stalled frame with unchanged midtones and a bright reveal advances %.5f EV", step);
    const auto jump = draw(4.f, 84, false, .4f);
    const auto reset = draw(4.f, 84, true, .4f);
    Check(jump[0]==reset[0] && jump[1]==reset[1] && jump[0] < reveal[0]/8,
          "auto HDR: a real cut still reacquires immediately after a stalled frame");
    history->Release();
    meter->Release();
    Drop(s);
}

// Sparse lights deliberately leave too few samples for a global fit. The
// scene still contains a radiance ramp even when the proxy rounds to white.
void TestSceneEmission()
{
    constexpr UINT width = 32;
    for (float white : {0.332f, 1.386f})
    {
        Scene s = MakeSceneOf(kHalf, width, 16, 4, [&](UINT x, UINT y) {
            const float p = white * std::exp2(0.375f * x - 2.0f);
            if (y == 0) return Pixel{p, p * .25f, p * .03125f, .75f};
            if (y == 3 && !x) return Pixel{white * 8.f, 0, 0, .75f};
            if (y == 4 && !x) return Pixel{white * 16.f, white, -.002f, .75f};
            if (y == 5) return Pixel{white * 4.f, white * 4.f, white * 4.f, .75f};
            const float light = y < 3 ? white * 512.f : 0.f;
            return Pixel{light, light, light, .75f};
        });
        Setup u;
        u.outputMode = OutputMode::PurePlus;
        u.whiteScale = white;
        u.knobs.shoulder = white < 1 ? .68f : .72f;
        const auto proxy = DecodeAll(kHalf, EncodeAndReadProxy(s, u));
        auto model = MakeModel(proxy, [](ref::F3 p, size_t i) {
            return i < width ? p * .86f : ref::F3{};
        });
        // The actual FP16 store may already be one code below 1.
        const float lower = proxy[width].r - 1.f / 2048.f;
        model[width] = Pixel{lower, lower, lower, 1};
        model[width+1] = proxy[width+1];
        model[width+2] = Pixel{proxy[width+2].r,0,0,1};
        // An isolated saturated model colour has no neighbouring support.
        model[3*width] = Pixel{0, ref::SrgbEncode1(ref::Shoulder(4.f, u.knobs.shoulder)), 0, 1};
        // Cross identity on a constant bright surface. The correction must
        // not turn a soft deficit into a bright rim or boost positive detail.
        for (UINT x = 0; x < width; ++x)
        {
            // Stay below the independent 1.35x over-bright roll-off.
            const float code = ref::SrgbEncode1(ref::Shoulder(3.f + x * .0625f, u.knobs.shoulder));
            model[5*width+x] = Pixel{code,code,code,1};
        }
        const auto bytes = Encode(model);
        const auto direct = RunComposite(s, u, bytes);
        u.matchRange = true;
        const auto safe = RunComposite(s, u, bytes);
        const auto at = [&](const auto& image, UINT x, UINT y) {
            const auto i = (s.baseY + y) * s.textureWidth + x + s.baseX;
            return Decode(kHalf, image.data() + i * kHalf.bytes);
        };
        bool ramp = true;
        for (UINT x = 0; x < width; ++x)
        {
            const Pixel a = s.Frame(x, 0), b = at(safe, x, 0);
            ramp &= b.a == a.a && b.r <= a.r && b.r >= at(direct, x, 0).r;
            if (x) ramp &= b.r >= at(safe, x-1, 0).r;
            if (a.r <= .60f*white) ramp &= b.r == at(direct, x, 0).r;
            if (a.r >= 2 * white)
                ramp &= b.r >= .998f * a.r && std::abs(b.g/b.r-.25f) < .002f && std::abs(b.b/b.r-.03125f) < .001f;
        }
        Check(ramp && at(direct, 31, 0).r < 2 * white,
              "emission: monotone orange ramp, scene white %.3f, peak %.4g -> %.4g (game %.4g)",
              white, at(direct, 31, 0).r, at(safe, 31, 0).r, s.Frame(31, 0).r);
        const float peak = s.Frame(0,1).r;
        Check(at(direct, 0, 1).r < .25f * peak && at(safe, 0, 1).r >= .999f * peak &&
              at(safe, 1, 1).r == peak && at(safe, 0, 2).r >= .999f * peak,
              "emission: white %.6g, one-code drop %.6g -> %.6g, identity %.6g, black NR %.6g",
              peak, at(direct, 0, 1).r, at(safe, 0, 1).r, at(safe, 1, 1).r, at(safe, 0, 2).r);
        Check(at(direct,0,3).g > 3*white && at(safe,0,3).r == s.Frame(0,3).r && at(safe,0,3).g == 0,
              "emission: reject a single unsupported green spike on a red emitter (W %.3f)", white);
        Check(at(safe, 2, 1).r == peak && at(safe, 2, 1).g >= .999f * peak &&
              at(safe, 0, 4).r >= .99f * s.Frame(0,4).r,
              "emission: restore luminance at unchanged peak, handle negative input (W %.3f)", white);
        const float base = s.Frame(0,5).r;
        bool smooth = at(direct,0,5).r < base && at(direct,width-1,5).r > base;
        for (UINT x = 0; x < width; ++x)
        {
            const float result = at(safe,x,5).r;
            smooth &= std::abs(result/base-1.f) < .001f;
        }
        Check(smooth, "emission: no bright or dark rim as a smooth NR bias crosses identity (W %.3f)", white);
        u.matchRange = false;
        u.localHdr = true;
        u.stability = ExposureStability::Off;
        const auto local = RunComposite(s, u, bytes);
        const auto probe = NrWhite::RangeProbe(Constants(s, u, NR_MODE_COMPOSITE));
        Check(local == safe && !(probe.reserved & (NR_LOCAL_HDR | NR_MATCH_RANGE)),
              "emission: same sparse lights without Adaptive or a history buffer (W %.3f)", white);
        Drop(s);
    }
}

// One reference white is 203 nits on both display paths. Use actual PQ
// transfers on the neutral row. Saturated and signed samples use scRGB.
void TestDisplayEmission()
{
    constexpr float white = 203.f / 80.f;
    const auto pq = [](float nits) {
        const double x = std::pow(nits / 10000., 2610. / 16384.);
        return float(std::pow((.8359375 + 18.8515625*x) / (1. + 18.6875*x), 2523./32.));
    };
    for (unsigned transfer : {NR_FLAG_LATE_PQ, NR_FLAG_LATE_SCRGB})
    {
        const bool isPQ = transfer == NR_FLAG_LATE_PQ;
        constexpr UINT w = 64;
        auto s = MakeSceneOf(kHalf, w, 16, 4, [&](UINT x, UINT y) {
            if (!isPQ && y == 1) return Pixel{.08f*white, .1f*white, 1.2f*white, .75f};
            if (!isPQ && y == 2) return Pixel{1.2f*white, -.025f*white, .1f*white, .75f};
            if (!isPQ && y == 3) return Pixel{1.2f*white, -.04f*white, .1f*white, .75f};
            if (y != 0) return Pixel{0,0,0,.75f};
            const float nits = x < 4 ? 45.f : 203.f + 4.f*(x-4);
            const float code = isPQ ? pq(nits) : nits / 80.f;
            return Pixel{code,code,code,.75f};
        });
        Setup u;
        u.outputMode = OutputMode::PurePlus;
        u.whiteScale = white;
        u.transfer = transfer;
        u.knobs.shoulder = .7f;
        const auto proxy = DecodeAll(kHalf, EncodeAndReadProxy(s,u));
        const auto dim = Encode(MakeModel(proxy, [](ref::F3 p, size_t){return p * .15f;}));
        const auto direct = RunComposite(s,u,dim);
        u.localHdr = true;
        const auto local = RunComposite(s,u,dim);
        u.localHdr = false;
        u.matchRange = true;
        const auto safe = RunComposite(s,u,dim);
        const auto at = [&](const auto& bytes, UINT x, UINT y) {
            return Decode(kHalf, bytes.data()+((s.baseY+y)*s.textureWidth+s.baseX+x)*kHalf.bytes);
        };
        bool good = local == safe && at(safe,0,0).r == at(direct,0,0).r;
        for (UINT x = 4; x < w; ++x)
        {
            const auto a = s.Frame(x,0), b = at(safe,x,0);
            const float floor = isPQ ? pq(.99f * (203.f + 4.f*(x-4))) : .998f*a.r;
            good &= b.a == a.a && b.r >= floor && b.r <= a.r+.001f &&
                    (x == 4 || b.r >= at(safe,x-1,0).r) && (x < 56 || a.r == b.r);
        }
        Check(good && at(direct,4,0).r < .85f*at(safe,4,0).r,
              "emission: %s white, monotone shoulder, hot codes and alpha, midtones unchanged", isPQ?"PQ":"scRGB");
        if (!isPQ)
        {
            const auto colour = at(safe,0,1), edge = at(safe,0,2), wide = at(safe,0,3);
            // Partial coverage at 2.08% outside 709, exact protection for
            // the flat light more than 2.5% outside it.
            const auto y = [](Pixel p) { return .2126f*p.r + .7152f*p.g + .0722f*p.b; };
            Check(colour.b >= .998f*s.Frame(0,1).b && colour.b <= s.Frame(0,1).b &&
                  edge.g < 0 && edge.r <= s.Frame(0,2).r &&
                  std::abs(y(edge)/y(s.Frame(0,2))-1.f) < .002f &&
                  wide.g == s.Frame(0,3).g && wide.r == s.Frame(0,3).r,
                  "emission: blue %.3f, signed shoulder %.3f %.3f, wide light %.3f %.3f",
                  colour.b, edge.r, edge.g, wide.r, wide.g);
        }
        Drop(s);
    }
}

// A broad change in model lighting must cancel, but a signed detail signal
// must survive on either side of 406 cd/m2. Measure in *decoded* light.
void TestBrightTexture()
{
    constexpr UINT w=128, h=64;
    constexpr float white = 203.f / 80.f;
    constexpr unsigned scene=0;
    for (unsigned transfer : {scene, unsigned(NR_FLAG_LATE_PQ), unsigned(NR_FLAG_LATE_SCRGB)})
    {
        const bool pq = transfer==NR_FLAG_LATE_PQ;
        auto encode = [&](float value) {
            if (!pq) return value;
            double u=std::pow(value/125.,2610./16384.);
            return float(std::pow((.8359375+18.8515625*u)/(1.+18.6875*u),2523./32.));
        };
        auto decode = [&](float v) {
            if (!pq) return v;
            double t=std::pow(v,32./2523.);
            return float(125.*std::pow(std::max(t-.8359375,0.)/(18.8515625-18.6875*t),16384./2610.));
        };
        Scene s=MakeSceneOf(kHalf,w,h,4,[&](UINT,UINT y) {
            const float scale = y<16 ? 4.f : y>=48 ? 3.f : 2.f + (float(y)-31.5f)/32.f;
            const float v=encode(scale*white);
            return Pixel{v,v,v,.75f};
        });
        Setup u;
        u.outputMode=OutputMode::PurePlus;
        u.transfer=transfer;
        u.whiteScale=white;
        u.knobs.shoulder=.7f;
        u.localHdr=true;
        const auto proxy=DecodeAll(kHalf,EncodeAndReadProxy(s,u));
        auto pattern=[](UINT x) { return std::cos(float(x%8)*.7853981634f); };
        auto render=[&](float scale) {
            return RunComposite(s,u,Encode(MakeModel(proxy,[&](ref::F3 p,size_t i){
                const UINT x=UINT(i%w), y=UINT(i/w);
                if(y<48) return p * (scale*(1.f+.035f*pattern(x)));
                // An outlier and two opposing near-clipped patches. Flat
                // parts of either patch must remain flat, including seams.
                if((x==31 || x==81) && y==56)
                    return p * (x==31?.93f:.85f);
                if(x<48 || x>=80) return p * .89f;
                const float value=(x<64)==(scale<.8f) ? 1.f : 1.f-1.f/2048.f;
                return ref::F3{value,value,value};
            })));
        };
        const auto dark=render(.73f), light=render(.90f);
        const auto at=[&](const auto& result,UINT x,UINT y){
            const size_t i=(s.baseY+y)*s.textureWidth+s.baseX+x;
            return Decode(kHalf,result.data()+i*kHalf.bytes);
        };
        float peakBias=0, trough=1, crest=-1, error=0, seam=0, noise=0;
        bool alpha=true;
        for(UINT y=4;y<44;++y)
        {
            float sum=0, low=1, high=-1;
            for(UINT x=8;x<w-8;++x)
            {
                const auto a=at(dark,x,y), b=at(light,x,y);
                alpha &= a.a==.75f && b.a==.75f;
                const float src=decode(s.Frame(x,y).r);
                const float d=decode(a.r)/src-1.f, e=decode(b.r)/src-1.f;
                sum+=d;
                if(x%8==4) low=std::min(low,d);
                if(x%8==0) high=std::max(high,d);
                error=std::max(error,std::abs(d-e));
                if(y==32)
                    seam=std::max(seam,std::abs(d-(decode(at(dark,x,31).r)/decode(s.Frame(x,31).r)-1.f)));
            }
            if(y==4){trough=low;crest=high;}
            else{trough=std::max(trough,low);crest=std::min(crest,high);}
            peakBias=std::max(peakBias,std::abs(sum/(w-16)));
        }
        for(UINT y=52;y<61;++y) for(UINT x=4;x<w-4;++x)
        {
            const float src=decode(s.Frame(x,y).r);
            const float localNoise=std::max(std::abs(decode(at(dark,x,y).r)/src-1.f),
                                            std::abs(decode(at(light,x,y).r)/src-1.f));
            if(localNoise>noise && localNoise>.001f) Say("bright impulse %u,%u %.5f",x,y,localNoise);
            noise=std::max(noise,localNoise);
        }
        const char* name=pq?"PQ":transfer?"scRGB":"scene";
        Check(alpha && peakBias<.006f && trough<-.014f && crest>.014f && error<.012f && seam<.009f,
              "bright texture: %s worst bias %.5f signed detail %.5f..%.5f bias change %.5f seam %.5f",
              name,peakBias,trough,crest,error,seam);
        Check(noise<(pq?.006f:.0011f),"bright texture: %s isolated bright/dark impulse and moving saturation seam %.5f",name,noise);
        Drop(s);
    }
}

void TestMatchRange(const Format& format, bool linear)
{
    if (!TypedLoad(format.dxgi)) return;
    Say("range: %s, %s", format.name, linear ? "linear HDR" : "display SDR");
    constexpr UINT w = 384, h = 144;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr UINT64 bytes = NR_STABILITY_BYTES + NR_RANGE_BYTES;
    const auto original = [](UINT x) { return std::exp2(-7.0f + 6.0f * x / float(w-1)); };
    Scene s = MakeSceneOf(format, w, h, 4, [&](UINT x, UINT) {
        const float y = linear ? original(x) : ref::SrgbEncode1(original(x));
        return Pixel{y, y, y, .75f};
    });
    Setup u;
    u.linear = linear;
    u.whiteScale = 1.0f;
    u.outputMode = OutputMode::PurePlus;
    u.stability = ExposureStability::Off;
    u.knobs.shoulder = .7f;
    const auto proxy = EncodeAndReadProxy(s, u);
    const auto changed = [](UINT x) { return std::exp2(-7.6f + 7.0f * x / float(w-1)); };
    const auto model = Encode(MakeModel(DecodeAll(kHalf, proxy), [&](ref::F3, size_t i) {
        const float code = changed(UINT(i % w));
        return ref::F3{code, code, code};
    }));
    auto* buf = MakeBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(buf, D3D12_RESOURCE_STATE_COMMON, uav);
    const auto run = [&](const auto& output, bool split, bool flat) {
        ++u.frame;
        Reset(s, u);
        RecordEncode(s, u);
        Upload(s.model, output, 8, srv);
        Barrier(s.proxy, uav, srv);
        const auto table = Table({}, {s.model, kHalf.dxgi}, {s.proxy, kHalf.dxgi}, {}, OutputView(s), buf, bytes);
        auto c = Constants(s, u, NR_MODE_COMPOSITE);
        auto r = NrWhite::RangeProbe(c);
        Dispatch(g.nr, table, r, Groups(2 * NrRangeCols(w), 8), Groups(NrRangeRows(h), 8));
        UavBarrier(s.output);
        UavBarrier(buf);
        r.mode = NR_STATS_RANGE;
        Dispatch(g.stats, table, r, 1, 1);
        UavBarrier(buf);
        const auto fields = ReadBuffer(buf, bytes, uav);
        Check((fields[NR_RANGE_OFFSET/4] == u.frame) == !flat, "range: reject flat or stamp valid frame %u", u.frame);
        c.reserved |= NR_MATCH_RANGE;
        if (split) c.splitX = w / 2;
        Dispatch(g.nr, table, c, Groups(w, 8), Groups(h, 8));
        Barrier(s.proxy, srv, uav);
        return Read(s.output, format.bytes, uav);
    };
    CheckUntouched(s, run(proxy, false, false), "range: model identity stays exact");
    auto decode = [&](const auto& v, UINT x) {
        return Decode(format, v.data() + format.bytes * (s.baseY * s.textureWidth + s.baseX + x));
    };
    const auto result = run(model, false, false);
    if (linear)
    {
        // A zero-bias history must ease into this correction. A camera cut
        // must instead use this frame's knots immediately.
        auto history = ReadBuffer(buf, bytes, uav);
        constexpr UINT stamp = NR_RANGE_OFFSET / 4, bias = stamp + 8;
        const auto shadow = [](const auto& words) {
            float value{};
            std::memcpy(&value, &words[bias], sizeof(value));
            return value;
        };
        const float full = shadow(history);
        history[stamp] = u.frame - 1;
        history[NR_REGION_GLOBAL/4 + 3] = u.frame;
        std::fill_n(history.data() + bias, 4, 0u);
        for (bool reset : {false, true})
        {
            history[NR_REGION_GLOBAL/4 + 2] = reset;
            UploadBuffer(buf, history, uav);
            auto r = NrWhite::RangeProbe(Constants(s, u, NR_MODE_COMPOSITE));
            r.mode = NR_STATS_RANGE;
            r.seconds = 1.0f / 60.0f;
            const auto table = Table({}, {}, {}, {}, {}, buf, bytes);
            Dispatch(g.stats, table, r, 1, 1);
            UavBarrier(buf);
            const float actual = shadow(ReadBuffer(buf, bytes, uav));
            const float expected = reset ? full : full * (1.0f - std::exp(-r.seconds / .22f));
            Check(full > .2f && std::abs(actual - expected) < .001f,
                  "range: history reset=%u, shadow adjustment %.3f EV, expected %.3f", reset, actual, expected);
        }
    }
    const auto split = run(model, true, false);
    bool smooth = true;
    for (unsigned x = 1; x < w; ++x)
    {
        const auto value = decode(result, x);
        smooth &= value.r >= decode(result, x-1).r && value.r == value.b && value.a == s.Frame(x, 0).a;
        if (x < w/2 - 2) smooth &= decode(split, x).r == s.Frame(x, 0).r;
        if (x > w/2 + 2) smooth &= decode(split, x).r == value.r;
        if (!smooth)
        {
            Say("ramp error at %u: prior %g now %g blue %g alpha %g split %g game %g", x, decode(result,x-1).r,
                value.r, value.b, value.a, decode(split,x).r, s.Frame(x,0).r);
            break;
        }
    }
    Check(smooth, "range: monotone neutral ramp, unchanged alpha, split does not move curve");
    for (unsigned x : {8u, 191u, 345u, 381u})
    {
        const float prior = std::log2(changed(x) / original(x));
        const float code = decode(result, x).r;
        const float after = std::log2((linear ? code : ref::SrgbDecode1(code)) / original(x));
        Check(x == 191 ? (after * prior > 0 && std::abs(after - prior) < 0.045f) : std::abs(after) < .50f * std::abs(prior),
              "range: x=%u original NR %+.3f EV matched %+.3f EV", x, double(prior), double(after));
    }
    // A one-pixel emitter cannot steer the trimmed fit, but it must still
    // receive the per-pixel guard. Keep an ordinary lift in the same frame.
    auto sparks = proxy;
    Encode(kHalf, {1, 1, 1, 1}, sparks.data() + 40 * kHalf.bytes);
    const float ordinary = ref::SrgbEncode1(.6f);
    Encode(kHalf, {ordinary, ordinary, ordinary, 1}, sparks.data() + 379 * kHalf.bytes);
    const auto without = RunComposite(s, u, sparks);
    const auto with = run(sparks, false, false);
    const auto brightness = [&](const auto& pixels, UINT x) {
        const float r = decode(pixels, x).r;
        return linear ? r : ref::SrgbDecode1(r);
    };
    const float peak = brightness(without, 40);
    const float guard = brightness(with, 40);
    const float knee = linear ? 1.0f : .72f;
    const float expectedPeak = knee + (peak - knee) / (1.0f + (peak - knee) / (.2f * knee));
    Check(peak > guard && std::abs(guard - expectedPeak) < .009f &&
          brightness(with, 379) == brightness(without, 379) &&
          decode(with, 40).a == s.Frame(40, 0).a,
          "range: isolated peak %.4f -> %.4f, normal NR lift intact (%s)", peak, guard, format.name);
    const auto flat = Encode(std::vector<Pixel>(w*h, Pixel{.5f,.5f,.5f,1}));
    const auto invalid = run(flat, false, true);
    const float expected = linear ? ref::SrgbDecode1(.5f) : .5f;
    Check(std::abs(decode(invalid, 10).r - expected) < (linear ? .001f : .002f),
          "range: no stale correction after a flat frame");
    buf->Release();
    Drop(s);
}
