#include "SnowDeformation/StaticSurface.hlsli"
#include "SnowDeformation/StaticParams.hlsli"
Texture2D<uint> Links : register(t0);
Texture2D<float4> Previous : register(t2);
RWTexture2D<float4> Result : register(u0);

// Four exact Jacobi steps per dispatch. The four-texel halo ensures that
// the central 8x8 result never depends on another group's writes.
groupshared float DistA[256];
groupshared float DistB[256];
groupshared float Step[256];
groupshared uint Mask[256];
[numthreads(8,8,1)]
void main(uint3 thread:SV_GroupThreadID,uint3 gid:SV_GroupID,uint index:SV_GroupIndex)
{
    uint2 dims; Previous.GetDimensions(dims.x,dims.y);
    int2 origin=int2(gid.xy*8)-4;
    float2 dx=mul(StaticClipToCapture,float4(2.0/dims.x,0,0,0)).xy;
    float2 dy=mul(StaticClipToCapture,float4(0,-2.0/dims.y,0,0)).xy;
    [unroll] for(uint n=0;n<4;++n) {
        uint j=index+n*64;
        int2 p=origin+int2(j%16,j/16);
        float4 plane=0;
        uint mask=0;
        if(all(p>=0)&&all(p<int2(dims))) {
            plane=Previous.Load(int3(p,0));
            mask=Links.Load(int3(p,0))&255u;
        }
        DistA[j]=plane.w>=0.5?plane.z:0;
        Step[j]=min(SDSurfaceDistance(dx,plane.xy),SDSurfaceDistance(dy,plane.xy));
        Mask[j]=mask;
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for(uint iteration=0;iteration<4;++iteration) {
        [unroll] for(uint n=0;n<4;++n) {
            uint j=index+n*64;
            int2 xy=int2(j%16,j/16);
            int margin=int(iteration)+1;
            if(any(xy<margin)||any(xy>=16-margin)) continue;
            float old=(iteration&1)?DistB[j]:DistA[j];
            float distance=0;
            if(old>0 && Mask[j]==255u) {
                distance=min(128.0,old+Step[j]);
                [unroll] for(uint i=0;i<8;++i) {
                    int k=int(j)+SDStaticDirections[i].x+16*SDStaticDirections[i].y;
                    float other=(iteration&1)?DistB[k]:DistA[k];
                    distance=min(distance,other+min(Step[j],Step[k]));
                }
            }
            if(iteration&1) DistA[j]=distance; else DistB[j]=distance;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    uint2 pixel=gid.xy*8+thread.xy;
    if(any(pixel>=dims)) return;
    float4 plane=Previous.Load(int3(pixel,0));
    plane.z=DistA[(thread.y+4)*16+thread.x+4];
    Result[pixel]=plane;
}
