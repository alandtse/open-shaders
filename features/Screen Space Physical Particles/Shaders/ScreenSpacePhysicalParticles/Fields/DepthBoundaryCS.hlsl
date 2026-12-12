Texture2DArray<float> RadialDepth : register(t0);
Texture2D<float> GroundHeight : register(t1);
Texture2D<float> OverheadHeight : register(t2);
RWTexture3D<uint> Occupancy : register(u0);
cbuffer BoundaryConstants : register(b0)
{
	float3 Origin;
	float CellSize;
	uint Dimension;
	uint RadialDepthAvailable;
	uint HeightAvailable;
	uint GridHeight;
	float2 HeightCenter;
	float HeightHalfExtent;
	float HeightTexelSize;
	float3 RadialOrigin;
	float RadialRange;
};
#include "ScreenSpacePhysicalParticles/RadialCollision.hlsli"

#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"
groupshared float2 ColumnHeights[16];

float2 ReadHeights(float2 worldXY)
{
	if (HeightAvailable == 0 || HeightHalfExtent <= 0 || HeightTexelSize <= 0)
		return SSPP_MISSING_HEIGHT;
	float2 uv = (worldXY - HeightCenter) / (2.0f * HeightHalfExtent) * float2(1, -1) + 0.5f;
	if (any(uv < 0) || any(uv >= 1))
		return SSPP_MISSING_HEIGHT;
	uint width, height;
	GroundHeight.GetDimensions(width, height);
	uint2 pixel = min(uint2(uv * uint2(width, height)), uint2(width, height) - 1);
	return float2(GroundHeight.Load(int3(pixel, 0)), OverheadHeight.Load(int3(pixel, 0)));
}

bool NearSceneSurface(float3 center)
{
	if (RadialDepthAvailable == 0)
		return false;
	uint3 pixel;
	float3 surface;
	if (!RadialSurface(center, pixel, surface))
		return false;
	float3 delta = surface - center;
	return dot(delta, delta) <= 0.75f * CellSize * CellSize;
}

[numthreads(4, 4, 4)] void Main(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID) {
	float3 center = Origin + (float3(id) + 0.5f) * CellSize;
	uint column = local.y * 4 + local.x;
	if (local.z == 0)
		ColumnHeights[column] = ReadHeights(center.xy);
	GroupMemoryBarrierWithGroupSync();
	if (any(id >= uint3(Dimension, Dimension, GridHeight)))
		return;
	float2 heights = ColumnHeights[column];
	bool solid = any((heights > SSPP_MISSING_HEIGHT) & (abs(heights - center.z) <= CellSize * 0.501f));
	if (!solid)
		solid = NearSceneSurface(center);
	Occupancy[id] = solid ? 1u : 0u;
}
