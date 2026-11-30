#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> Previous : register(t2);
RWTexture2D<float4> Result : register(u0);
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint2 dims;
    CaptureDepth.GetDimensions(dims.x,dims.y);
    if(any(id.xy>=dims)) return;
    int2 pixel=int2(id.xy);
    float4 plane=Previous.Load(int3(pixel,0));
    Result[pixel]=plane;
    if(plane.w<0.5||plane.z<=0) return;
    StaticSurfaceSample centre;
    if(!SDReadSurface(CaptureDepth,CaptureClass,pixel,dims,StaticClipToCapture,centre)) return;
    float2 dx=mul(StaticClipToCapture,float4(2.0/dims.x,0,0,0)).xy;
    float2 dy=mul(StaticClipToCapture,float4(0,-2.0/dims.y,0,0)).xy;
    float stepSize=min(SDSurfaceDistance(dx,plane.xy),SDSurfaceDistance(dy,plane.xy));
    // Chebyshev lower estimate: diagonal steps cost the minimum axial step.
    // Growing from a one-step seed also bounds the uncertified search radius.
    float nearest=min(128.0,plane.z+stepSize);
    static const int2 dirs[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(1,1),int2(1,-1),int2(-1,1),int2(-1,-1)};
    [unroll] for(uint i=0;i<8;++i) {
        int2 q=pixel+dirs[i];
        StaticSurfaceSample neighbor;
        if(!SDReadSurface(CaptureDepth,CaptureClass,q,dims,StaticClipToCapture,neighbor)||!SDCaptureSupportsSnow(neighbor.kind)) { nearest=0; break; }
        float4 other=Previous.Load(int3(q,0));
        if(other.w<0.5 || SDPlaneResidual(centre.position,neighbor.position,plane.xy)>StaticTuning.x || SDPlaneResidual(neighbor.position,centre.position,other.xy)>StaticTuning.x) { nearest=0; break; }
        float otherStep=min(SDSurfaceDistance(dx,other.xy),SDSurfaceDistance(dy,other.xy));
        nearest=min(nearest,other.z+min(stepSize,otherStep));
    }
    Result[pixel]=float4(plane.xy,nearest,plane.w);
}
