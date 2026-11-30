#include "SnowDeformation/StaticContact.hlsli"
#include "SnowDeformation/StaticTile.hlsli"
Texture2D<uint> PreviousActivity : register(t0);
Texture2D<float4> Contacts : register(t1);
Texture2D<uint> Selection : register(t2);
RWStructuredBuffer<uint> TileList : register(u0);
RWByteAddressBuffer DispatchArgs : register(u1);

[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= SD_STATIC_TILE_COUNT)) return;
    int2 origin = SDStaticTileOrigin(StaticOrigin.xy, StaticTuning.w);
    int2 oldOrigin = SDStaticTileOrigin(StaticOrigin.zw, StaticTuning.w);
    int2 tile = origin + int2(id.xy);
    int2 slot = SDStaticTileSlot(tile);
    bool active = StaticSnapshotEye.w > 0.5 && SDStaticTileInWindow(tile, oldOrigin) && PreviousActivity.Load(int3(slot,0)) != 0;
    float tileSize = StaticTuning.w * SD_STATIC_TILE_SIZE;
    float2 low = float2(tile) * tileSize;
    float2 high = low + tileSize;
    [loop] for (uint i = 0; i < min((uint)StampControl.x, SD_MAX_CANDIDATES) && !active; ++i) {
        active = (Selection.Load(int3(i,0,0)) & 2u) != 0 && SDContactOverlaps(Contacts,i,low,high);
    }
    if (!active) return;
    uint index;
    DispatchArgs.InterlockedAdd(0, 1, index);
    TileList[index] = id.x + id.y * SD_STATIC_TILE_COUNT;
}
