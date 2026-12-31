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

// T14b. Pan a textured plane past each edge. The final colour is identical
// in every run. Change only the previous border, then measure how much that
// perturbation survives in the newly visible strip. The reset is a reference
// for history dependence, not a ground truth image or a test of DLL internals.
void BorderTests14(const Model& m, void* handle, NVSDK_NGX_Parameter* p, Inputs in)
{
    const int w=int(in.width), h=int(in.height);
    if (w<32 || h<32) return;
    const size_t pixels=size_t(w)*h;
    const Tunables normal{};
    std::vector<float> depth(pixels, .5f);
    auto* flat=MakeFilled(DXGI_FORMAT_R32_FLOAT,w,h,depth.data(),w*4);
    if (!flat) { Expect(false,"T14b depth"); return; }
    in.depth=flat;
    in.mvScaleX=in.mvScaleY=1;
    auto* still=in.motion;
    for (int axis : {0,1}) for (int shift : {-4,-3,-2,-1,1,2,3,4})
    {
        const int extent=axis?h:w;
        const auto uncovered=[&](int i) { return i+shift<0 || i+shift>=extent; };
        std::vector<uint16_t> prev(pixels*4), other(prev), now(prev), flow(pixels*2), stopped(flow);
        for (int y=0; y<h; ++y) for (int x=0; x<w; ++x)
        {
            const int i=axis?y:x, j=axis?x:y;
            const size_t k=size_t(y)*w+x;
            const auto pattern=[&](int a, int c) {
                return .46f+.18f*std::sin(.21f*a+.06f*j+c)+.14f*std::cos(.39f*j-.14f*a);
            };
            for (int c=0; c<3; ++c)
            {
                const auto idx=4*k+c;
                prev[idx]=FloatToHalf(pattern(i,c));
                other[idx]=uncovered(i) ? FloatToHalf((c==1)==((j/9)%2==0) ? .91f:.09f) : prev[idx];
                now[idx]=FloatToHalf(pattern(i+shift,c));
            }
            now[4*k+3]=prev[4*k+3]=other[4*k+3]=FloatToHalf(1);
            flow[2*k+axis]=FloatToHalf(float(shift));
            if (!uncovered(i)) stopped[2*k+axis]=flow[2*k+axis];
        }
        const auto texture=[&](const auto& data) {
            return MakeFilled(DXGI_FORMAT_R16G16B16A16_FLOAT,w,h,data.data(),w*8);
        };
        auto *a=texture(prev), *b=texture(other), *target=texture(now);
        auto *pan=MakeFilled(DXGI_FORMAT_R16G16_FLOAT,w,h,flow.data(),w*4);
        auto *zero=MakeFilled(DXGI_FORMAT_R16G16_FLOAT,w,h,stopped.data(),w*4);
        auto run=[&](ID3D12Resource* image,ID3D12Resource* motion,std::vector<float>& strip) {
            in.colour=image;
            in.motion=still;
            if (image) for (unsigned i=0;i<5;++i)
            {
                SetTunables(p,normal);
                if (!EvaluateOnce(m,handle,p,in,i==0)) return false;
            }
            in.colour=target;
            in.motion=motion;
            SetTunables(p,normal);
            std::vector<float> out;
            if (!EvaluateOnce(m,handle,p,in,!image) ||
                !ReadRgb(in.output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,w,h,&out)) return false;
            for (int y=0;y<h;++y) for (int x=0;x<w;++x) if (uncovered(axis?y:x))
                for (int c=0;c<3;++c)
                {
                    float v=out[3*(size_t(y)*w+x)+c];
                    if (!std::isfinite(v)) return false;
                    strip.push_back(v);
                }
            return !strip.empty();
        };
        std::vector<float> reset, movingA, movingB, zeroA, zeroB, repeat;
        const bool ok=a && b && target && pan && zero && run(nullptr,pan,reset) &&
            run(a,pan,movingA) && run(b,pan,movingB) && run(a,zero,zeroA) && run(b,zero,zeroB) && run(a,pan,repeat);
        Expect(ok,"T14b finite border");
        if (ok)
        {
            Say("T14b %c%+d border RGB MAE: prior pan=%.9f zero=%.9f reset pan=%.9f zero=%.9f delta=%.9f repeat=%.9f",
                axis?'y':'x',shift,Difference(movingA,movingB),Difference(zeroA,zeroB),Difference(movingA,reset),
                Difference(zeroA,reset),Difference(movingA,zeroA),Difference(movingA,repeat));
            Expect(Difference(movingA,repeat)<.00001,"T14b deterministic history after reset");
        }
        for (auto* resource : {a,b,target,pan,zero}) if (resource) resource->Release();
    }
    flat->Release();
}
