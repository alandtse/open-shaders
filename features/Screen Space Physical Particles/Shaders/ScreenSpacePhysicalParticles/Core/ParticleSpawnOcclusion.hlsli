#ifndef SSPP_SPAWN_OCCLUSION_INCLUDED
#define SSPP_SPAWN_OCCLUSION_INCLUDED

#include "ScreenSpacePhysicalParticles/Core/Collision/ParticleCollisionFrame.hlsli"
#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

Texture2D<float> SpawnSolidHeight : register(t4);
Texture2D<float> SpawnOverheadHeight : register(t5);
Texture2D<float> SpawnWaterHeight : register(t6);
SamplerState SpawnHeightSampler : register(s0);

bool SSPPSpawnIsExposed(float3 position, float radius)
{
	if (SolidHeightAvailable == 0u || SolidHeightHalfExtent <= 0.0f ||
		SolidHeightTexelSize <= 0.0f)
		return false;
	if (WaterHeightAvailable != 0u && WaterHeightHalfExtent > 0.0f) {
		float2 waterUV = (position.xy - WaterHeightCenter) / (2.0f * WaterHeightHalfExtent) * float2(1, -1) + 0.5f;
		if (all(waterUV >= 0) && all(waterUV < 1)) {
			uint2 waterDimensions;
			SpawnWaterHeight.GetDimensions(waterDimensions.x, waterDimensions.y);
			if (all(waterDimensions > 0u)) {
				float waterHeight = SpawnWaterHeight.Load(int3(uint2(waterUV * waterDimensions), 0));
				if (isfinite(waterHeight) && waterHeight > SSPP_MISSING_HEIGHT &&
					position.z - radius <= waterHeight + SSPP_HEIGHT_FIELD_CONTACT_EPSILON)
					return false;
			}
		}
	}
	uint2 dimensions;
	uint2 overheadDimensions;
	SpawnSolidHeight.GetDimensions(dimensions.x, dimensions.y);
	SpawnOverheadHeight.GetDimensions(overheadDimensions.x, overheadDimensions.y);
	if (any(dimensions < 2u) || any(dimensions != overheadDimensions))
		return false;
	float2 pixel = float2(
					   position.x - (SolidHeightCenter.x - SolidHeightHalfExtent),
					   (SolidHeightCenter.y + SolidHeightHalfExtent) - position.y) /
	                   SolidHeightTexelSize -
	               0.5f;
	int2 base = int2(floor(pixel));
	if (any(base < 0) || any(base + 1 >= int2(dimensions)))
		return false;

	float2 gatherUV = (float2(base) + 1.0f) / float2(dimensions);
	float4 heights = max(SpawnSolidHeight.GatherRed(SpawnHeightSampler, gatherUV),
		SpawnOverheadHeight.GatherRed(SpawnHeightSampler, gatherUV));
	float surfaceZ = max(SSPP_MISSING_HEIGHT, max(max(heights.x, heights.y), max(heights.z, heights.w)));
	return surfaceZ <= SSPP_MISSING_HEIGHT ||
	       position.z - radius > surfaceZ + SSPP_HEIGHT_FIELD_CONTACT_EPSILON;
}

#endif
