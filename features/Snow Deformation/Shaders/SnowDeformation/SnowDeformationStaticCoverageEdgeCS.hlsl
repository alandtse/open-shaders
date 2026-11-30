#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
Texture2D<float> RawRaise : register(t3);
RWTexture2D<float> Raise : register(u0);

// Lower envelope of rounded transitions. A gentle existing coverage gradient
// is left unchanged; never extend accumulation outside the original mask.
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint2 dims; RawRaise.GetDimensions(dims.x,dims.y);
    if(any(id.xy>=dims)) return;
    int2 pixel=int2(id.xy);
    float raw=RawRaise.Load(int3(pixel,0));
    Raise[pixel]=raw;
    if(raw<=1e-3) return;
    StaticSurfaceSample centre;
    if(!SDReadSurface(CaptureDepth,CaptureClass,pixel,dims,StaticClipToCapture,centre) || centre.kind!=SD_CAPTURE_STATIC) return;
    float4 plane=SurfacePlane.Load(int3(pixel,0));
    if(plane.w<0.5) return;
    float result=raw;
    static const int2 dirs[8]={int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};
    [loop] for(uint j=0;j<8;++j) {
        // Probe the complete contiguous ray at native resolution. Stop at a
        // true geometric boundary, a different surface kind, or the taper radius.
        // Sampling is bounded to 32 native texels and 96 world units.
        StaticSurfaceSample previous=centre;
        float2 previousGradient=plane.xy;
        float distance=0;
        [loop] for(int k=1;k<=32;++k) {
            int2 q=pixel+dirs[j]*k;
            StaticSurfaceSample s;
            if(!SDReadSurface(CaptureDepth,CaptureClass,q,dims,StaticClipToCapture,s) || s.kind!=SD_CAPTURE_STATIC) break;
            float4 other=SurfacePlane.Load(int3(q,0));
            if(other.w<0.5 || SDPlaneResidual(previous.position,s.position,previousGradient)>StaticTuning.x || SDPlaneResidual(s.position,previous.position,other.xy)>StaticTuning.x) break;
            distance+=length(s.position-previous.position);
            if(distance>=1.5*raw) break;
            float low=RawRaise.Load(int3(q,0));
            float delta=max(raw-low,0);
            if(delta>1e-3 && distance<1.5*delta)
                result=min(result,low+delta*SDTaper(distance,delta));
            previous=s;
            previousGradient=other.xy;
        }
    }
    Raise[pixel]=result;
}
