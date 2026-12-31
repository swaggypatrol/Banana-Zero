// External DLSSNR control factors. The guide pass never reads the final
// colour and never sharpens, re-exposes or recolours the game's output.
bool MatOK(float x) { return (asuint(x)&0x7f800000u)!=0x7f800000u; }
bool MatRGB(float3 c) { return all((asuint(c)&0x7f800000u)!=0x7f800000u) && all(c>=-.01) && all(c<=2.0); }
bool MatHas(uint bit) { return (g.reserved & bit)!=0; }
float3 MatNormal(float3 v) { return MatHas(NR_MAT_UNSIGNED) ? v*2.0-1.0 : v; }
bool MatUnit(float3 n)
{
    float n2=dot(n,n);
    return MatOK(n2) && n2>.60 && n2<1.42;
}
float4 MaterialControls(uint2 dst)
{
    if(MatHas(NR_MAT_DEPTH))
    {
        float d=GuideDepth(dst);
        if (!MatOK(d)) return 1.0;
        if (IsSky(d)) return float4(1.0,g.skyTone,g.skyStructure,1.0);
    }
    const uint2 size=uint2(g.width,g.height);
    const uint2 q=min((2*dst+1)*size/(2*uint2(g.outWidth,g.outHeight)),size-1);
    const uint2 db=uint2(g.baseX,g.baseY),nb=uint2(g.motionBaseX,g.motionBaseY);
    float3 albedo=gModel.Load(int3(q+db,0)).rgb;
    float3 spec=gProxy.Load(int3(q+uint2(g.modelWidth,g.modelHeight),0)).rgb;
    float4 nr=gSlope.Load(int3(q+nb,0));
    float3 normal=MatNormal(nr.xyz);
    float rough=MatHas(NR_MAT_PACKED)?nr.w:gExposure.Load(int3(q+uint2(g.part,g.scale),0)).x;
    bool D=MatHas(NR_MAT_DIFFUSE)&&MatRGB(albedo);
    bool S=MatHas(NR_MAT_SPECULAR)&&MatRGB(spec);
    bool N=MatHas(NR_MAT_NORMALS)&&MatUnit(normal);
    bool R=MatHas(NR_MAT_ROUGHNESS)&&MatOK(rough)&&rough>=0.0&&rough<=1.0&&(!MatHas(NR_MAT_PACKED)||N);
    if(!(D||S||N||R)) return 1.0;
    float diffuse=D?saturate(dot(albedo,float3(.25,.60,.15))):0.0;
    float refl=S?saturate(Max3(spec)):0.0;
    // Zero-filled mirrors and missing G-buffer samples are not reliable.
    if(!N && diffuse<.0001 && refl<.0001 && !(R&&rough>.001)) return 1.0;
    float micro=0.0,edge=0.0,textureSignal=0.0;
    // Neighbourhoods measure evidence, not a semantic class. An abrupt
    // silhouette or missing neighbour softens the change instead of ringing.
    [unroll] for(int i=0;i<4;++i)
    {
        int2 stepQ=int2(i==0?-1:i==1?1:0,i==2?-1:i==3?1:0);
        uint2 p=uint2(clamp(int2(q)+stepQ,0,int2(size)-1));
        float weight=1.0;
        if(N)
        {
            float3 n=MatNormal(gSlope.Load(int3(p+nb,0)).xyz);
            float delta=MatUnit(n)?dot(n-normal,n-normal):2.0;
            weight=1.0-smoothstep(.18,.95,delta);
            micro+=weight*smoothstep(.0006,.075,delta);
            edge+=1.0-weight;
        }
        if(D)
        {
            float3 a=gModel.Load(int3(p+db,0)).rgb;
            float l=MatRGB(a)?dot(a,float3(.25,.60,.15)):diffuse;
            textureSignal+=weight*smoothstep(.025,.32,abs(l-diffuse)/(.07+diffuse+l));
        }
    }
    float detail=saturate(.25*(micro+textureSignal));
    float matte=R?smoothstep(.28,.78,rough):.46;
    float polished=R?1.0-smoothstep(.10,.54,rough):0.0;
    float glossy=S?smoothstep(.055,.52,refl):0.0;
    float reflectivity=max(polished,glossy*(1.0-.40*matte));
    if(MatHas(NR_MAT_HIT) && (R||S))
    {
        float h=gValue.Load(int3(q+uint2(g.guideWidth,g.guideHeight),0)).x;
        if(MatOK(h)&&h>0.0&&h<65000.0) reflectivity+=.10*reflectivity*(1.0-reflectivity);
    }
    float soft=0.0;
    if(MatHas(NR_MAT_SSS))
    {
        float a=gRaw.Load(int3(q+uint2(g.lightCols,g.lightRows),0)).x;
        if(MatOK(a)&&a>=0.0&&a<=1.0) soft=smoothstep(.01,.72,a);
    }
    // Full guides carry more weight. A normal-only or albedo-only pass
    // can ask for modest local structure but cannot classify a mirror.
    float confidence=(D?.23:0.0)+(S?.17:0.0)+(N?.25:0.0)+(R?.35:0.0);
    confidence*=1.0-.78*saturate(.25*edge);
    float body=(R?matte:.12)*(D?.60+.40*smoothstep(.00,.12,diffuse):.70);
    float relief=(.33*body+.17*detail)*(1.0-.94*reflectivity)*(1.0-.94*soft);
    float protect=max(soft*.85,reflectivity);
    float tone=1.0+confidence*(.32*relief-.17*reflectivity);
    float structure=1.0+confidence*(relief-.34*protect);
    // Keep NR's blend (and hence its own lighting) intact. Limit the two
    // local controls, leaving all global user sliders exactly as configured.
    return float4(1.0,clamp(tone,.83,1.16),clamp(structure,.66,1.50),1.0);
}
