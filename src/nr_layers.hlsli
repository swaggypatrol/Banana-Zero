// The guides in this file are sampled for classification only. No history
// colour or neighbours' colour are added to the current pixel.
// u2 is bound only for a validated, same-frame pre-FG scene.
RWTexture2D<float4> gCompanion : register(u2);
// A small error in premultiplied UI can dominate the recovered scene at
// near-opaque edges. Use identical damping for one pass and the P2 input.
float3 RecoverScene(float3 original, float3 corrected, float3 packed, float visible)
{
    return saturate(original + (corrected-packed)*smoothstep(.02,.20,visible)/max(visible,.02));
}
float3 Uncover(uint2 p, float3 a)
{
    float4 b = gRaw.Load(int3(p,0));
    float3 original = gProxy.Load(int3(p,0)).rgb;
    // Bound half-float cancellation around near-opaque UI silhouettes.
    return RecoverScene(original,a,b.rgb,1-b.a);
}

// Transfer only the change from P2. Both sides of the difference have the
// same footprint, so a neutral P2 cannot soften or sharpen the P1 image.
float2 LayerPair(uint2 p, float3 first)
{
    if (!(g.reserved & NR_SPLIT_GRID))
        return float2(dot(saturate(first),kLuma),dot(saturate(gExposure.Load(int3(p,0)).rgb),kLuma));
    uint2 size=uint2(g.modelWidth,g.modelHeight);
    float2 uv=clamp((float2(p)+.5)*size/float2(g.width,g.height)-.5,0,float2(size-1));
    float2 t=frac(uv), light=0;
    [unroll] for(uint j=0;j<4;j++)
    {
        uint2 offset=uint2(j&1,j>>1);
        int3 q=int3(min(uint2(uv)+offset,size-1),0);
        float2 w=lerp(1-t,t,float2(offset));
        light+=w.x*w.y*float2(dot(saturate(gValue.Load(q).rgb),kLuma),
                                dot(saturate(gExposure.Load(q).rgb),kLuma));
    }
    return light;
}

// t0 depth, t1 clean P1, t2 original, t3 P2, t4 motion, t5 P2 input, t6 packed back+coverage.
// One coalesced halo per group. x log reference, y additional EV in proxy
// space, z guide log depth, w visible coverage. Suppress non-finite sources.
groupshared float4 nrTile[20*20];
float4 LayerTap(uint2 p)
{
    float3 a = gModel.Load(int3(p,0)).rgb;
    float2 light = LayerPair(p,a);
    float d = 0, v = 1;
    if (g.flags & NR_FLAG_UI_NATIVE) v = saturate(1-gRaw.Load(int3(p,0)).a);
    if (g.flags & NR_FLAG_STABLE_DEPTH)
    {
        float z = SurfaceDepthAt(p);
        if (!isfinite(z) || IsSky(z)) v=0;
        else d = SurfaceLogDepth(z,0);
    }
    if (!all(isfinite(a)) || !all(isfinite(light)) || v < .05) return 0;
    float x = log2(.018 + dot(saturate(a),kLuma));
    float e = log2(.018 + light.y) - log2(.018 + light.x);
    return float4(x, clamp(e,-.7,.7),d,v);
}
float4 RingMean(int center, float4 c, int r)
{
    float4 moments=0;
    [unroll] for (int k=0;k<8;k++)
    {
        int dx=(k==0||k==4) ? 0 : (k<4 ? 1 : -1);
        int dy=(k==2||k==6) ? 0 : (k>2&&k<6 ? 1 : -1);
        float4 q = nrTile[center + r*(dx+20*dy)];
        float edge=abs(q.x-c.x);
        float w = q.w * exp2(-abs(q.z-c.z)*7.0 - 2.6*edge*edge);
        moments += w*float4(q.y,1,min(edge,.35),min(abs(q.y-c.y),.25));
    }
    return moments;
}
void ExtractLayers(uint2 id, uint2 local, uint lane)
{
    [loop] for(uint j=lane;j<400;j+=64)
    {
        int2 p=int2(id)-int2(local)+int2(j%20,j/20)-6;
        nrTile[j]=LayerTap(clamp(p,0,int2(g.width,g.height)-1));
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x>=g.width || id.y>=g.height) return;
    int center=126+int(local.y)*20+int(local.x);
    float4 c=nrTile[center];
    if (c.w<=0) { gTarget[id]=0;return; }
    int r=g.height>=1440 ? 3 : 2;
    float4 small=RingMean(center,c,1);
    float4 wide=RingMean(center,c,r) + .72*RingMean(center,c,r*2);
    float localMean=(small.x + c.y*1.5)/(small.y+1.5);
    float base=(wide.x + .35*small.x + c.y)/(wide.y+.35*small.y+1);
    // Remove the DC term. A uniform exposure edit cannot create a detail signal.
    float detail=(c.y-localMean) + .86*(localMean-base);
    float texture=small.z/max(small.y,.1)+.35*wide.z/max(wide.y,.1);
    float confidence=smoothstep(.003,.053,texture)*smoothstep(1.4,5.2,small.y);
    float3 original=gProxy.Load(int3(id,0)).rgb;
    float3 a=gModel.Load(int3(id,0)).rgb;
    float y=dot(a,kLuma);
    float room=smoothstep(.025,.105,y)*(1-smoothstep(.68,.965,max(Max3(a),Max3(original))));
    room*=smoothstep(.10,.88,c.w);
    if(g.flags&NR_FLAG_STABLE_MOTION)
    {
        uint2 size=uint2(g.outWidth,g.outHeight);
        uint2 q=min((2*id+1)*size/(2*uint2(g.width,g.height)),size-1);
        float2 flow=gSlope.Load(int3(q+uint2(g.motionBaseX,g.motionBaseY),0)).xy*float2(g.stepX,g.stepY);
        if(all(isfinite(flow))) room*=1-.68*smoothstep(.006,.065,length(flow));
    }
    // Winsorise isolated outliers relative to nearby second-pass structure.
    float knee=clamp(.026 + 2.4*small.w/max(.2,small.y),.035,.19);
    float fine=clamp(detail,-knee,knee)*confidence;
    float broad=clamp(base,-.21,.16);
    float2 bands=room*float2(fine,broad);
    gTarget[id]=all(isfinite(bands)) ? float4(bands,0,1) : 0;
}
// t1 = unweighted bands, t2 = clean P1. Sample a stratified grid only
// during acquisition. No scene pixels or neural output are read back.
void SampleLayers(uint2 id)
{
    uint2 grid=uint2(NR_LAYER_COLS,NR_LAYER_ROWS);
    if (any(id>=grid)) return;
    uint i=id.y*NR_LAYER_COLS+id.x;
    uint2 phase=(g.part*uint2(5,11)+uint2(3,7))%16;
    uint2 p=((id*16+phase)*uint2(g.width,g.height))/(grid*16);
    float4 bands=gModel.Load(int3(p,0));
    float3 a=gProxy.Load(int3(p,0)).rgb;
    float y=dot(a,kLuma);
    bool usable=bands.w>.5 && y>.085 && Max3(a)<.83 && all(isfinite(a));
    if (g.flags & NR_FLAG_UI_NATIVE) usable=usable && gRaw.Load(int3(p,0)).a<.02;
    if (g.flags & NR_FLAG_STABLE_MOTION)
    {
        uint2 size=uint2(g.outWidth,g.outHeight);
        uint2 q=min((2*p+1)*size/(2*uint2(g.width,g.height)),size-1);
        float2 flow=gSlope.Load(int3(q+uint2(g.motionBaseX,g.motionBaseY),0)).xy*float2(g.stepX,g.stepY);
        usable=usable && all(isfinite(flow)) && dot(flow,flow)<.000144;
    }
    // Signed EV in 1/1024 stops, biased by 256. A coarse brightness bin
    // distinguishes a usable view from a nearly uniform loading screen.
    uint2 b=uint2(round(clamp(bands.xy,-.24,.24)*1024)+256);
    uint packet=b.x|(b.y<<9)|(uint(saturate(y)*63)<<18);
    gDump.Store(i*4,usable ? packet : 0);
    if (!i) gDump.Store(NR_LAYER_COLS*NR_LAYER_ROWS*4,g.frame);
}
float3 ApplyLayers(uint2 p, float3 first, bool nativeUI)
{
    // Late UI works at a fixed reference white, leaving t3 available.
    // Without UI, t6 is free at any Pure NR+ model size.
    float2 ev = nativeUI ? gExposure.Load(int3(p,0)).xy : gRaw.Load(int3(p,0)).xy;
    float gain=clamp(dot(ev,float2(g.outWidth,g.outHeight)*.001),-.23,.20);
    if (!isfinite(gain) || abs(gain)<1e-6) return first;
    // Keep hue even if one channel would clip.
    float scale=min(exp2(gain),1/max(Max3(first),1e-4));
    return first*scale;
}
