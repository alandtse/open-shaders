#ifndef SD_STATIC_DRAW
#define SD_STATIC_DRAW
#include "SnowDeformation/StaticParams.hlsli"
#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/PackedSnow.hlsli"
Texture2D<float> StaticDepth : register(t5);
Texture2D<uint> StaticClass : register(t6);
Texture2D<float4> StaticPlane : register(t7);
Texture2D<float> StaticRaise : register(t8);
Texture2D<float2> StaticImpression : register(t9);

float SDLookupRaise(float3 p, uint2 dims, float2 gradient)
{
    float2 texel;
    if (!SDProjectPixel(p, StaticCaptureToClip, dims, texel)) return 0;
    int2 base=int2(floor(texel));
    float2 f=frac(texel);
    float sum=0, weight=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        int2 pixel=base+int2(x,y);
        StaticSurfaceSample s;
        if (!SDReadSurface(StaticDepth,StaticClass,pixel,dims,StaticClipToCapture,s) || s.kind!=SD_CAPTURE_STATIC) continue;
        if (SDPlaneResidual(p,s.position,gradient)>StaticTuning.z) continue;
        float w=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        sum+=StaticRaise.Load(int3(pixel,0))*w;
        weight+=w;
    }
    return weight>1e-4?sum/weight:0;
}

float SDLookupImpression(float3 p, float2 gradient)
{
    uint2 dims;
    StaticImpression.GetDimensions(dims.x,dims.y);
    float2 xy=p.xy+StaticEye.xy;
    float2 coord=(xy-StaticOrigin.xy)/StaticTuning.w-0.5;
    int2 base=int2(floor(coord));
    float2 f=frac(coord);
    float total=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        int2 pixel=base+int2(x,y);
        if(any(pixel<0)||any(pixel>=int2(dims))) continue;
        float2 v=StaticImpression.Load(int3(pixel,0));
        float2 sampleXY=StaticOrigin.xy+(float2(pixel)+0.5)*StaticTuning.w;
        if(abs(v.y-(p.z+StaticEye.z+dot(gradient,sampleXY-xy)))>StaticTuning.z) continue;
        total+=v.x*(x?f.x:1-f.x)*(y?f.y:1-f.y);
    }
    return total;
}

float SDStaticDisplace(float3 cameraRelative, out float penetration)
{
    penetration=0;
    if(StaticEye.w<0.5) return 0;
    float3 p=cameraRelative+StaticDrawOffset.xyz;
    uint2 dims;
    StaticDepth.GetDimensions(dims.x,dims.y);
    float3 surface;
    float2 gradient;
    float edge,confidence;
    if(!SDMatchStaticSurface(StaticDepth,StaticClass,StaticPlane,p,dims,StaticCaptureToClip,StaticClipToCapture,StaticTuning.z,surface,gradient,edge,confidence)) return 0;
    float raise=SDLookupRaise(p,dims,gradient);
    if(raise<=1e-3) return 0;
    float taper=SDTaper(edge,raise)*confidence;
    float remaining=max(raise+SDLookupImpression(p,gradient),0);
    penetration=PackedSnow::BlanketPenetration(raise,remaining)*taper;
    return remaining*taper;
}

float SDLimitLandscape(float3 cameraRelative,float displacement)
{
    if(StaticEye.w<0.5 || displacement<=0) return displacement;
    float3 p=cameraRelative+StaticDrawOffset.xyz;
    uint2 dims;
    StaticDepth.GetDimensions(dims.x,dims.y);
    float2 texel;
    if(!SDProjectPixel(p,StaticCaptureToClip,dims,texel)) return displacement;
    StaticSurfaceSample s;
    if(!SDReadSurface(StaticDepth,StaticClass,int2(round(texel)),dims,StaticClipToCapture,s)||s.kind==SD_CAPTURE_LANDSCAPE) return displacement;
    float4 plane=StaticPlane.Load(int3(int2(round(texel)),0));
    float gap=s.position.z+dot(plane.xy,p.xy-s.position.xy)-p.z;
    return gap>=-StaticTuning.z?min(displacement,max(gap-StaticTuning.z,0)):displacement;
}
#endif
