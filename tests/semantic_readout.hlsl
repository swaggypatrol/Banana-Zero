// Offline HT 310.9.16.0, 1024x576 only. Decode nine spatial regions of
// the lab allocator's scratch buffer. No reference to model weights.
ByteAddressBuffer Obs : register(t0);
StructuredBuffer<float> Head : register(t1);
RWStructuredBuffer<float> Tmp : register(u0);
RWTexture2D<float4> Mask : register(u1);
cbuffer Pass : register(b0) { uint phase; }
static const uint cols = 128, rows = 72, channels = 288, area = cols*rows*channels;
static const uint origin = 155648, unit = 1024*576;
static const uint masks = 3*area;

float Decode(uint address)
{
    uint bits = (Obs.Load(address & ~3u) >> ((address&3u)*8)) & 255u;
    // The exporter checks that the observed data obey this E4M3 hypothesis.
    return Head[8+864*8+bits];
}

float Signal(uint2 tile, uint channel)
{
    float sum = 0;
    if (channel < 128 || (channel >= 160 && channel < 224))
    {
        uint region = channel < 64 ? 0 : channel < 128 ? 32 : 48;
        uint lane = channel < 128 ? channel%64 : channel-160;
        uint size = region == 0 ? 2 : 1;
        for (uint y = 0; y < size; ++y)
        for (uint x = 0; x < size; ++x)
        {
            uint id = (tile.y*size+y)*cols*size+tile.x*size+x;
            for (uint r = 0; r < 8; ++r)
                sum += Decode(origin+region*unit+id*512+r*64+lane);
        }
        return sum/(8*size*size);
    }
    uint region = channel < 160 ? (channel < 144 ? 40 : 44) : 56+(channel-224)/16;
    uint size = channel < 160 ? 4 : 2;
    for (uint y = 0; y < size; ++y)
    for (uint x = 0; x < size; ++x)
    {
        uint id = (tile.y*size+y)*cols*size+tile.x*size+x;
        sum += Decode(origin+region*unit+id*16+channel%16);
    }
    return sum/(size*size);
}

groupshared float4 partial[64];
groupshared float partialPerson[64];

float Weight(int2 pos)
{
    uint2 uv = uint2(clamp(pos, int2(0,0), int2(cols-1,rows-1)));
    return Tmp[masks+uv.y*cols+uv.x];
}

[numthreads(8,8,1)]
void CSMain(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
    uint2 tile = group.xy;
    uint id = tile.y*cols+tile.x;
    uint index = id*channels;
    if (phase == 0)
    {
        for (uint c = lane; c < channels; c += 64)
            Tmp[index+c] = Signal(tile,c);
        return;
    }
    if (phase == 1)
    {
        for (uint c = lane; c < channels; c += 64)
        {
            float small = 0, large = 0;
            for (int dx = -4; dx <= 4; ++dx)
            {
                int xx = int(tile.x)+dx;
                if (xx < 0 || xx >= int(cols)) continue;
                float v = Tmp[(tile.y*cols+uint(xx))*channels+c];
                large += v;
                if (abs(dx) <= 1) small += v;
            }
            Tmp[area+index+c] = small/(1+min(tile.x,1u)+min(cols-1-tile.x,1u));
            Tmp[2*area+index+c] = large/(1+min(tile.x,4u)+min(cols-1-tile.x,4u));
        }
        return;
    }
    if (phase == 2)
    {
        float4 scores = 0;
        float person = 0;
        for (uint c = lane; c < channels; c += 64)
        {
            float3 context = float3(Tmp[index+c],0,0);
            for (int dy = -4; dy <= 4; ++dy)
            {
                int yy = int(tile.y)+dy;
                if (yy < 0 || yy >= int(rows)) continue;
                uint j = (uint(yy)*cols+tile.x)*channels+c;
                context.z += Tmp[2*area+j];
                if (abs(dy) <= 1) context.y += Tmp[area+j];
            }
            context.y /= 1+min(tile.y,1u)+min(rows-1-tile.y,1u);
            context.z /= 1+min(tile.y,4u)+min(rows-1-tile.y,4u);
            [unroll] for (uint m = 0; m < 3; ++m)
            {
                uint j = 8+(m*channels+c)*8;
                float val = clamp((context[m]-Head[j])*Head[j+1],-5,5);
                scores += val*float4(Head[j+2],Head[j+3],Head[j+4],Head[j+5]);
                person += val*Head[j+6];
            }
        }
        partial[lane] = scores;
        partialPerson[lane] = person;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint stride = 32; stride; stride >>= 1)
        {
            if (lane < stride)
            {
                partial[lane] += partial[lane+stride];
                partialPerson[lane] += partialPerson[lane+stride];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (lane == 0)
        {
            scores = partial[0]+float4(Head[0],Head[1],Head[2],Head[3]);
            person = partialPerson[0]+Head[4];
            float largest = max(person,max(max(scores.x,scores.y),max(scores.z,scores.w)));
            float4 p = exp(scores-largest);
            p /= dot(p,1.0.xxxx) + exp(person-largest);
            float gain = saturate((p.z+p.w-.45)/.40)*(.24*p.z+.18*p.w);
            Tmp[masks+id] = isfinite(gain) ? clamp(gain,0,.24) : 0;
        }
        return;
    }
    uint2 xy = tile*8+local.xy;
    float2 uv = (xy+.5)/8-.5;
    int2 a = int2(floor(uv));
    float2 t = frac(uv);
    float gain = lerp(lerp(Weight(a),Weight(a+int2(1,0)),t.x),
                      lerp(Weight(a+int2(0,1)),Weight(a+int2(1,1)),t.x),t.y);
    // The reference encodes round-to-nearest-even. Make this exact before
    // a typed FP16 UAV store, which can otherwise round toward zero.
    float strength = round(1024.0+gain*1024.0)/1024.0;
    Mask[xy] = float4(1,1,strength,1);
}
