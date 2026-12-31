void ReportRuntime(const char* phase, const NrRuntime& r)
{
    Say("Runtime %s available=%d update=%d min=%d.%d init=%d:0x%08X stats=%d:0x%08X bytes=%d:%llu opt=%d dev=%d",
        phase, r.available, r.update, r.major, r.minor, int(r.initKnown), r.init, int(r.statsKnown), r.stats,
        int(r.bytesKnown), r.bytes, r.opt, r.dev);
}

// A horizontal shear varying only with y has an exact inverse. A moving
// foreground and stationary background make misregistration observable.
void DistortionTests14(const Model& m, void* handle, NVSDK_NGX_Parameter* p, Inputs in)
{
    const unsigned w = in.width, h = in.height, fw = w / 2, fh = h / 2;
    if (fw < 2 || fh < 2) { Expect(false, "T14 image too small"); return; }
    std::vector<uint16_t> field(size_t(fw) * fh * 4), motion(size_t(w) * h * 2);
    std::vector<float> depth(size_t(w) * h);
    constexpr auto rgba = DXGI_FORMAT_R16G16B16A16_FLOAT;
    auto* zero = MakeFilled(rgba, fw, fh, field.data(), fw * 8);
    for (unsigned y = 0; y < fh; ++y)
        for (unsigned x = 0; x < fw; ++x)
        {
            const float dx = 0.08f * std::sin(6.2831853f * (float(y) + 0.5f) / float(fh));
            const size_t k = 4 * (size_t(y) * fw + x);
            field[k] = FloatToHalf(dx);
            field[k + 2] = FloatToHalf(-dx);
        }
    auto* warped = MakeFilled(rgba, fw, fh, field.data(), fw * 8);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
        {
            const bool front = (x / 59 + y / 97) % 2 != 0;
            const size_t k = size_t(y) * w + x;
            depth[k] = front ? 0.17f : 0.89f;
            motion[2 * k] = FloatToHalf(front ? -6.0f / float(w) : 0.0f);
            motion[2 * k + 1] = FloatToHalf(front ? 3.0f / float(h) : 0.0f);
        }
    auto* z = MakeFilled(DXGI_FORMAT_R32_FLOAT, w, h, depth.data(), w * 4);
    auto* mv = MakeFilled(DXGI_FORMAT_R16G16_FLOAT, w, h, motion.data(), w * 4);
    if (zero && warped && z && mv)
    {
        ModelSetUI(p, {});
        SetMask(p, nullptr, 0, 0);
        in.depth = z;
        const auto run = [&](ID3D12Resource* image, std::vector<float>& result, bool vary = false) {
            const Tunables normal{};
            for (unsigned i = 0; i < 6; ++i)
            {
                // Alternate the field while holding the source buffers fixed, in case
                // only a change between the two lens mappings affects reprojection.
                BindNrDistortion(p, {vary && !(i & 1) ? zero : image, 0, 0, fw, fh});
                SetTunables(p, normal);
                if (!EvaluateOnce(m, handle, p, in, unsigned(i == 0))) return false;
            }
            if (!ReadRgb(in.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, w, h, &result) || result.empty()) return false;
            for (float v : result) if (!std::isfinite(v)) return false;
            return true;
        };
        std::vector<float> still, base, repeat, identity, changed, dynamic, cleared;
        bool ok = run(nullptr, still);
        in.motion = mv;
        in.mvScaleX = float(w);
        in.mvScaleY = float(h);
        ok = ok && run(nullptr, base) && run(nullptr, repeat) && run(zero, identity)
                && run(warped, changed) && run(warped, dynamic, true) && run(nullptr, cleared);
        Expect(ok, "T14 finite results");
        if (ok)
        {
            Say("T14 mean absolute RGB: motion=%.9f noise=%.9f zero=%.9f field=%.9f alternating=%.9f cleared=%.9f",
                Difference(base, still), Difference(base, repeat), Difference(base, identity),
                Difference(identity, changed), Difference(identity, dynamic), Difference(base, cleared));
            Expect(Difference(base, still) > 0.00001, "T14 motion positive control");
            Expect(Difference(base, cleared) < 0.00001, "T14 clearing field restores baseline");
        }
        BindNrDistortion(p);
    }
    else Expect(false, "T14 texture setup");
    for (auto* t : {zero, warped, z, mv}) if (t) t->Release();
}
