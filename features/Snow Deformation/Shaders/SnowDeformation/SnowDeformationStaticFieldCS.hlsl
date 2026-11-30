#include "SnowDeformation/StaticParams.hlsli"
#include "SnowDeformation/StaticSurface.hlsli"
Texture2D<float> CaptureDepth : register(t0);
Texture2D<uint> CaptureClass : register(t1);
Texture2D<float4> SurfacePlane : register(t2);
Texture2D<float> Raise : register(t3);
Texture2D<float2> Previous : register(t4);
RWTexture2D<float2> Result : register(u0);
Texture2D<float4> Contacts : register(t5);
#include "SnowDeformation/StaticContact.hlsli"
#include "SnowDeformation/StaticTile.hlsli"
Texture2D<uint> PreviousActivity : register(t6);
StructuredBuffer<uint> TileList : register(t7);
RWTexture2D<uint> Activity : register(u1);
Texture2D<uint> Selection : register(t8);
#define SD_HIT_WORDS 12u
groupshared uint Hits[SD_HIT_WORDS];
[numthreads(8,8,1)]
void main(uint3 thread:SV_GroupThreadID,uint3 gid:SV_GroupID,uint index:SV_GroupIndex)
{
    uint entry = TileList[gid.x];
    int2 tile = SDStaticTileOrigin(StaticOrigin.xy, StaticTuning.w) + int2(entry % SD_STATIC_TILE_COUNT, entry / SD_STATIC_TILE_COUNT);
    int2 slot = SDStaticTileSlot(tile);
    uint2 block = uint2(gid.y % 4, gid.y / 4);
    int2 inTile = int2(block * 8 + thread.xy);
    int2 pixel = slot * SD_STATIC_TILE_SIZE + inTile;
    float2 world = (float2(tile * SD_STATIC_TILE_SIZE + inTile) + 0.5) * StaticTuning.w;
    if(index<SD_HIT_WORDS) Hits[index]=0;
    GroupMemoryBarrierWithGroupSync();
    float2 low=float2(tile * SD_STATIC_TILE_SIZE + int2(block * 8))*StaticTuning.w;
    float2 high=low+8*StaticTuning.w;
    for(uint i=index;i<(uint)StampControl.x;i+=64) {
        if((Selection.Load(int3(i,0,0)) & 2u) != 0 && SDContactOverlaps(Contacts,i,low,high)) InterlockedOr(Hits[i>>5],1u<<(i&31));
    }
    GroupMemoryBarrierWithGroupSync();
    Result[pixel]=0;
    float2 old=0;
    if (StaticSnapshotEye.w>0.5 && SDStaticTileInWindow(tile,SDStaticTileOrigin(StaticOrigin.zw,StaticTuning.w)) && PreviousActivity.Load(int3(slot,0))!=0)
        old=Previous.Load(int3(pixel,0));
    uint combined=0;
    [unroll] for(uint word=0;word<SD_HIT_WORDS;++word) combined|=Hits[word];
    if(abs(old.x)<0.001&&combined==0) return;
    float2 local=world-StaticEye.xy;
    uint2 dims;
    CaptureDepth.GetDimensions(dims.x,dims.y);
    float4 clip=mul(StaticCaptureToClip,float4(local,0,1));
    if(abs(clip.w)<1e-6) return;
    float2 uv=float2(clip.x,-clip.y)/clip.w*0.5+0.5;
    if(any(uv<0)||any(uv>=1)) return;
    int2 capturePixel=int2(uv*dims);
    StaticSurfaceSample s;
    if(!SDReadSurface(CaptureDepth,CaptureClass,capturePixel,dims,StaticClipToCapture,s)||s.kind!=SD_CAPTURE_STATIC) return;
    float4 plane=SurfacePlane.Load(int3(capturePixel,0));
    float raise=Raise.Load(int3(capturePixel,0));
    if(plane.w<0.5||raise<=1e-3) return;
    float z=s.position.z+dot(plane.xy,local-s.position.xy)+StaticEye.z;
    float height=0;
    if(abs(old.y-z)<=StaticTuning.z) height=old.x*StaticPlayer.w;
    float target=0;
    [unroll] for(uint word=0;word<SD_HIT_WORDS;++word) {
        uint hits=Hits[word];
        [loop] while(hits) {
            uint i=word*32+firstbitlow(hits); hits&=hits-1;
            float4 sweep=Contacts.Load(int3(i,3,0));
            [loop] for(uint pose=0;pose<=min((uint)sweep.z,SD_ROTATION_SAMPLES);++pose) {
                uint row=pose==0?0:SD_ROTATION_FIRST_ROW+(pose-1)*3;
                float4 p=Contacts.Load(int3(i,row,0)), shape=Contacts.Load(int3(i,row+1,0));
                float4 rimGradient=Contacts.Load(int3(i,row+2,0));
                // A stamp's supporting plane may be sloped, but may not tunnel onto another floor.
                if(abs(p.z+dot(rimGradient.yz,world-p.xy)-z)>StaticTuning.x) continue;
                float2 motion=pose==0?sweep.xy:float2(0,0);
                float2 d=world-p.xy;
                float along=dot(motion,motion)>1e-4?saturate(dot(d+motion,motion)/dot(motion,motion)):1.0;
                d+=motion*(1-along);
                float2 forward=shape.z>0?normalize(shape.xy):float2(1,0);
                float r=max(p.w,1e-3);
                float w=shape.z>0?shape.z:r;
                float distance=length(float2(dot(d,forward)/r,dot(d,float2(-forward.y,forward.x))/w))*r;
                float press=1-smoothstep(0.55*r,r,distance);
                float rimSpan=max(r*0.2,1e-3);
                float u=(distance-r)/(distance>=r?2*rimSpan:0.5*rimSpan);
                float bump=saturate(1-u*u);
                float profile=rimGradient.x*bump*bump-press*(raise+shape.w);
                if(abs(profile)>abs(target)) target=profile;
            }
        }
    }
    if(target<0) height=min(height,target);
    else if(height>=0) height=max(height,target);
    height=clamp(height,-raise,16.0);
    if (abs(height)<0.001) return;
    Result[pixel]=float2(height,z);
    InterlockedMax(Activity[slot],asuint(abs(height)));
}
