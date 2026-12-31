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
