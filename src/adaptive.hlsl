// Single dispatch at guide resolution. All reads refer to this evaluation,
// except for our own compact factors and correspondence keys. No colour history.
#include "adaptive_shared.h"
#include "ht_response.hlsli"
#include "cc_response.hlsli"
ConstantBuffer<AdaptiveCB> g:register(b0);
Texture2D<float4> guide[AD_COUNT]:register(t0);
Texture2D<uint2> oldKeys:register(t72);
RWTexture2D<float4> maskOut:register(u0);
RWTexture2D<uint2> newKeys:register(u1);
RWTexture2D<float4> probe:register(u2);
bool Flag(uint b){return (g.flags&b)!=0;}
bool OK(float x){return (asuint(x)&0x7f800000u)!=0x7f800000u;}
bool Valid(float3 x){return all((asuint(x)&0x7f800000u)!=0x7f800000u)&&all(x>=-.03)&&all(x<65504.0);}
bool RGB(float3 x){return Valid(x)&&all(x<=2.0);}
bool Has(uint id){return g.base[id>>2][id&3]!=0xffffffffu;}
float4 LoadAt(uint id,uint2 q)
{
    uint base=g.base[id>>2][id&3];
    return guide[id].Load(int3(q+uint2(base&65535u,base>>16),0));
}
float4 Read(uint id,uint2 q)
{
    [branch] if(Has(id))return LoadAt(id,q);
    return 0;
}
float Unit(uint id,uint2 q){
    float v=Read(id,q).x;
    return OK(v)&&v>=0&&v<=1.001?saturate(v):0;
}
float Peak(float3 x){return max(x.x,max(x.y,x.z));}
float Y(float3 x){return max(0,dot(x,float3(.2126,.7152,.0722)));}
float L(float3 c){return max(0,dot(c,float3(.25,.60,.15)));}
float3 NDecode(float3 x){return Flag(AD_UNSIGNED)?2*x-1:x;}
bool Normal(float3 x){float a=dot(x,x);return OK(a)&&a>.60&&a<1.42;}
float Difference(uint before,uint after,uint2 q,float3 scene,bool light)
{
    if(!Has(before))return 0;
    float3 a=LoadAt(before,q).xyz,b=scene;
    if(Has(after))b=LoadAt(after,q).xyz;
    else if(!light)return 0;
    if(!Valid(a)||!Valid(b))return 0;
    float d=Y(abs(b-a))/(.009+Y(a)+Y(b));
    // A non-adjacent pair contains downstream effects too.
    return smoothstep(.012,.32,d)*(Has(after)?.98:.68);
}
float Residual(uint id,uint2 q,float l)
{
    float x=Read(id,q).x;
    if(!OK(x)||abs(x)>65000)return 0;
    // RR's screen-space guides may be signed luminance differences.
    return smoothstep(.014,.45,abs(x)/(.07+abs(x)+l));
}
float3 Row(uint i,float d){return lerp(kHT[i],kHT[i+5],d);}
float3 Table(float s,float d)
{
    float3 x=lerp(Row(0,d),Row(1,d),smoothstep(.70,.91,s));
    x=lerp(x,Row(2,d),smoothstep(.91,1.0,s));
    x=lerp(x,Row(3,d),smoothstep(1.0,1.18,s));
    return lerp(x,Row(4,d),smoothstep(1.18,1.4,s));
}
// 64 bits per pixel, no game data is kept alive. 16-bit log depth,
// oct normal (6+5), roughness (5), three signed control deltas (5+6+9),
// diffuse (6), relative scene luminance (6). The neutral code is exact.
float2 Oct(float3 n)
{
    n/=max(dot(abs(n),1.0),1e-6);
    return n.z>=0?n.xy:(1-abs(n.yx))*float2(n.x<0?-1:1,n.y<0?-1:1);
}
float3 UnOct(float2 e)
{
    float3 n=float3(e,1-dot(abs(e),1.0));
    n.xy+=float2(n.x<0?1:-1,n.y<0?1:-1)*saturate(-n.z);
    return normalize(n);
}
uint2 Key(float z,float3 n,float rough,float alb,float l,float3 control)
{
    uint2 oct=uint2(round((.5+.5*Oct(n))*float2(63,31)));
    uint a=f32tof16(z)|(oct.x<<16)|(oct.y<<22)|(uint(round(rough*31))<<27);
    uint b=uint(round(saturate((1-control.x)*3.0)*31)) |
        (uint(round(clamp(32+(control.y-1)*156,0,63)))<<5) |
        (uint(round(clamp(206+(control.z-1)*600,0,511)))<<11) |
        (uint(round(saturate(sqrt(alb))*63))<<20)|(uint(round(saturate((l+11)/16)*63))<<26);
    return uint2(a,b);
}
float LogDepth(float d)
{
    float z=Flag(AD_HW)?(Flag(AD_REVERSE)?d:1-d):abs(d);
    return log2(max(1e-9,z));
}
float LightStop(float y){return clamp(log2(max(y,1e-5)),-11,5);}
float3 Decode(uint b)
{
    return float3(1-(b&31)/93.0,1+(int((b>>5)&63)-32)/156.0,1+(int((b>>11)&511)-206)/600.0);
}
struct Surface{
    float3 target,n;
    float z,r,a,light,edge,guard,reactive;
    bool track;
};
float2 FindMV(uint2 dst)
{
    uint2 m=min((dst*2+1)*uint2(g.mw,g.mh)/(uint2(g.width,g.height)*2),uint2(g.mw,g.mh)-1);
    return Read(1,m).xy;
}
bool MotionOK(float2 m)
{
    return OK(m.x)&&OK(m.y)&&all(abs(m)<65000.0)&&
        !(Flag(AD_INVALID_MV)&&all(m==g.invalidMV));
}
float Mismatch(uint id,uint2 q,float2 mv)
{
    if(!Has(id)||!Has(1)||!MotionOK(mv))return 0;
    float2 m=LoadAt(id,q).xy;
    if(!MotionOK(m)||all(abs(m)<1e-8))return 0;
    return smoothstep(.45,5,length((mv-m)*float2(g.mvX,g.mvY)*float2(g.rw,g.rh)));
}
float Distance(float x){return OK(x)&&x>0&&x<65000?x:0;}
Surface Estimate(uint2 dst,uint2 q,float depth,float2 mv)
{
    Surface s=(Surface)0;
    s.n=float3(0,0,1);s.target=1;
    uint2 size=uint2(g.rw,g.rh);
    if(Has(0)&&(!OK(depth)||(Flag(AD_HW)&&(depth<0||depth>1))))return s;
    if(Flag(AD_HW) && (Flag(AD_REVERSE)?depth<=1e-6:depth>=1-1e-6))
    {
        s.target=float3(1,g.skyTone,g.skyStructure);
        return s;
    }
    float4 nr=Read(5,q);
    float3 n=NDecode(nr.xyz),alb=Read(7,q).rgb,sp=Read(8,q).rgb,scene=Read(3,q).rgb;
    bool D=Has(7)&&RGB(alb),S=Has(8)&&RGB(sp),N=Has(5)&&Normal(n);
    float r=Flag(AD_PACKED)?nr.a:Read(6,q).r;
    bool R=(Flag(AD_PACKED)?N:Has(6))&&OK(r)&&r>=0&&r<=1;
    bool C=Has(3)&&Valid(scene);
    float a=D?saturate(L(alb)):0,refl=S?saturate(Peak(sp)):0;
    if(!N&&a<.0001&&refl<.0001&&!(R&&r>.001))D=S=R=false;
    if(!D)alb=0;
    if(!R)r=.46;
    if(!C)scene=0;
    if(N)s.n=normalize(n);
    float y=Y(scene);
    float exposure=Read(13,0).x;
    float ev=OK(exposure)&&exposure>1e-7&&exposure<65504?exposure*g.evScale:1;
    float radiance=y*ev/max(.00001,g.preExposure);
    s.z=LogDepth(depth);s.r=r;s.a=a;s.light=C?LightStop(radiance):0;
    // Local log(scene/albedo) cancels uniform exposure. Matching signed
    // gradients support material; unexplained variation may be shading.
    float micro=0,textureSignal=0,edge=0,lit=0,coherent=0,proxy=0;
    float logA=log2(.025+a),logY=log2(.004+y);
    [unroll]for(int i=0;i<4;++i)
    {
        int2 stepQ=int2(i==0?-1:i==1?1:0,i==2?-1:i==3?1:0);
        uint2 u=uint2(clamp(int2(q)+stepQ,0,int2(size)-1));
        float weight=1,relief=0;
        if(N){
            float3 n2=NDecode(LoadAt(5,u).xyz);
            float delta=Normal(n2)?dot(n2-n,n2-n):2;
            weight=1-smoothstep(.18,.95,delta);
            relief=smoothstep(.0006,.075,delta);
            micro+=weight*relief;
        }
        if(Has(0)){
            uint2 dp=uint2(clamp(int2(dst)+stepQ,0,int2(g.width,g.height)-1));
            float dz=LoadAt(0,dp).x;
            float gap=OK(dz)?abs(LogDepth(dz)-s.z):2;
            weight*=1-smoothstep(.035,.24,gap);
        }
        edge+=1-weight;
        float da=0,paint=0;
        if(D){
            float3 a2=LoadAt(7,u).xyz;
            if(RGB(a2)){
                float other=saturate(L(a2));
                da=log2(.025+other)-logA;
                paint=smoothstep(.025,.32,L(abs(alb-a2))/(.07+a+other));
                textureSignal+=weight*paint;
            }
        }
        if(C){
            float3 c2=LoadAt(3,u).rgb;
            if(Valid(c2)){
                float yc=Y(c2);
                float dy=log2(.004+yc)-logY;
                float err=abs(dy-da);
                float supported=max(relief,paint*(1-smoothstep(.08,.76,err)));
                coherent+=weight*supported;
                lit+=weight*smoothstep(.11,.88,err)*(1-.82*supported);
                proxy+=weight*abs(yc-y)/(.03+yc+y);
            }
        }
    }
    s.edge=saturate(.25*edge);
    float detail=saturate(.25*(micro+textureSignal));
    float evidence=C?saturate(.25*coherent):detail;
    float lighting=C&&D?.25*lit:0;
    float matte=R?smoothstep(.28,.78,r):.46;
    float polished=R?1-smoothstep(.10,.54,r):0;
    float glossy=S?smoothstep(.055,.52,refl):0;
    float mirror=max(polished,glossy*(1-.40*matte));
    float3 ref=Read(38,q).rgb;
    float reflected=Has(38)&&RGB(ref)?smoothstep(.05,.65,Peak(ref)):0;
    float4 sr=Read(43,q),dr=Read(46,q);
    float specHit=Distance(Read(42,q).r);
    if(!specHit)specHit=Distance(sr.w);
    float diffuseHit=Distance(Read(45,q).r);
    if(!diffuseHit)diffuseHit=Distance(dr.w);
    float3 ray=Has(44)?Read(44,q).xyz:sr.xyz;
    float3 diffuseRay=Has(47)?Read(47,q).xyz:dr.xyz;
    float divergent=Normal(ray)&&Normal(diffuseRay)?smoothstep(.09,1.2,1-dot(ray,diffuseRay)):0;
    float incidence=Normal(ray)&&N?1-saturate(abs(dot(s.n,ray))):0;
    float refMotion=max(Mismatch(10,q,mv),Mismatch(31,q,mv));
    float travel=diffuseHit>0&&specHit>0?specHit/(specHit+diffuseHit):0;
    float viewZ=Distance(abs(Read(49,q).x));
    if(!viewZ)viewZ=Distance(abs(Read(32,q).z));
    if(!viewZ)viewZ=Distance(Read(30,q).r);
    float farHit=viewZ>0&&specHit>0?specHit/(specHit+viewZ):0;
    float bounce=specHit>0?saturate(.32+.20*incidence+.16*divergent+.18*travel+.14*farHit):0;
    mirror=max(mirror,Unit(25,q));
    mirror=saturate(mirror+(.22*bounce+.22*reflected)*mirror*(1-mirror));
    float reflection=mirror*max(max(refMotion,reflected),.68*bounce);
    float soft=max(Residual(58,q,y),Difference(59,60,q,scene,C));
    float refract=max(Residual(61,q,y),Difference(62,63,q,scene,C));
    float defocus=max(Residual(64,q,y),Difference(65,66,q,scene,C));
    float particle=max(Unit(26,q),Difference(39,55,q,scene,C));
    float fog=Difference(41,57,q,scene,C);
    float blend=max(Unit(27,q),Unit(37,q));
    blend=max(blend,max(Difference(40,56,q,scene,C),Difference(35,3,q,scene,C)));
    if(Has(52)){
        float3 opacity=LoadAt(52,q).rgb;
        if(Valid(opacity)&&Peak(opacity)<=1.001)blend=max(blend,saturate(Peak(opacity)));
    }
    else if(Flag(AD_LAYER_ALPHA)&&Has(51)){
        float4 layer=LoadAt(51,q);
        if(Valid(layer.rgb)&&OK(layer.w)&&layer.w>=0&&layer.w<=1)
            blend=max(blend,layer.w*smoothstep(.001,.08,Y(layer.rgb)));
    }
    float response=max(max(Unit(68,q),Unit(29,q)),max(Unit(36,q),Unit(28,q)));
    float reveal=max(Unit(11,q),Unit(33,q));
    float3 em=Read(12,q).rgb;
    float emit=Has(12)&&Valid(em)?smoothstep(.014,.68,Y(em)/(.035+y+Y(em))):0;
    float shadow=max(Unit(24,q),Has(22)?1-Unit(22,q):Has(21)?.55*(1-Unit(21,q)):0);
    // Only infer emissive risk with multiple cues. A bright diffuse wall
    // alone is insufficient and a dark metallic surface should stay metallic.
    float peak=C?Peak(scene)*ev/max(.00001,g.preExposure):0;
    float excess=D?smoothstep(1.45,4.7,log2((.015+radiance)/(.075+a))):0;
    float bright=Flag(AD_SCENE)?smoothstep(.64,4.8,peak):smoothstep(.81,1.04,peak);
    float hot=bright*max(excess,max(lighting,mirror*.80));
    float trans=max(max(particle,refract),max(blend,fog));
    float fleeting=max(max(emit,trans),max(response*.85,defocus*.64));
    s.reactive=max(max(fleeting,refMotion*mirror),max(response,reveal));
    s.guard=max(max(fleeting,soft*.68),max(reflection,hot));
    // No class inference on a blank guide. Real effect hints still protect it.
    float confidence=(D?.23:0)+(S?.17:0)+(N?.25:0)+(R?.35:0);
    confidence*=1-.78*s.edge;
    float body=(R?matte:.12)*(D?.60+.40*smoothstep(.0,.12,a):.70);
    float relief=(.33*body+.17*detail)*(1-.94*mirror)*(1-.94*soft);
    float protect=max(.85*soft,mirror);
    float legacy=1+confidence*(relief-.34*protect);
    float rich=smoothstep(.024,.125,.25*proxy+evidence*.076);
    float3 factors=float3(1,1+confidence*(.32*relief-.17*mirror),legacy);
    if(Flag(AD_TABLE))factors=lerp(factors,Table(legacy,rich),.76*saturate(confidence*1.45));
    // On CC, strong B on textured diffuse surfaces can move the block
    // average more than its fine contrast. Preserve the analytic tone and
    // effect guards. Unsupported regions keep the original B as well.
    if(Flag(AD_CC_TABLE) && D && R && legacy>1) {
        float calibrated=1+(kCCMatte.x-1)*saturate((legacy-1)/.18)
                          +(kCCMatte.y-kCCMatte.x)*saturate((legacy-1.18)/.22);
        factors.b=lerp(legacy,calibrated,matte*rich*saturate(confidence*1.45));
    }
    float surface=1-saturate(.74*lighting+.87*defocus+.85*trans+.48*shadow+.52*hot);
    float support=C&&D?lerp(.49,1.0,saturate(evidence*2.8+.38*detail)):1;
    // Resist treating a moving light or a smooth, untextured wall as grain.
    if(factors.z>1)factors.z=1+(factors.z-1)*surface*support;
    factors.y=lerp(1,factors.y,1-saturate(.88*lighting+.72*hot+.55*s.edge));
    float3 shine=Flag(AD_TABLE)?kHT[10]:float3(.95,.98,1);
    float3 glow=Flag(AD_TABLE)?kHT[11]:float3(.85,.96,1);
    float sh=max(hot,reflection*.80);
    float transient=saturate(max(fleeting,soft*.35));
    // Don't add structure to a smooth reflection merely because it is bright.
    shine.b=min(factors.b,shine.b);
    factors=lerp(factors,shine,sh);
    factors=lerp(factors,glow,transient);
    factors=lerp(1,factors,g.manualWeight);
    s.target=clamp(factors,float3(.69,.82,.66),float3(1,1.16,1.50));
    s.track=confidence>.08 && s.reactive<.98 && s.edge<.90 &&
        (!Has(5)||N) && (!Has(7)||D) && (!Has(3)||C) && !(Flag(AD_LINEAR)&&abs(depth)<1e-7);
    return s;
}

float3 History(Surface s,uint2 dst,float depth,float2 raw,out float weight,out float travel)
{
    weight=0;travel=0;
    if(!Flag(AD_REUSE)||!s.track||s.reactive>.93)return s.target;
    float2 size=float2(g.width,g.height);
    float2 xy=(dst+.5)/size,uv=xy+float2(g.jx,g.jy);
    float2 prevJ=float2(g.prevJx,g.prevJy);
    float2 prev=xy;
    if(!Flag(AD_CAMERA_ONLY)){
        if(!MotionOK(raw))return s.target;
        prev+=raw*float2(g.mvX,g.mvY);
        // Unjittered vectors describe the same subpixel surface in the
        // previous unjittered camera. Move it onto that frame's sample grid.
        prev+=float2(g.jx,g.jy)-prevJ;
    }
    float expected=s.z;
    float cameraFactor=1;
    if(Flag(AD_CAMERA)){
        float4 clip=mul(float4(2*uv.x-1,1-2*uv.y,depth,1),g.clip);
        bool valid=OK(clip.w)&&clip.w>1e-6&&OK(clip.z)&&clip.z>=0&&clip.z<=clip.w;
        float2 camera=clip.xy/max(clip.w,1e-6)*float2(.5,-.5)+.5-prevJ;
        if(Flag(AD_CAMERA_ONLY)){
            if(!valid)return s.target;
            prev=camera;cameraFactor=.54;
        }
        float error=length((camera-prev)*size);
        if(valid&&error<1.75)expected=LogDepth(clip.z/clip.w);
        else cameraFactor=lerp(1,.69,smoothstep(.5,8,error));
    }
    if(!OK(prev.x)||!OK(prev.y)||any(prev<0)||any(prev>=1))return s.target;
    travel=length((prev-xy)*size);
    if(travel>min(size.x,size.y)*.18)return s.target;
    float2 texel=prev*size-.5;
    int2 base=int2(floor(texel));
    float2 fr=frac(texel);
    float total=0;float3 sum=0;
    // Reject *before* interpolation. Missing taps reduce confidence instead
    // of redistributing full history onto a nearly disoccluded surface.
    [unroll]for(int i=0;i<4;++i){
        int2 off=int2(i&1,i>>1),p=base+off;
        if(all(p>=0)&&all(p<int2(g.width,g.height))){
            uint2 key=oldKeys.Load(int3(p,0));
            if(key.x!=0xffffffffu){
                float z=f16tof32(key.x&65535);
                float w=(off.x?fr.x:1-fr.x)*(off.y?fr.y:1-fr.y);
                float dz=abs(z-expected);
                float r=(key.x>>27)/31.;
                float a=((key.y>>20)&63)/63.;
                float y=(key.y>>26)*(16./63.)-11.;
                float2 oct=float2((key.x>>16)&63,(key.x>>22)&31)/float2(63,31)*2-1;
                float align=dot(UnOct(oct),s.n);
                w*=1-smoothstep(.016,.082,dz);
                w*=smoothstep(.76,.971,align);
                w*=1-smoothstep(.05,.23,abs(s.r-r));
                w*=1-smoothstep(.035,.17,abs(sqrt(s.a)-a));
                w*=1-smoothstep(.34,1.55,abs(s.light-y));
                float3 old=Decode(key.y);
                w*=1-smoothstep(.065,.27,abs(old.z-s.target.z));
                total+=w;sum+=w*old;
            }
        }
    }
    float speed=1-.69*smoothstep(1,32,travel);
    weight=g.temporal*saturate(total)*cameraFactor*speed*(1-s.reactive)*(1-s.edge)*(1-.70*s.guard);
    float3 limit=float3(.022,.034,.092);
    float3 delta=clamp(sum/max(1e-6,total)-s.target,-limit,limit);
    return s.target+delta*weight;
}

[numthreads(8,8,1)]
void CSMain(uint3 id:SV_DispatchThreadID)
{
    uint2 dst=id.xy;
    if(any(dst>=uint2(g.width,g.height)))return;
    uint2 size=uint2(g.rw,g.rh);
    uint2 q=min((2*dst+1)*size/(2*uint2(g.width,g.height)),size-1);
    float depth=Read(0,dst).x;
    float2 mv=FindMV(dst);
    Surface s=Estimate(dst,q,depth,mv);
    float accepted,motion;
    float3 control=History(s,dst,depth,mv,accepted,motion);
    if(!Valid(control)){control=1;s.track=false;accepted=0;}
    // Keep history and diagnostic factors in the original units.
    float k=Flag(AD_HALF_B)?.5:Flag(AD_DOUBLE_B)?2:1;
    maskOut[dst]=float4(control.xy,control.z*k,1);
    if(Flag(AD_STORE))newKeys[dst]=s.track?Key(s.z,s.n,s.r,s.a,s.light,control):uint2(0xffffffffu,0);
    if(Flag(AD_PROBE)){
        uint2 probeSize=uint2(AD_TAP_W,AD_TAP_H),dsize=uint2(g.width,g.height);
        uint2 t=dst*probeSize/dsize;
        if(all((2*t+1)*dsize/(2*probeSize)==dst))
            probe[t]=float4(accepted,motion,s.guard,abs(control.z-s.target.z));
    }
}
