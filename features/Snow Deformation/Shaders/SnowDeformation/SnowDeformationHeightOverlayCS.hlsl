#include "SnowDeformation/Common.hlsli"

cbuffer HeightOverlayParams : register(b1)
{
	float2 OverlayCenter;
	float OverlayHalfExtent;
	float OverlayTexelSize;
	float2 FineOrigin;
	uint OverlayDimension;
	float MissingHeight;
};

Texture2D<float> BaseHeight : register(t8);
Texture2D<float> TerrainHeight : register(t9);
RWTexture2D<float> SolidHeight : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.x >= OverlayDimension || dispatchID.y >= OverlayDimension)
		return;
	float baseHeight = BaseHeight.Load(int3(dispatchID.xy, 0));
	float terrainZ = TerrainHeight.Load(int3(dispatchID.xy, 0));
	if (!isfinite(baseHeight) || baseHeight <= MissingHeight ||
		!isfinite(terrainZ) || terrainZ <= MissingHeight)
		return;

	float2 worldXY = float2(
		(OverlayCenter.x - OverlayHalfExtent) + ((float)dispatchID.x + 0.5f) * OverlayTexelSize,
		(OverlayCenter.y + OverlayHalfExtent) - ((float)dispatchID.y + 0.5f) * OverlayTexelSize);
	float2 windowPosition = worldXY - FineOrigin;
	float displacedTerrainZ = terrainZ + SampleDisplacement(windowPosition);
	bool onTerrain = abs(baseHeight - terrainZ) <= 0.5f;
	SolidHeight[dispatchID.xy] = onTerrain ? displacedTerrainZ : max(baseHeight, displacedTerrainZ);
}
