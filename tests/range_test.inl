// Unit tests for the fixed input suggestion and the independent output fit.
void TestInputFit()
{
    uint32_t hist[NR_HIST_BINS]{}, counts[NR_COUNTS]{};
    float ev = 0;
    Check(!NrWhite::FitInput(hist, counts, 0, .70f, ev), "Fit EV: empty input ignored");
    const auto fit = [&](int current) {
        std::fill_n(hist, NR_HIST_BINS, 0u);
        counts[NR_C_PIXELS] = 10000;
        hist[(0-current-NR_HIST_EV_MIN)*NR_HIST_PER_EV] = 8000;
        hist[(1-current-NR_HIST_EV_MIN)*NR_HIST_PER_EV] = 1990;
        hist[(6-current-NR_HIST_EV_MIN)*NR_HIST_PER_EV] = 10;
        return NrWhite::FitInput(hist, counts, float(current), .70f, ev);
    };
    Check(fit(0) && ev == 2.0f && fit(2) && ev == 2.0f,
          "Fit EV: broad bright scene -> +2 fixed, independent of starting EV or a small sun");
    counts[NR_C_BLACK] = 9000;
    Check(!NrWhite::FitInput(hist, counts, 0, .7f, ev), "Fit EV: dark transition rejected");
}

void TestMatchRange(const Format& format, bool linear)
{
    if (!TypedLoad(format.dxgi)) return;
    Say("range: %s, %s", format.name, linear ? "linear HDR" : "display SDR");
    constexpr UINT w = 384, h = 144;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr UINT64 bytes = NR_STABILITY_BYTES + NR_WHITE_BYTES;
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
    u.highlightProtection = 0;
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
        auto r = NrWhite::Probe(c);
        r.mode = NR_MODE_RANGE_SAMPLE;
        r.outWidth = NR_RANGE_COLS;
        r.outHeight = NR_RANGE_ROWS;
        Dispatch(g.nr, table, r, Groups(2 * r.outWidth, 8), Groups(r.outHeight, 8));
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
            auto r = NrWhite::Probe(Constants(s, u, NR_MODE_COMPOSITE));
            r.mode = NR_STATS_RANGE;
            r.seconds = 1.0f / 60.0f;
            r.outWidth = NR_RANGE_COLS;
            r.outHeight = NR_RANGE_ROWS;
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
    const auto flat = Encode(std::vector<Pixel>(w*h, Pixel{.5f,.5f,.5f,1}));
    const auto invalid = run(flat, false, true);
    const float expected = linear ? ref::SrgbDecode1(.5f) : .5f;
    Check(std::abs(decode(invalid, 10).r - expected) < (linear ? .001f : .002f),
          "range: no stale correction after a flat frame");
    buf->Release();
    Drop(s);
}

void TestHaze()
{
    constexpr UINT w = 128, h = 72;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto* depth = MakeTexture(kHalf.dxgi, w+4, h+4, srv);
    auto* proxy = MakeTexture(kHalf.dxgi, w, h, srv);
    auto* base = MakeTexture(kHalf.dxgi, w, h, srv);
    auto* out = MakeTexture(kHalf.dxgi, w, h, uav);
    auto* buf = MakeBuffer(NR_STABILITY_BYTES, D3D12_HEAP_TYPE_DEFAULT);
    Barrier(buf, D3D12_RESOURCE_STATE_COMMON, uav);
    std::vector<Pixel> rgb(w*h, Pixel{.34f,.35f,.36f,1});
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 80; x < 100; ++x) rgb[y*w+x] = Pixel{.02f,.61f,.01f,1};
    Upload(proxy, Encode(rgb), 8, srv);
    Upload(base, Encode(std::vector<Pixel>(w*h, Pixel{.75f,.875f,1.25f,1})), 8, srv);
    unsigned frame = 0;
    for (bool inverted : {false, true})
    for (bool material : {false, true})
    {
        std::vector<Pixel> z((w+4)*(h+4), Pixel{0,0,0,1});
        for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
        {
            const float d = x < 56 ? .125f : x < 106 ? .0078125f : 0.f;
            z[(y+2)*(w+4)+x+2].r = inverted ? d : 1.f-d;
        }
        Upload(depth, Encode(z), 8, srv);
        const auto t = Table({depth}, {base}, {proxy}, {}, {out}, buf, NR_STABILITY_BYTES);
        NrConstants c{};
        c.flags = inverted ? NR_FLAG_DEPTH_INVERTED : 0;
        c.frame = ++frame;
        c.width = c.guideWidth = c.outWidth = w;
        c.height = c.guideHeight = c.outHeight = h;
        c.depthBaseX = c.depthBaseY = 2;
        c.skyTone = .5f;
        c.skyStructure = 1.5f;
        c.part = material;
        c.mode = NR_STATS_HAZE;
        Dispatch(g.stats, t, c, 1, 1);
        UavBarrier(buf);
        c.mode = NR_MODE_HAZE;
        Dispatch(g.nr, t, c, Groups(w, 8), Groups(h, 8));
        auto pixels = DecodeAll(kHalf, Read(out, 8, uav));
        const float local = material ? .875f : 1.0f;
        Check(pixels[12].g == local && pixels[68].g < local * .30f && pixels[90].g == local &&
              pixels[120].g == (material ? .875f : .5f) && pixels[120].b == (material ? 1.25f : 1.5f) &&
              pixels[68].b == (material ? 1.25f : 1.f) && pixels[68].r == (material ? .75f : 1.f),
              "haze: only muted far geometry reduces tone, reversed=%u existing mask=%u", inverted, material);
    }
    for (auto* resource : {depth, proxy, base, out, buf}) resource->Release();
}
