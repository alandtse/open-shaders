#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
Texture2D<float> RawRaise : register(t3);
Texture2D<uint> Links : register(t4);
Texture2D<float4> RawSummary : register(t5);
Texture2D<float> PreviousRaise : register(t6);
RWTexture2D<float> Raise : register(u0);

[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint2 dims; RawRaise.GetDimensions(dims.x,dims.y);
    if(any(id.xy>=dims)) return;
    int2 pixel=int2(id.xy);
    float raw=RawRaise.Load(int3(pixel,0));
    Raise[pixel]=raw;
    if(raw<=1e-3 || CaptureClass.Load(int3(pixel,0))!=SD_CAPTURE_STATIC || SurfacePlane.Load(int3(pixel,0)).w<0.5) return;
    // Orthographic capture: minimum horizontal step is a lower bound on
    // every contiguous ray's 3D step. Use the original path on non-affine projections.
    float4 dx=mul(StaticClipToCapture,float4(2.0/dims.x,0,0,0));
    float4 dy=mul(StaticClipToCapture,float4(0,-2.0/dims.y,0,0));
    float4 dz=mul(StaticClipToCapture,float4(0,0,1,0));
    float4 origin=mul(StaticClipToCapture,float4(0,0,0,1));
    bool affine=dx.w==0 && dy.w==0 && dz.w==0 && abs(origin.w)>1e-6 && length(dz.xy)<1e-5;
    float minStep=0;
    if(affine) {
        minStep=max(min(min(length(dx.xy),length(dy.xy)),min(length(dx.xy+dy.xy),length(dx.xy-dy.xy)))-length(dz.xy),0)/abs(origin.w);
    }
    // The old result depends only on raw raise and geometry within this
    // conservative neighborhood. Tile equality is exact, not a range heuristic.
    int radius=minStep>1e-4?min(32,(int)ceil(1.5*raw/minStep)):32;
    int2 lo=max(pixel-radius,0)/SD_STATIC_SUMMARY_TILE;
    int2 hi=min(pixel+radius,int2(dims)-1)/SD_STATIC_SUMMARY_TILE;
    float low=raw;
    bool unchanged=StaticPreviousEye.w>0.5;
    [loop] for(int y=lo.y;y<=hi.y;++y) [loop] for(int x=lo.x;x<=hi.x;++x) {
        float4 tile=RawSummary.Load(int3(x,y,0));
        low=min(low,tile.x);
        unchanged=unchanged && tile.w>0.5;
    }
    if(unchanged) { Raise[pixel]=PreviousRaise.Load(int3(pixel,0)); return; }
    // No neighbor in the entire search region can produce a taper.
    if(minStep>1e-4 && 1.5*max(raw-low,0)<=minStep*0.999) return;
    float result=raw;
    float centreDepth=CaptureDepth.Load(int3(pixel,0));
    [loop] for(uint j=0;j<8;++j) {
        int2 p=pixel;
        float previousDepth=centreDepth;
        float distance=0;
        float3 xyStep=(dx.xyz*SDStaticDirections[j].x+dy.xyz*SDStaticDirections[j].y);
        [loop] for(int k=1;k<=32;++k) {
            if((Links.Load(int3(p,0))&(1u<<(j+8)))==0) break;
            int2 q=p+SDStaticDirections[j];
            float depth=CaptureDepth.Load(int3(q,0));
            if(affine) distance+=length(xyStep+dz.xyz*(depth-previousDepth))/abs(origin.w);
            else {
                StaticSurfaceSample a,b;
                if(!SDReadSurface(CaptureDepth,CaptureClass,p,dims,StaticClipToCapture,a)||!SDReadSurface(CaptureDepth,CaptureClass,q,dims,StaticClipToCapture,b)) break;
                distance+=length(b.position-a.position);
            }
            if(distance>=1.5*raw) break;
            float low=RawRaise.Load(int3(q,0));
            float delta=max(raw-low,0);
            if(delta>1e-3 && distance<1.5*delta) result=min(result,low+delta*SDTaper(distance,delta));
            p=q;
            previousDepth=depth;
        }
    }
    Raise[pixel]=result;
}
