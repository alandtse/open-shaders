#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
RWTexture2D<uint> Links : register(u0);
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint2 dims; CaptureDepth.GetDimensions(dims.x,dims.y);
    if(any(id.xy>=dims)) return;
    int2 p=int2(id.xy);
    Links[p]=0;
    float4 plane=SurfacePlane.Load(int3(p,0));
    StaticSurfaceSample centre;
    if(plane.w<0.5 || !SDReadSurface(CaptureDepth,CaptureClass,p,dims,StaticClipToCapture,centre) || !SDCaptureSupportsSnow(centre.kind)) return;
    uint links=0;
    [unroll] for(uint i=0;i<8;++i) {
        int2 q=p+SDStaticDirections[i];
        StaticSurfaceSample other;
        if(!SDReadSurface(CaptureDepth,CaptureClass,q,dims,StaticClipToCapture,other)||!SDCaptureSupportsSnow(other.kind)) continue;
        float4 neighbor=SurfacePlane.Load(int3(q,0));
        if(neighbor.w<0.5 || SDPlaneResidual(centre.position,other.position,plane.xy)>StaticTuning.x || SDPlaneResidual(other.position,centre.position,neighbor.xy)>StaticTuning.x) continue;
        links|=1u<<i;
        if(centre.kind==SD_CAPTURE_STATIC && other.kind==SD_CAPTURE_STATIC) links|=1u<<(i+8);
    }
    Links[p]=links;
}
