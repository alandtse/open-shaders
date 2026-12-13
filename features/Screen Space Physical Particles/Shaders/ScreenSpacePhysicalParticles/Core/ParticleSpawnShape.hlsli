#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_SPAWN_SHAPE_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_SPAWN_SHAPE_INCLUDED

#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

float3 SSPPBuildSpawnPosition(
	SSPPBurstRequest request,
	uint particleOrdinal,
	uint generation,
	float3 boundsMinimum,
	float3 boundsMaximum)
{
	if (request.SpawnShape != SSPP_EMITTER_SHAPE_BOX &&
		request.SpawnShape != SSPP_EMITTER_SHAPE_VIEW_SECTOR)
		return request.Origin;
	float3 sample = float3(
		SSPPRandom01(request.Seed, particleOrdinal, generation, 16u),
		SSPPRandom01(request.Seed, particleOrdinal, generation, 17u),
		SSPPRandom01(request.Seed, particleOrdinal, generation, 18u));
	if (request.SpawnShape == SSPP_EMITTER_SHAPE_BOX)
		return lerp(boundsMinimum, boundsMaximum, sample);

	float angle = Math::TAU * sample.y;
	float sine;
	float cosine;
	sincos(angle, sine, cosine);
	// Region weights must match ViewSectorVolumeFraction, which sizes the emission rate.
	float4 sector = request.ShapeParameters;
	float halfAngle = clamp(sector.y, 0.0f, Math::PI);
	float innerMass = saturate(sector.z) * saturate(sector.z);
	float sectorMass = (1.0f - innerMass) * halfAngle / Math::PI;
	float backgroundMass = (1.0f - innerMass - sectorMass) * saturate(sector.w);
	float pick = SSPPRandom01(request.Seed, particleOrdinal, generation, 19u) *
	             (innerMass + sectorMass + backgroundMass);
	float radius = sqrt(pick < innerMass ? innerMass * sample.x : lerp(innerMass, 1.0f, sample.x));
	if (pick >= innerMass) {
		angle = pick < innerMass + sectorMass ?
		            sector.x + halfAngle * (2.0f * sample.y - 1.0f) :
		            sector.x + halfAngle + (Math::TAU - 2.0f * halfAngle) * sample.y;
		sincos(angle, sine, cosine);
	}
	float2 halfExtent = (boundsMaximum.xy - boundsMinimum.xy) * 0.5f;
	return float3((boundsMinimum.xy + boundsMaximum.xy) * 0.5f + halfExtent * radius * float2(cosine, sine),
		lerp(boundsMinimum.z, boundsMaximum.z, sample.z));
}

float3 SSPPBuildSpawnPosition(
	SSPPBurstRequest request,
	uint particleOrdinal,
	uint generation)
{
	return SSPPBuildSpawnPosition(request, particleOrdinal, generation,
		min(request.SpawnBoundsMin, request.SpawnBoundsMax),
		max(request.SpawnBoundsMin, request.SpawnBoundsMax));
}

#endif
