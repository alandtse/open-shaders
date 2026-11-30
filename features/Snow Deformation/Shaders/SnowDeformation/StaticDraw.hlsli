#ifndef SD_STATIC_DRAW
#define SD_STATIC_DRAW
#include "SnowDeformation/StaticParams.hlsli"
#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/PackedSnow.hlsli"
#include "SnowDeformation/StaticTile.hlsli"
Texture2D<float> StaticDepth : register(t5);
Texture2D<uint> StaticClass : register(t6);
Texture2D<float4> StaticPlane : register(t7);
Texture2D<float> StaticRaise : register(t8);
Texture2D<float2> StaticImpression : register(t9);
Texture2D<uint> StaticActivity : register(t10);
#if defined(SD_STATIC_HISTORY)
Texture2D<float> StaticPreviousRaise : register(t11);
Texture2D<float2> StaticPreviousImpression : register(t12);
Texture2D<uint> StaticPreviousActivity : register(t13);
Texture2D<float> StaticPreviousDepth : register(t14);
Texture2D<uint> StaticPreviousClass : register(t15);
Texture2D<float4> StaticPreviousPlane : register(t16);
#endif

float SDLookupRaiseFrom(Texture2D<float> raiseTexture, Texture2D<float> depthTexture, Texture2D<uint> classTexture, float4x4 projection, float4x4 inverseProjection, float3 p, uint2 dims, float2 gradient)
{
    float2 texel;
    if (!SDProjectPixel(p, projection, dims, texel)) return 0;
    int2 base=int2(floor(texel));
    float2 f=frac(texel);
    float sum=0, weight=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        int2 pixel=base+int2(x,y);
        StaticSurfaceSample s;
        if (!SDReadSurface(depthTexture,classTexture,pixel,dims,inverseProjection,s) || s.kind!=SD_CAPTURE_STATIC) continue;
        if (SDPlaneResidual(p,s.position,gradient)>StaticTuning.z) continue;
        float w=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        sum+=raiseTexture.Load(int3(pixel,0))*w;
        weight+=w;
    }
    return weight>1e-4?sum/weight:0;
}

float SDLookupRaise(float3 p, uint2 dims, float2 gradient)
{
    return SDLookupRaiseFrom(StaticRaise,StaticDepth,StaticClass,StaticCaptureToClip,StaticClipToCapture,p,dims,gradient);
}

float SDLookupImpressionFrom(Texture2D<float2> impression, Texture2D<uint> activity, float2 origin, float3 p, float2 gradient, float3 captureEye)
{
    uint2 dims;
    impression.GetDimensions(dims.x,dims.y);
    float2 xy=p.xy+captureEye.xy;
    float2 coord=(xy-origin)/StaticTuning.w-0.5;
    int2 base=int2(floor(coord));
    float2 f=frac(coord);
    float total=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        int2 pixel=base+int2(x,y);
        if(any(pixel<0)||any(pixel>=int2(dims))) continue;
        int2 worldPixel=int2(round(origin/StaticTuning.w))+pixel;
        int2 slot=worldPixel & (SD_STATIC_FIELD_SIZE-1);
        if(activity.Load(int3(slot/SD_STATIC_TILE_SIZE,0))==0) continue;
        float2 v=impression.Load(int3(slot,0));
        float2 sampleXY=origin+(float2(pixel)+0.5)*StaticTuning.w;
        if(abs(v.y-(p.z+captureEye.z+dot(gradient,sampleXY-xy)))>StaticTuning.z) continue;
        total+=v.x*(x?f.x:1-f.x)*(y?f.y:1-f.y);
    }
    return total;
}

float SDLookupImpression(float3 p, float2 gradient)
{
    return SDLookupImpressionFrom(StaticImpression,StaticActivity,StaticOrigin.xy,p,gradient,StaticEye.xyz);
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

#if defined(SD_STATIC_HISTORY)
// Static geometry is stationary: use the current undeformed absolute point,
// not the previous camera-relative POSITION2 (which uses another camera origin).
float SDStaticPreviousDisplace(float3 cameraRelative,float currentDisplacement)
{
    if(StaticSnapshotEye.w<0.5) return currentDisplacement;
    float3 current=cameraRelative+StaticDrawOffset.xyz;
    float3 p=current+(StaticEye.xyz-StaticPreviousEye.xyz);
    uint2 dims;
    StaticPreviousDepth.GetDimensions(dims.x,dims.y);
    float3 surface;
    float2 gradient;
    float edge,confidence;
    if(!SDMatchStaticSurface(StaticPreviousDepth,StaticPreviousClass,StaticPreviousPlane,p,dims,StaticPreviousCaptureToClip,StaticPreviousClipToCapture,StaticTuning.z,surface,gradient,edge,confidence)) return currentDisplacement;
    // Reject history on a different surface, even if its capture happened to overlap.
    uint2 currentDims;
    StaticDepth.GetDimensions(currentDims.x,currentDims.y);
    float3 currentSurface; float2 currentGradient; float currentEdge,currentConfidence;
    if(!SDMatchStaticSurface(StaticDepth,StaticClass,StaticPlane,current,currentDims,StaticCaptureToClip,StaticClipToCapture,StaticTuning.z,currentSurface,currentGradient,currentEdge,currentConfidence) ||
       abs(surface.z+StaticPreviousEye.z-currentSurface.z-StaticEye.z)>StaticTuning.z || length(gradient-currentGradient)>0.25) return currentDisplacement;
    float raise=SDLookupRaiseFrom(StaticPreviousRaise,StaticPreviousDepth,StaticPreviousClass,StaticPreviousCaptureToClip,StaticPreviousClipToCapture,p,dims,gradient);
    if(raise<=1e-3) return 0;
    float field=SDLookupImpressionFrom(StaticPreviousImpression,StaticPreviousActivity,StaticOrigin.zw,p,gradient,StaticPreviousEye.xyz);
    return max(raise+field,0)*SDTaper(edge,raise)*confidence;
}
#endif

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
