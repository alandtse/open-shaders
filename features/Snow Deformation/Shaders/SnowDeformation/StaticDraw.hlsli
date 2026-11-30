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

struct SDStaticDrawSample
{
    float3 surface;
    float2 gradient;
    float edge;
    float confidence;
    float raise;
};

// Reuse the four reconstructed depth taps for both matching and filtered
// blanket thickness. Preserve the two original filters: matching uses each
// tap's own plane; raise uses the blended gradient and static class only.
bool SDReadDrawSample(Texture2D<float> depthTexture,Texture2D<uint> classTexture,
    Texture2D<float4> planeTexture,Texture2D<float> raiseTexture,
    float4x4 projection,float4x4 inverseProjection,float3 p,out SDStaticDrawSample drawSample)
{
    drawSample=(SDStaticDrawSample)0;
    uint2 dims; depthTexture.GetDimensions(dims.x,dims.y);
    float2 texel;
    if(!SDProjectPixel(p,projection,dims,texel)) return false;
    int2 base=int2(floor(texel));
    float2 f=frac(texel);
    float3 positions[4];
    float weights[4];
    uint staticTaps=0;
    float staticWeight=0,height=0;
    [unroll] for(uint i=0;i<4;++i) {
        int2 offset=int2(i&1u,i>>1u);
        int2 pixel=base+offset;
        float w=(offset.x?f.x:1-f.x)*(offset.y?f.y:1-f.y);
        weights[i]=w;
        positions[i]=0;
        StaticSurfaceSample s;
        if(!SDReadSurface(depthTexture,classTexture,pixel,dims,inverseProjection,s)||!SDCaptureSupportsSnow(s.kind)) continue;
        positions[i]=s.position;
        if(s.kind==SD_CAPTURE_STATIC) staticTaps|=1u<<i;
        float4 plane=planeTexture.Load(int3(pixel,0));
        float h=s.position.z+dot(plane.xy,p.xy-s.position.xy);
        if(plane.w<0.5||abs(h-p.z)>StaticTuning.z) continue;
        drawSample.confidence+=w;
        staticWeight+=s.kind==SD_CAPTURE_STATIC?w:0;
        height+=w*h;
        drawSample.gradient+=w*plane.xy;
        drawSample.edge+=w*plane.z;
    }
    if(drawSample.confidence<0.5||staticWeight<=1e-4) return false;
    drawSample.surface=float3(p.xy,height/drawSample.confidence);
    drawSample.gradient/=drawSample.confidence;
    drawSample.edge/=drawSample.confidence;
    drawSample.confidence=smoothstep(0.5,1.0,drawSample.confidence);
    if(drawSample.confidence<=0) return false;
    float weight=0;
    [unroll] for(uint j=0;j<4;++j) {
        if((staticTaps&(1u<<j))==0 || SDPlaneResidual(p,positions[j],drawSample.gradient)>StaticTuning.z) continue;
        float w=weights[j];
        drawSample.raise+=raiseTexture.Load(int3(base+int2(j&1u,j>>1u),0))*w;
        weight+=w;
    }
    drawSample.raise=weight>1e-4?drawSample.raise/weight:0;
    return true;
}

float SDLookupImpressionFrom(Texture2D<float2> impression, Texture2D<uint> activity, float2 origin, float3 p, float2 gradient, float3 captureEye)
{
    uint2 dims;
    impression.GetDimensions(dims.x,dims.y);
    float2 xy=p.xy+captureEye.xy;
    float2 coord=(xy-origin)/StaticTuning.w-0.5;
    if(any(coord<=-1)||any(coord>=float2(dims))) return 0;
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

float SDStaticDisplace(float3 cameraRelative,out float penetration,out SDStaticDrawSample drawSample,out bool matched)
{
    penetration=0;
    drawSample=(SDStaticDrawSample)0;
    matched=false;
    if(StaticEye.w<0.5) return 0;
    float3 p=cameraRelative+StaticDrawOffset.xyz;
    matched=SDReadDrawSample(StaticDepth,StaticClass,StaticPlane,StaticRaise,StaticCaptureToClip,StaticClipToCapture,p,drawSample);
    if(!matched||drawSample.raise<=1e-3) return 0;
    float taper=SDTaper(drawSample.edge,drawSample.raise)*drawSample.confidence;
    float remaining=max(drawSample.raise+SDLookupImpression(p,drawSample.gradient),0);
    penetration=PackedSnow::BlanketPenetration(drawSample.raise,remaining)*taper;
    return remaining*taper;
}

#if defined(SD_STATIC_HISTORY)
// Static geometry is stationary: use the current undeformed absolute point,
// not the previous camera-relative POSITION2 (which uses another camera origin).
float SDStaticPreviousDisplace(float3 cameraRelative,float currentDisplacement,SDStaticDrawSample currentSample,bool matched)
{
    if(StaticSnapshotEye.w<0.5||!matched) return currentDisplacement;
    float3 current=cameraRelative+StaticDrawOffset.xyz;
    float3 p=current+(StaticEye.xyz-StaticPreviousEye.xyz);
    SDStaticDrawSample previousSample;
    if(StaticPreviousEye.w>0.5) {
        // Same capture AND same published raise: only the impression field
        // differs. Reuse the entire current geometry/coverage drawSample.
        previousSample=currentSample;
    } else if(!SDReadDrawSample(StaticPreviousDepth,StaticPreviousClass,StaticPreviousPlane,StaticPreviousRaise,StaticPreviousCaptureToClip,StaticPreviousClipToCapture,p,previousSample) ||
        abs(previousSample.surface.z+StaticPreviousEye.z-currentSample.surface.z-StaticEye.z)>StaticTuning.z || length(previousSample.gradient-currentSample.gradient)>0.25) return currentDisplacement;
    if(previousSample.raise<=1e-3) return 0;
    float field=SDLookupImpressionFrom(StaticPreviousImpression,StaticPreviousActivity,StaticOrigin.zw,p,previousSample.gradient,StaticPreviousEye.xyz);
    return max(previousSample.raise+field,0)*SDTaper(previousSample.edge,previousSample.raise)*previousSample.confidence;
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
