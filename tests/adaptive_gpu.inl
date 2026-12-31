// Production DXIL, GPU readback only in tests. 48x27 also exercises partial groups.
#include "adaptive_pipeline.h"
void TestAdaptive()
{
    constexpr UINT w=AD_TAP_W,h=AD_TAP_H,mid=w*13+24;
    constexpr auto srv=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,uav=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12RootSignature* root{};
    ID3D12PipelineState* pso{};
    Must(BuildAdaptive(g.device,D3D12SerializeRootSignature,&root,&pso),"adaptive pipeline");
    auto* cb=MakeBuffer(AD_ALIGNMENT,D3D12_HEAP_TYPE_UPLOAD);
    auto* mask=MakeTexture(kHalf.dxgi,w,h,uav);
    auto* taps=MakeTexture(kHalf.dxgi,w,h,uav);
    auto* k0=MakeTexture(DXGI_FORMAT_R32G32_UINT,w,h,uav);
    auto* k1=MakeTexture(DXGI_FORMAT_R32G32_UINT,w,h,uav);
    ID3D12Resource* src[AD_COUNT]{};
    AdaptiveCB c{};
    c.width=c.rw=c.mw=w;c.height=c.rh=c.mh=h;c.manualWeight=1;
    c.temporal=.82f;c.preExposure=c.evScale=1;c.skyStructure=.71f;c.skyTone=.95f;
    c.mvX=1.f/w;c.mvY=1.f/h;c.flags=AD_HW|AD_PACKED|AD_TABLE|AD_PROBE|AD_STORE|AD_SCENE;
    for(auto& t:c.base)t=~0u;
    auto fill=[&](int id,Pixel value,int special=-1,Pixel alt=Pixel{}){
        if(!src[id])src[id]=MakeTexture(kHalf.dxgi,w,h,srv);
        std::vector<uint8_t> b(w*h*8);
        for(int i=0;i<int(w*h);++i)Encode(kHalf,i==special?alt:value,b.data()+i*8);
        Upload(src[id],b,8,srv);c.base[id]=0;
    };
    auto skip=[&](int id){c.base[id]=~0u;};
    auto view=[&](unsigned slot,ID3D12Resource* resource,DXGI_FORMAT fmt){
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format=fmt;d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;d.Texture2D.MipLevels=1;
        d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        g.device->CreateShaderResourceView(resource,&d,Cpu(slot));
    };
    Pixel sample{};
    auto run=[&](bool history=false,UINT pos=AD_TAP_W*13+24){
        c.flags=(c.flags&~AD_REUSE)|(history?AD_REUSE:0u);
        for(unsigned id=0;id<AD_COUNT;++id)view(id,c.base[id]!=~0u?src[id]:nullptr,kHalf.dxgi);
        if(history)Barrier(k0,uav,srv);
        view(AD_COUNT,history?k0:nullptr,DXGI_FORMAT_R32G32_UINT);
        WriteTextureUav(AD_SRVS,{mask,kHalf.dxgi});
        WriteTextureUav(AD_SRVS+1,{k1,DXGI_FORMAT_R32G32_UINT});
        WriteTextureUav(AD_SRVS+2,{taps,kHalf.dxgi});
        void* ptr=nullptr;Must(cb->Map(0,nullptr,&ptr),"adaptive cb");
        memcpy(ptr,&c,sizeof c);cb->Unmap(0,nullptr);
        g.list->SetDescriptorHeaps(1,&g.heap);g.list->SetComputeRootSignature(root);
        g.list->SetPipelineState(pso);g.list->SetComputeRootConstantBufferView(0,cb->GetGPUVirtualAddress());
        g.list->SetComputeRootDescriptorTable(1,g.heap->GetGPUDescriptorHandleForHeapStart());
        g.list->Dispatch((w+7)/8,(h+7)/8,1);
        if(history)Barrier(k0,srv,uav);
        UavBarrier(k1);std::swap(k0,k1);
        auto raw=Read(mask,8,uav);
        auto probed=Read(taps,8,uav);
        sample=Decode(kHalf,probed.data()+pos*8);
        bool valid=true;
        for(UINT i=0;i<w*h;++i){
            auto px=Decode(kHalf,raw.data()+8*i);
            px.b*=(c.flags&AD_HALF_B)?2.f:(c.flags&AD_DOUBLE_B)?.5f:1.f;
            valid&=px.r>=.68f&&px.r<=1.f&&px.g>=.8f&&px.g<=1.17f&&px.b>=.65f&&px.b<=1.51f&&px.a==1;
        }
        Check(valid,"adaptive: finite, bounded controls at all pixels");
        return Decode(kHalf,raw.data()+pos*8);
    };
    Pixel neutral=run();
    Check(neutral.r==1&&neutral.g==1&&neutral.b==1,"adaptive: identity without guidance");
    const auto htFlags=c.flags;
    c.flags=(htFlags&~AD_TABLE)|AD_CC_TABLE;
    const auto ccBlank=run();
    Check(ccBlank.r==1 && ccBlank.g==1 && ccBlank.b==1,"FP8: absent guides leave the mask neutral");
    fill(0,{.5f});fill(1,{0,0});fill(5,{0,0,1,.85f});
    fill(7,{.35f,.30f,.21f});fill(8,{.035f,.035f,.035f});fill(3,{.35f,.30f,.21f});
    auto compareCC=[&](bool textured, const char* tag){
        c.flags&=~AD_CC_TABLE;
        const auto before=run();
        c.flags|=AD_CC_TABLE;
        const auto after=run();
        Check(before.r==after.r && before.g==after.g &&
              (textured ? (after.b>1 && after.b<before.b) : after.b==before.b),
              "FP8: %s, B %.4f -> %.4f, identical R/G",tag,before.b,after.b);
    };
    compareCC(false,"uniform matte");
    for(int i:{3,7}) fill(i,{.04f,.05f,.08f},mid,{.6f,.8f,.9f});
    compareCC(true,"supported texture");
    skip(7);
    compareCC(false,"missing diffuse");
    fill(7,{.04f,.05f,.08f},mid,{.6f,.8f,.9f});
    c.flags&=~AD_PACKED;
    compareCC(false,"missing roughness");
    c.flags|=AD_PACKED;
    fill(5,{0,0,1,.03f});
    compareCC(false,"gloss protection");
    fill(0,{1});
    compareCC(false,"sky controls");
    c.flags=htFlags;
    fill(0,{.5f});fill(5,{0,0,1,.85f});
    fill(7,{.35f,.30f,.21f});fill(3,{.35f,.30f,.21f});
    auto matte=run();
    const auto keys=Read(k0,8,uav);
    for (unsigned direction : {AD_HALF_B,AD_DOUBLE_B})
    {
        c.flags|=direction;
        const auto shifted=run();
        const float k=direction==AD_HALF_B?2.f:.5f;
        Check(shifted.r==matte.r && shifted.g==matte.g && shifted.b*k==matte.b && keys==Read(k0,8,uav),
              "adaptive: normalized B, tone and temporal keys stay exact (%.1f)",double(k));
        c.flags&=~direction;
    }
    Check(matte.r==1&&matte.b>1.07f,"adaptive: rough material retains light and receives structure %.4f",matte.b);
    run(true);
    Check(sample.r>.73f&&sample.a<.003f,"adaptive: stable correspondence %.3f drift %.5f",sample.r,sample.a);
    fill(5,{0,0,1,.04f});
    auto gloss=run(true);
    Check(gloss.b<.93f&&sample.r==0,"adaptive: polished surface %.4f rejects prior material",gloss.b);
    fill(42,{5});fill(10,{7,0});
    auto moving=run();
    Check(moving.r<.94f&&moving.b<=gloss.b+.001f,"adaptive: reflection vector divergence protects glossy surface %.4f",moving.r);
    skip(42);skip(10);
    fill(5,{0,0,1,.85f});
    fill(58,{-.31f});
    auto soft=run();
    Check(soft.b<matte.b-.08f,"adaptive: signed SSS guide %.4f",soft.b);
    skip(58);
    for(int id:{12,26,27,28,29,36,37,52,61,64,68}){
        fill(id,{1,1,1});auto effect=run();
        Check(effect.r<.98f&&effect.b<matte.b,"adaptive: effect tag %d guard %.3f/%.3f",id,effect.r,effect.b);
        skip(id);
    }
    for(int id:{39,40,41,62,65}){
        fill(id,{.025f,.022f,.021f});auto effect=run();
        Check(effect.r<.96f,"adaptive: before/scene differential %d",id);
        skip(id);
    }
    fill(52,{0,0,1});auto colouredOpacity=run();skip(52);
    Check(colouredOpacity.r<.9f,"adaptive: per-channel transparency opacity");
    fill(40,{.35f,.30f,.21f});auto same=run();
    Check(same.b==matte.b&&same.r==1,"adaptive: identical transparency inputs are neutral");skip(40);
    fill(3,{.35f,.30f,.21f},mid,{4,4,4});auto glare=run();
    Check(glare.r<.96f&&glare.b<matte.b,"adaptive: uncorrelated light spike not treated as texture %.3f",glare.r);
    fill(3,{.35f,.30f,.21f},mid,{.60f,.52f,.38f});
    auto lightOnly=run();
    fill(7,{.35f,.30f,.21f},mid,{.60f,.52f,.38f});
    auto paint=run();
    Check(paint.b>lightOnly.b+.06f,"adaptive: coherent paint %.3f receives more relief than a lighting edge %.3f",paint.b,lightOnly.b);
    fill(7,{.35f,.30f,.21f});fill(3,{.35f,.30f,.21f});
    fill(0,{1});auto sky=run();
    Check(fabsf(sky.b-.71f)<.002f&&fabsf(sky.g-.95f)<.002f,"adaptive: sky controls preserved");
    c.flags|=AD_REVERSE;fill(0,{0});sky=run();
    Check(fabsf(sky.b-.71f)<.002f,"adaptive: reversed sky");
    c.flags&=~AD_REVERSE;
    fill(0,{.5f});run();fill(11,{1});run(true);
    Check(sample.r==0,"adaptive: disocclusion vetoes valid history");skip(11);
    run();fill(68,{1});run(true);
    Check(sample.r==0,"adaptive: reactive veto");skip(68);
    run();fill(0,{.92f});run(true);
    Check(sample.r==0,"adaptive: depth mismatch without explicit hint");
    fill(0,{.5f});run();fill(7,{.02f,.02f,.02f});run(true);
    Check(sample.r==0,"adaptive: albedo mismatch");
    fill(7,{.35f,.30f,.21f});run();fill(5,{1,0,0,.85f});run(true);
    Check(sample.r==0,"adaptive: normal mismatch");
    fill(5,{0,0,1,.85f});
    // A one-pixel depth spike is rejected even with perfect motion.
    fill(0,{.5f},mid-2,{.7f});fill(1,{0,0});run();fill(0,{.7f});fill(1,{-2,0});run(true);
    Check(sample.r==0,"adaptive: isolated depth spike has no temporal authority");
    // A vertical strip with a stable centre two pixels to the left. One
    // neighbour has a steep discontinuity for the subpixel test.
    auto origin=[&](){
        std::vector<uint8_t> pixels(w*h*8);
        for(unsigned i=0;i<w*h;++i)Encode(kHalf,{(i%w>=22&&i%w<=24)?.7f:.5f},pixels.data()+8*i);
        Upload(src[0],pixels,8,srv);
        fill(1,{0,0});run();fill(0,{.7f});
    };
    origin();fill(1,{-2,0});run(true);
    Check(sample.r>.52f&&fabsf(sample.g-2)<.01f,"adaptive: previous = current + signed motion %.4f",sample.r);
    origin();fill(1,{2,0});run(true);
    Check(sample.r==0,"adaptive: wrong sign rejected");
    origin();fill(1,{-2.5f,0});run(true);
    Check(sample.r>.20f&&sample.r<.46f,"adaptive: rejects invalid bilinear taps %.4f",sample.r);
    origin();fill(1,{0,0});c.flags|=AD_CAMERA|AD_CAMERA_ONLY;
    for(int i=0;i<16;i+=5)c.clip[i]=1;
    c.clip[12]=-4.f/w;run(true);
    Check(sample.r>.275f&&sample.r<.5f,"adaptive: conservative row-vector camera fallback %.3f",sample.r);
    c.flags&=~(AD_CAMERA|AD_CAMERA_ONLY);
    fill(1,{-1,0});run(true,0);
    Check(sample.r==0,"adaptive: no history outside screen");
    fill(1,{0,0});fill(0,{.5f});run();run(false);
    Check(sample.r==0,"adaptive: reset always cuts history");
    const float nan=std::numeric_limits<float>::quiet_NaN();
    fill(1,{nan,0});run(true);Check(sample.r==0,"adaptive: invalid motion");
    fill(1,{0,0});fill(7,{nan,nan,nan});fill(58,{nan});run(true);
    Check(sample.r==0,"adaptive: invalid albedo cannot reuse history");skip(58);
    fill(7,{.35f,.30f,.21f});
    // Deterministic jitter of apparent roughness on an otherwise stable patch.
    float peakRaw=0,peakFiltered=0,lastRaw=0,lastFiltered=0;
    for(int pass=0;pass<2;pass++){
        for(int frame=0;frame<24;++frame){
            fill(5,{0,0,1,(frame&1)?.524f:.478f});
            float x=run(pass&&frame).b;
            auto& prev=pass?lastFiltered:lastRaw;
            auto& peak=pass?peakFiltered:peakRaw;
            if(frame>=8)peak=std::max(peak,fabsf(x-prev));
            prev=x;
        }
    }
    Check(peakRaw>.002f&&peakFiltered<.7f*peakRaw,"adaptive: time series peak step %.6f -> %.6f",peakRaw,peakFiltered);
    for(auto& t:c.base)t=~0u;
    c.flags=AD_PROBE;
    fill(26,{1});auto fxOnly=run();
    Check(fxOnly.r<1&&fxOnly.b==1,"adaptive: no table, no primary material, effect only");
    skip(26);fill(7,{.3f,.25f,.23f});auto only=run();
    Check(only.r==1&&only.b>=1&&only.b<1.09f,"adaptive: limited albedo-only response");
    for(auto* tex:src)if(tex)tex->Release();
    for(auto* tex:{mask,taps,k0,k1,cb})tex->Release();
    pso->Release();root->Release();
}
