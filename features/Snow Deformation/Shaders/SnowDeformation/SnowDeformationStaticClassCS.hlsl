#include "SnowDeformation/StaticSurface.hlsli"
Texture2D<float> AllDepth : register(t0);
#if defined(SD_CLASSIFIED_CAPTURE)
Texture2D<float4> Classified : register(t1);
RWTexture2D<uint> Validation : register(u1);
#else
Texture2D<float> StaticDepth : register(t1);
Texture2D<float> LandDepth : register(t2);
#endif
RWTexture2D<uint> Classes : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 dims;
    AllDepth.GetDimensions(dims.x, dims.y);
    if (any(id.xy >= dims)) return;
    float d = AllDepth.Load(int3(id.xy,0));
    #if defined(SD_CLASSIFIED_CAPTURE)
    float4 value=Classified.Load(int3(id.xy,0));
    if(d>=1.0) { if(value.w>=0.5) InterlockedOr(Validation[uint2(0,0)],1u); Classes[id.xy]=SD_CAPTURE_EMPTY; return; }
    if(value.w<0.5 || abs(value.z-d)>1e-6 || value.x<1 || value.x>3) {
        InterlockedOr(Validation[uint2(0,0)],1u);
        Classes[id.xy]=SD_CAPTURE_BLOCKER;
    } else Classes[id.xy]=(uint)value.x;
#else
    float s = StaticDepth.Load(int3(id.xy,0));
    float l = LandDepth.Load(int3(id.xy,0));
    Classes[id.xy] = d >= 1.0 ? SD_CAPTURE_EMPTY :
        abs(d-s) <= 1e-7 ? SD_CAPTURE_STATIC :
        abs(d-l) <= 1e-7 ? SD_CAPTURE_LANDSCAPE : SD_CAPTURE_BLOCKER;
#endif
}
