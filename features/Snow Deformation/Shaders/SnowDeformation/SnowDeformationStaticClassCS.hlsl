#include "SnowDeformation/StaticSurface.hlsli"
Texture2D<float> AllDepth : register(t0);
Texture2D<float> StaticDepth : register(t1);
Texture2D<float> LandDepth : register(t2);
RWTexture2D<uint> Classes : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 dims;
    AllDepth.GetDimensions(dims.x, dims.y);
    if (any(id.xy >= dims)) return;
    float d = AllDepth.Load(int3(id.xy,0));
    float s = StaticDepth.Load(int3(id.xy,0));
    float l = LandDepth.Load(int3(id.xy,0));
    Classes[id.xy] = d >= 1.0 ? SD_CAPTURE_EMPTY :
        abs(d-s) <= 1e-7 ? SD_CAPTURE_STATIC :
        abs(d-l) <= 1e-7 ? SD_CAPTURE_LANDSCAPE : SD_CAPTURE_BLOCKER;
}
