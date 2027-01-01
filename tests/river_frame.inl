// Raw readback from tools/river. Header = RIV2, width, height (little endian).
// Two bottom-up RGBA16F planes: linear color, then (z_hi, z_lo, prev-current.xy).
// Stream only the current frame. No CPU conversion of RGB or motion required.
struct RiverCamera
{
    float clip[16], inverse[16], pos[3], right[3], up[3], fwd[3];
};
static_assert(sizeof(RiverCamera)==176);
bool RiverFrame(const std::wstring& path, Picture& size, RiverCamera* camera = nullptr, const Staging* color = nullptr,
                const Staging* depth = nullptr, const Staging* motion = nullptr)
{
    FILE* file = nullptr;
    if (_wfopen_s(&file,path.c_str(),L"rb") || !file) return false;
    unsigned header[3]{};
    bool ok = std::fread(header,sizeof(header),1,file) == 1 && header[0] == 0x32564952u;
    const unsigned w = header[1], h = header[2];
    ok = ok && w && h && w <= 16384 && h <= 16384 && uint64_t(w)*h <= 33554432 &&
         !_fseeki64(file,0,SEEK_END) && _ftelli64(file)==188+16LL*w*h && !_fseeki64(file,12,SEEK_SET);
    if (!color || !ok || w!=size.width || h!=size.height)
    {
        size.width=w; size.height=h;
        std::fclose(file);
        return ok && !color;
    }
    ok=std::fread(camera,sizeof *camera,1,file)==1;
    const Staging* planes[] = {color,depth,motion};
    uint8_t* base[3]{};
    for (int i=0; i<3 && ok; ++i)
        ok = SUCCEEDED(planes[i]->buffer->Map(0,nullptr,reinterpret_cast<void**>(&base[i])));
    auto row = [&](int i, unsigned y) {
        const auto& d=planes[i]->footprint;
        return base[i]+d.Offset+UINT64(h-1-y)*d.Footprint.RowPitch;
    };
    for (unsigned y=0; ok && y<h; ++y)
        ok=std::fread(row(0,y),8,w,file)==w;
    std::vector<uint16_t> line(w*4);
    for (unsigned y=0; ok && y<h; ++y)
    {
        if (std::fread(line.data(),8,w,file)!=w) {ok=false; break;}
        auto* z=reinterpret_cast<float*>(row(1,y));
        auto* mv=reinterpret_cast<uint16_t*>(row(2,y));
        for (unsigned x=0; x<w; ++x)
        {
            z[x]=(HalfToFloat(line[4*x])+HalfToFloat(line[4*x+1]))/1024.f;
            if (!(z[x]>=0 && z[x]<=1) || (line[4*x+2]&0x7c00)==0x7c00 ||
                (line[4*x+3]&0x7c00)==0x7c00) {ok=false; break;}
            mv[2*x]=line[4*x+2]; mv[2*x+1]=line[4*x+3];
        }
    }
    for (int i=0;i<3;++i) if (base[i]) planes[i]->buffer->Unmap(0,nullptr);
    std::fclose(file);
    return ok;
}
