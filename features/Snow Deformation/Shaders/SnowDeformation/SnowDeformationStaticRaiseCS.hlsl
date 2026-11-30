#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
#include "Common/SharedData.hlsli"
#if defined(SKYLIGHTING)
#define SKYLIGHTING_PROBE_REGISTER t4
#define SKYLIGHTING_COVERAGE_REGISTER t5
#define SKYLIGHTING_ZENITH_REGISTER t6
#include "Skylighting/Skylighting.hlsli"
#endif
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
Texture2D<float> SnowMap : register(t3);
Texture2D<float4> Classified : register(t7);
SamplerState LinearSampler : register(s0);
RWTexture2D<float> Raise : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 dims;
    CaptureDepth.GetDimensions(dims.x, dims.y);
    if (any(id.xy >= dims)) return;
    Raise[id.xy] = 0;
    StaticSurfaceSample s;
    if (!SDReadSurface(CaptureDepth,CaptureClass,int2(id.xy),dims,StaticClipToCapture,s) || s.kind != SD_CAPTURE_STATIC) return;
    float4 plane = SurfacePlane.Load(int3(id.xy,0));
    if (plane.w < 0.5) return;
    float3 p = s.position + StaticEye.xyz;
    float3 relative = p - StaticSnapshotEye.xyz;
    float normalZ = rsqrt(1 + dot(plane.xy,plane.xy));
    float2 fromPlayer=abs(p.xy-StaticPlayer.xy);
    float fade=1-saturate((max(fromPlayer.x,fromPlayer.y)-3072.0)/896.0);
    float inclination=smoothstep(SharedData::snowCoverSettings.minAngle,SharedData::snowCoverSettings.maxAngle,normalZ);
    if(fade<=0 || inclination<=0) return;
    float dist = length(relative);
    float2 uv = p.xy * SharedData::snowCoverSettings.mapScale + SharedData::snowCoverSettings.mapOffset;
    // Upper bound on rooftop contribution before the expensive sky probe.
    float rooftopMax=0;
    if(StaticDrawOffset.x>0.5) {
        float modelHeight=Classified.Load(int3(id.xy,0)).y;
        float height=max(SharedData::snowCoverSettings.RooftopHeight,1e-3);
        rooftopMax=SharedData::snowCoverSettings.RooftopSnow*smoothstep(0.5*height,height,modelHeight);
    }
    float environment = (p.z - SharedData::snowCoverSettings.SnowHeightOffset + (SnowMap.SampleLevel(LinearSampler,uv,0)-0.5)*SharedData::snowCoverSettings.mapZscale + SharedData::snowCoverSettings.SeasonalAltitude) / max(SharedData::snowCoverSettings.BlendSmoothness,1.0);
    float weatherStart = SharedData::snowCoverSettings.WeatherFadeStart;
    float weatherEnd = max(weatherStart+1,SharedData::snowCoverSettings.WeatherFadeEnd);
    float wobble = 1000*sin(p.z*0.001+cos(p.x*p.y*0.001));
    float weather = SharedData::snowCoverSettings.TimeSnowing;
    weather = clamp((1-smoothstep(weatherStart,max(weatherStart+1,weatherEnd+wobble),dist))*weather*weather*weather*max(500.0,SharedData::snowCoverSettings.SnowingDensity)/500.0*max(SharedData::snowCoverSettings.minAngle,normalZ),-1,1);
    float2 cellFraction = frac(p.xy/4096.0+64.0);
    int2 waterCell = (int2)round(relative.xy/4096.0+2.5-cellFraction);
    float waterHeight = -2147483648.0;
    if (all(waterCell>=0)&&all(waterCell<5)) waterHeight = SharedData::WaterData[waterCell.x+waterCell.y*5].w;
    float waterFade=smoothstep(-64.0,8.0,waterHeight-relative.z);
    float blend=max(SharedData::snowCoverSettings.BlendSmoothness,1.0);
    float objectStart = SharedData::snowCoverSettings.ObjectFadeStart;
    float objectFade=1-smoothstep(objectStart,max(objectStart+1,SharedData::snowCoverSettings.ObjectFadeEnd),dist)*SharedData::snowCoverSettings.ObjectFadeAmount;
    if(objectFade<=0 || saturate(max(environment+max(rooftopMax,0)/blend,weather))<=waterFade) return;
    float skyVisibility=1.0;
#if defined(SKYLIGHTING)
    if(StaticDrawOffset.w>0.5) {
        sh2 sky=Skylighting::Sample(relative,float3(0,0,1));
        skyVisibility=saturate(SphericalHarmonics::Unproject(sky,float3(0,0,1)));
    }
#endif
    float rooftopLift=rooftopMax*smoothstep(SharedData::snowCoverSettings.RooftopExposure,1.0,skyVisibility);
    float amount=max(saturate(max(environment+rooftopLift/blend,weather))-waterFade,0)*inclination*objectFade;
#if defined(SKYLIGHTING)
    if (StaticDrawOffset.w > 0.5) amount *= smoothstep(0,0.75,skyVisibility);
#endif
    float melt=0;
    [loop] for(uint i=0;i<min(SharedData::snowCoverSettings.FireMeltCount,8u);++i) {
        float4 fire=SharedData::snowCoverSettings.FireMeltSpheres[i];
        float r=fire.w*SharedData::snowCoverSettings.FireMeltRadiusScale;
        float3 d=p-fire.xyz;
        melt=max(melt,1-smoothstep(r*r*0.25,r*r,dot(d,d)));
    }
    amount *= 1-melt*SharedData::snowCoverSettings.FireMeltStrength;
    Raise[id.xy]=saturate(amount)*StaticPlayer.z*fade;
}
