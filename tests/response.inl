// Offline only. Each constant mask is evaluated from a reset, with its own
// eight frames of static history. Never linked into either shipping DLL.
bool ResponseFrame(const std::wstring& dir,unsigned w,unsigned h,std::vector<uint16_t>& colour)
{
    FILE* f=nullptr;
    if(_wfopen_s(&f,(dir+L"\\frame.rgba16").c_str(),L"rb") || !f)return false;
    const bool ok=colour.size()==size_t(w)*h*4 && fread(colour.data(),2,colour.size(),f)==colour.size() && fgetc(f)==EOF;
    fclose(f);
    return ok;
}
bool ResponseSweep(const Model& model,void* handle,NVSDK_NGX_Parameter* block,const Inputs& in,const std::wstring& dir)
{
    FILE* cfg=nullptr;
    if(_wfopen_s(&cfg,(dir+L"\\settings.txt").c_str(),L"r") || !cfg)return false;
    const unsigned w=in.width,h=in.height;
    auto state=D3D12_RESOURCE_STATE_COPY_DEST;
    auto mask=MakeTexture(DXGI_FORMAT_R16G16B16A16_FLOAT,w,h,D3D12_RESOURCE_FLAG_NONE,state);
    std::vector<uint16_t> data(size_t(w)*h*4);
    std::vector<float> rgb;
    Tunables t{};
    unsigned index=0;
    float r=1.f,gain=1.f,b=1.f;
    bool ok=mask!=nullptr;
    while(ok && fscanf_s(cfg,"%f%f%f",&r,&gain,&b)==3)
    {
        if(++index>160 || !(r>=0 && r<=1 && gain>=0 && gain<=1.5f && b>=0 && b<=1.5f)){ok=false;break;}
        const uint16_t value[]={FloatToHalf(r),FloatToHalf(gain),FloatToHalf(b),FloatToHalf(1.f)};
        for(size_t j=0;j<data.size();j+=4)memcpy(data.data()+j,value,sizeof value);
        if(!UploadNow(mask,data.data(),w*8,h,state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)){ok=false;break;}
        state=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        SetMask(block,mask,w,h);
        ok=Run(model,handle,block,in,&t,8,&rgb);
        SetMask(block,nullptr,0,0);
        if(!ok || rgb.size()!=size_t(w)*h*3) { ok=false;break; }
        for(size_t j=0;j<rgb.size();++j){
            if(!std::isfinite(rgb[j])){ok=false;break;}
            data[j]=FloatToHalf(rgb[j]);
        }
        if(!ok)break;
        FILE* dst=nullptr;
        std::wstring fn=dir+L"\\test"+std::to_wstring(index)+L".rgb16";
        if(_wfopen_s(&dst,fn.c_str(),L"wbx")||!dst){ok=false;break;}
        ok=fwrite(data.data(),2,rgb.size(),dst)==rgb.size();
        if(fclose(dst)!=0)ok=false;
    }
    if (ferror(cfg) || !feof(cfg)) ok = false;
    if(mask)mask->Release();
    fclose(cfg);
    if (ok && index)
    {
        // Written last. A partial or mixed-preset sweep must never be fitted.
        FILE* stamp=nullptr;
        if (_wfopen_s(&stamp,(dir+L"\\response.txt").c_str(),L"wx") || !stamp) return false;
        const auto& caps=g_modelCapabilities;
        ok = fprintf(stamp,"%u.%u.%u.%u %u %u %u %u\n",caps.major,caps.minor,caps.build,caps.revision,
                     caps.ResolvePreset(ModelRequestedPreset(g_requestedModel)), w, h, index)>0;
        if(fclose(stamp)!=0) ok=false;
    }
    Say("response: %u eight-frame evaluations, status %d",index,int(ok));
    return ok && index>0;
}
