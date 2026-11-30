#ifndef SD_STATIC_CONTACT
#define SD_STATIC_CONTACT
#include "SnowDeformation/StaticParams.hlsli"
#include "SnowDeformation/StaticSurface.hlsli"
cbuffer StaticStamps : register(b2)
{
    float4 StampControl;
    float4 StampPoints[96];
    float4 StampShapes[96];
    float4 StampRims[96];
    float4 StampCapsuleA[96]; // world centre, radius (zero for noncapsules)
    float4 StampCapsuleB[96]; // world centre, boot flag
    float4 StampMotion[96];   // rigid translation from previous gather, valid flag
};

// Point-sampled geometry with a local plane correction. Do not interpolate two floors.
bool SDContactPlane(Texture2D<float> depth, Texture2D<uint> classes,
    Texture2D<float4> planes, float2 xy, out float z, out float2 gradient, out uint kind)
{
    z=0; gradient=0; kind=SD_CAPTURE_EMPTY;
    uint2 dims;
    depth.GetDimensions(dims.x,dims.y);
    float2 local=xy-StaticEye.xy;
    float4 clip=mul(StaticCaptureToClip,float4(local,0,1));
    if(!all(isfinite(clip))||abs(clip.w)<1e-6) return false;
    float2 uv=float2(clip.x,-clip.y)/clip.w*0.5+0.5;
    if(any(uv<0)||any(uv>=1)) return false;
    int2 pixel=int2(uv*dims);
    StaticSurfaceSample s;
    if(!SDReadSurface(depth,classes,pixel,dims,StaticClipToCapture,s)||!SDCaptureSupportsSnow(s.kind)) return false;
    float4 plane=planes.Load(int3(pixel,0));
    if(plane.w<0.5) return false;
    gradient=plane.xy;
    z=s.position.z+dot(gradient,local-s.position.xy)+StaticEye.z;
    kind=s.kind;
    return isfinite(z);
}

bool SDContactCompatible(float3 a,float2 ga,float3 b,float2 gb)
{
    return SDPlaneResidual(a,b,ga)<=StaticTuning.x && SDPlaneResidual(b,a,gb)<=StaticTuning.x;
}
#endif
