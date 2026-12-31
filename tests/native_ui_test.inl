// Real NGX on the same command list used by nrprobe. Includes both ways to
// supply coverage, a correction-off control, and a subsequent reuse control.
void NativeTests13(const Model& m,void* handle,NVSDK_NGX_Parameter* p,const Inputs& in)
{
    const unsigned w=in.width,h=in.height;
    const size_t count=size_t(w)*h;
    std::vector<float> source,base,got;
    std::vector<uint16_t> ui(count*4),back(count*4),alpha(count);
    std::vector<uint8_t> channel(count),rgba(count*4);
    const Tunables normal{};
    ModelSetUI(p,{});
    SetMask(p,nullptr,0,0);
    if(!ReadRgb(in.colour,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,w,h,&source) ||
       !Run(m,handle,p,in,&normal,2,&base))
    {
        Expect(false,"T13 baseline");return;
    }
    constexpr float overlay[]={.625f,.25f,.5f};
    for(size_t i=0;i<count;++i)
    {
        const float a=float(3*(i%w)/w)*0.5f;
        ui[4*i+3]=alpha[i]=FloatToHalf(a);
        back[4*i+3]=FloatToHalf(a);
        channel[i]=rgba[4*i+3]=uint8_t(a*255+.5f);
        for(unsigned c=0;c<3;++c)
        {
            ui[4*i+c]=FloatToHalf(1.f-overlay[c]);
            rgba[4*i+c]=uint8_t(255.f*(1.f-overlay[c]));
            back[4*i+c]=FloatToHalf((1-a)*source[3*i+c]+a*overlay[c]);
        }
    }
    auto* b=MakeFilled(DXGI_FORMAT_R16G16B16A16_FLOAT,w,h,back.data(),w*8);
    auto* a=MakeFilled(DXGI_FORMAT_R16_FLOAT,w,h,alpha.data(),w*2);
    auto* u=MakeFilled(DXGI_FORMAT_R16G16B16A16_FLOAT,w,h,ui.data(),w*8);
    auto* r8=MakeFilled(DXGI_FORMAT_R8_UNORM,w,h,channel.data(),w);
    auto* rgba8=MakeFilled(DXGI_FORMAT_R8G8B8A8_UNORM,w,h,rgba.data(),w*4);
    const auto run=[&](const char* name,NativeUIInputs args){
        ModelSetUI(p,args);
        if(!Run(m,handle,p,in,&normal,2,&got)) {Expect(false,"T13 %s evaluation",name);return;}
        double sum[3]{},peak[3]{},delta[3]{};
        size_t nums[3]{};
        bool finite=true;
        for(size_t i=0;i<count;++i) for(unsigned c=0;c<3;++c){
            const unsigned k=unsigned(3*(i%w)/w);
            const size_t idx=3*i+c;
            const double orig=source[idx],old=base[idx],v=got[idx];
            const double current=args.back==b?HalfToFloat(back[4*i+c]):orig;
            const double opacity=(args.alpha==r8||args.ui==rgba8)?channel[i]/255.:k*.5;
            const double target=args.enabled ? std::clamp(current+(1-opacity)*(old-orig),0.,1.) : old;
            const double err=std::fabs(v-target);
            sum[k]+=err;
            peak[k]=std::max(peak[k],err);
            delta[k]+=std::fabs(v-orig);
            ++nums[k];
            finite &= std::isfinite(v);
        }
        for(unsigned k=0;k<3;++k)if(nums[k]){sum[k]/=nums[k];delta[k]/=nums[k];}
        Say("T13 %s mean=[%.7f %.7f %.7f] max=[%.6f %.6f %.6f] changed=[%.6f %.6f %.6f]",
            name,sum[0],sum[1],sum[2],peak[0],peak[1],peak[2],delta[0],delta[1],delta[2]);
        Expect(finite && delta[0]>.001 && sum[0]<.001 && sum[1]<.001 && sum[2]<.001 &&
               (!args.enabled||peak[2]<.001),"T13 %s clear / translucent / opaque",name);
    };
    if(!a||!b||!u||!r8||!rgba8)Expect(false,"T13 texture setup");
    else
    {
        run("disabled",{b,a,nullptr,w,h,false});
        run("UIAlpha",{b,a,nullptr,w,h,true});
        run("RGBA",{b,nullptr,u,w,h,true});
        run("packed-alpha",{b,nullptr,b,w,h,true});
        run("real-R8",{b,r8,nullptr,w,h,true});
        run("real-RGBA8",{b,nullptr,rgba8,w,h,true});
        run("scene-as-base",{in.colour,a,nullptr,w,h,true});
        run("reused",{});
    }
    ModelSetUI(p,{});
    if(a)a->Release();
    if(u)u->Release();
    if(r8)r8->Release();
    if(rgba8)rgba8->Release();
    if(b)b->Release();
}
