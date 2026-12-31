// Analytic field: depth and material are shifted together, motion ends in
// the prior frame's lens, and missing / invalid offsets are a local identity.
void TestLens()
{
    constexpr UINT w = 32, h = 16, vw = 64, vh = 32;
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto r = DXGI_FORMAT_R32_FLOAT, rg = DXGI_FORMAT_R32G32_FLOAT;
    auto* z = MakeTexture(r, w+2, h+2, read);
    auto* mv = MakeTexture(rg, vw+4, vh+4, read);
    auto* field = MakeTexture(kHalf.dxgi, w, h, read);
    auto* prev = MakeTexture(kHalf.dxgi, w, h, read);
    auto* mask = MakeTexture(kHalf.dxgi, w, h, read);
    auto* outZ = MakeTexture(r, w, h, write);
    auto* outMV = MakeTexture(rg, vw, vh, write);
    auto* outMask = MakeTexture(kHalf.dxgi, w, h, write);
    std::vector<float> depth((w+2)*(h+2), -100), motion((vw+4)*(vh+4)*2, -100);
    std::vector<Pixel> mat(w*h), current(w*h), prior(w*h);
    for (unsigned y=0; y<h; ++y)
        for (unsigned x=0; x<w; ++x)
        {
            depth[(y+1)*(w+2)+x+1] = float(y*w+x);
            mat[y*w+x] = { float(x), float(y), 0.25f, 1 };
        }
    for (unsigned y=0; y<vh; ++y)
        for (unsigned x=0; x<vw; ++x)
        {
            const auto i = ((y+2)*(vw+4)+x+2)*2;
            motion[i] = float(x)/8;
            motion[i+1] = 4;
        }
    const auto bytes = [](const std::vector<float>& a) {
        std::vector<uint8_t> b(a.size()*4);
        std::memcpy(b.data(), a.data(), b.size());
        return b;
    };
    Upload(z, bytes(depth), 4, read);
    Upload(mv, bytes(motion), 8, read);
    Upload(mask, Encode(mat), 8, read);
    NrConstants c{};
    c.width = c.guideWidth = w; c.height = c.guideHeight = h;
    c.outWidth = vw; c.outHeight = vh;
    c.depthBaseX = c.depthBaseY = 1;
    c.motionBaseX = c.motionBaseY = 2;
    c.stepX = -1.0f/vw; c.stepY = 1.0f/vh;
    c.flags = 1;
    for (unsigned mode=0; mode<5; ++mode)
    {
        for (unsigned i=0; i<w*h; ++i)
        {
            const float shift = mode == 0 ? 0 : 0.125f;
            const float old = mode == 2 ? (float(i/w)+0.5f)/h * 0.125f : shift;
            current[i] = {shift, 0, mode == 3 ? shift : -shift, 0};
            if (mode == 4) current[i].r = std::bit_cast<float>(0x7fc00000u);
            prior[i] = {old, 0, -old, 0};
        }
        Upload(field, Encode(current), 8, read);
        Upload(prev, Encode(prior), 8, read);
        const auto table = Table({z,r}, {mv,rg}, {field,kHalf.dxgi}, {prev,kHalf.dxgi},
                                 {outZ,r}, nullptr, 0, {mask,kHalf.dxgi});
        WriteTextureUav(table+kSrvs+1, {outMask,kHalf.dxgi});
        WriteTextureUav(table+kSrvs+2, {outMV,rg});
        Dispatch(g.warp, table, c, Groups(vw,8), Groups(vh,8));
        const auto depths = Read(outZ,4,write), vectors = Read(outMV,8,write);
        const bool shifted = mode==1 || mode==2;
        std::vector<Pixel> expected(w*h);
        std::vector<float> expectedZ(w*h);
        for (unsigned i=0; i<w*h; ++i)
        {
            const unsigned j = shifted ? i-i%w+std::min(i%w+4,w-1) : i;
            expectedZ[i] = float(j);
            expected[i] = mat[j];
        }
        Check(depths == bytes(expectedZ), "lens %u: depth subrect incl. invalid borders", mode);
        Check(Read(outMask,8,write) == Encode(expected), "lens %u: material and depth agree", mode);
        float v[2]{};
        std::memcpy(v, vectors.data()+8*(5*vw+10), 8);
        float edge[2]{};
        std::memcpy(edge,vectors.data()+8*(5*vw+vw-2),8);
        Check(shifted ? edge[0]==0 && edge[1]==0 : edge[0]==float(vw-2)/8 && edge[1]==4,
              "lens %u: clamp only verified borders and suppress offscreen motion",mode);
        const float old = (5.5f+4)/vh * 0.125f;
        const float dx = (shifted ? 18.0f : 10.0f)/8 + (mode==2 ? (0.125f-old)/c.stepX : 0);
        Check(std::abs(v[0]-dx) < 1e-4f && v[1]==4, "lens %u: previous endpoint with signed scale (%g, %g)",
              mode, double(v[0]), double(v[1]));
    }
    for (auto* t : {z, mv, field, prev, mask, outZ, outMV, outMask}) t->Release();
}
