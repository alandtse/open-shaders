#include "SnowDeformation/StaticSurface.hlsli"
Texture2D<float> Raise : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
RWTexture2D<float4> Summary : register(u0);
#if defined(SD_RAW_SUMMARY)
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<float> PreviousRaw : register(t3);
#endif
groupshared float4 Values[64];
// One group per 16x16 tile; conservative min/max of the original samples.
[numthreads(8,8,1)]
void main(uint3 tid:SV_GroupThreadID,uint3 gid:SV_GroupID,uint index:SV_GroupIndex)
{
    uint2 dims; Raise.GetDimensions(dims.x,dims.y);
    float4 range=float4(1e20,0,1e20,1);
    [unroll] for(uint y=0;y<2;++y) [unroll] for(uint x=0;x<2;++x) {
        uint2 p=gid.xy*SD_STATIC_SUMMARY_TILE+tid.xy+uint2(x,y)*8;
        if(any(p>=dims)) continue;
        float h=Raise.Load(int3(p,0));
        #if defined(SD_RAW_SUMMARY)
        // Raw summary w is 1 only if every texel is unchanged; the final
        // summary instead uses w for geometric validity.
        bool unchanged=StaticPreviousEye.w>0.5 && h==PreviousRaw.Load(int3(p,0));
        range.x=min(range.x,h);
        range.y=max(range.y,h);
        range.w=min(range.w,unchanged?1.0:0.0);
#else
        float4 plane=SurfacePlane.Load(int3(p,0));
        bool valid=CaptureClass.Load(int3(p,0))==SD_CAPTURE_STATIC && plane.w>=0.5;
        range.x=min(range.x,h);
        range.y=max(range.y,h);
        range.z=min(range.z,valid?plane.z:0);
        range.w=min(range.w,valid?1.0:0.0);
#endif
    }
    Values[index]=range;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for(uint stride=32;stride>0;stride>>=1) {
        if(index<stride) {
            float4 a=Values[index],b=Values[index+stride];
            Values[index]=float4(min(a.x,b.x),max(a.y,b.y),min(a.z,b.z),min(a.w,b.w));
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if(index==0) Summary[gid.xy]=Values[0];
}
