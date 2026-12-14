#ifndef PHYSICAL_BLOOD_COMMON_HLSLI
#define PHYSICAL_BLOOD_COMMON_HLSLI

#include "Common/Math.hlsli"

static const uint PhysicalBloodRoundAtlasIndex = 19u;

struct PhysicalBloodOwnedSplat
{
	float3 Position;
	float SpawnTime;

	float3 Tangent;
	float Radius;

	float3 Bitangent;
	float LongitudinalExtent;

	float Opacity;
	// The sign bit marks protected deposition; magnitude is the cumulative rain clock.
	float RainAgeAtSpawn;
	float Variation;
	uint Serial;
};

bool PhysicalBloodRainExposed(PhysicalBloodOwnedSplat splat)
{
	return (asuint(splat.RainAgeAtSpawn) & 0x80000000u) == 0u;
}

// currentTime is ordinary time; rainAge is monotone cumulative extra rain seconds.
float PhysicalBloodRainAge(PhysicalBloodOwnedSplat splat, float currentTime, float rainAge)
{
	return max(currentTime - splat.SpawnTime, 0.0f) +
	       max(rainAge - abs(splat.RainAgeAtSpawn), 0.0f);
}

float PhysicalBloodDryFraction(float age, float lifetime)
{
	float progress = saturate(age / max(lifetime, EPSILON_LIFETIME_COARSE));
	return progress * (2.0f - progress);
}

#endif
