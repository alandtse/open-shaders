#ifndef PHYSICAL_BLOOD_WATER_DEPOSIT_HLSLI
#define PHYSICAL_BLOOD_WATER_DEPOSIT_HLSLI

#include "Common/Math.hlsli"

static const uint WATER_SPLAT_MAX_RADIUS = 10u;
static const float WATER_SPLAT_SOURCE_MASS = 16384.0f;
static const float WATER_SPLAT_NORMALIZATION = 3.0f * Math::INV_PI;
static const float WATER_ENTRY_REFERENCE_SPEED = 1000.0f;

float WaterSplatWeight(float2 offset, float inverseRadiusSquared)
{
	float falloff = saturate(1.0f - dot(offset, offset) * inverseRadiusSquared);
	return falloff * falloff;
}

float WaterSubtexelCoreWeight(int2 pixel, float2 texelPosition)
{
	int2 basePixel = int2(floor(texelPosition));
	int2 corner = pixel - basePixel;
	if (any(corner < 0) || any(corner > 1))
		return 0.0f;
	float2 fraction = frac(texelPosition);
	float2 weight = float2(
		corner.x == 0 ? 1.0f - fraction.x : fraction.x,
		corner.y == 0 ? 1.0f - fraction.y : fraction.y);
	return weight.x * weight.y;
}

// worldPosition is absolute world XY; particleSize is world-unit radius and velocity is world units/s.
bool DepositWaterSource(
	float2 worldPosition,
	float particleSize,
	float opacity,
	float3 velocity,
	float3 surfaceNormal,
	float amountMultiplier = 1.0f)
{
	if (opacity <= 0.0f)
		return false;
	float2 waterUV =
		(worldPosition - WaterFieldCenter) / WaterFieldExtent + 0.5f;
	if (any(waterUV < 0.0f) || any(waterUV >= 1.0f))
		return false;

	uint width;
	uint height;
	MixedWaterSources.GetDimensions(width, height);
	if (width == 0u || height == 0u)
		return false;
	int2 dimensions = int2(width, height);
	float2 texelPosition = waterUV * float2(width, height) - 0.5f;
	int2 centerPixel = int2(floor(texelPosition + 0.5f));
	float texelWorldSize = WaterFieldExtent / max((float)width, 1.0f);
	float coreRadius = clamp(
		particleSize * WaterImpactSizeMultiplier / max(texelWorldSize, EPSILON_DIVISION_COARSE),
		0.75f,
		(float)WATER_SPLAT_MAX_RADIUS - 0.25f);
	float3 normal = SSPPSafeNormalize(surfaceNormal, float3(0.0f, 0.0f, 1.0f));
	float normalEntrySpeed = max(-dot(velocity, normal), 0.0f);
	float entrySpeed = saturate(normalEntrySpeed / WATER_ENTRY_REFERENCE_SPEED);
	float mixedFraction = lerp(0.10f, 0.04f, entrySpeed);
	float haloRadius = min(
		coreRadius * lerp(1.35f, 1.15f, entrySpeed),
		(float)WATER_SPLAT_MAX_RADIUS - 0.25f);
	int kernelRadius = min((int)ceil(haloRadius), (int)WATER_SPLAT_MAX_RADIUS);
	float inverseCoreRadiusSquared = rcp(coreRadius * coreRadius);
	float inverseHaloRadiusSquared = rcp(haloRadius * haloRadius);
	float sourceMass = WATER_SPLAT_SOURCE_MASS * WaterImpactStrength * saturate(opacity) * amountMultiplier;
	bool subtexelCore = coreRadius < 1.0f;
	float coherentMass = sourceMass * (1.0f - mixedFraction);
	if (!subtexelCore)
		coherentMass *= WATER_SPLAT_NORMALIZATION * inverseCoreRadiusSquared;
	float mixedMass = sourceMass * mixedFraction *
	                  WATER_SPLAT_NORMALIZATION * inverseHaloRadiusSquared;
	bool deposited = false;

	[loop] for (int y = -kernelRadius; y <= kernelRadius; ++y)
	{
		[loop] for (int x = -kernelRadius; x <= kernelRadius; ++x)
		{
			int2 pixel = centerPixel + int2(x, y);
			if (all(pixel >= 0) && all(pixel < dimensions)) {
				float2 offset = float2(pixel) - texelPosition;
				float coreWeight = subtexelCore ?
				                       WaterSubtexelCoreWeight(pixel, texelPosition) :
				                       WaterSplatWeight(offset, inverseCoreRadiusSquared);
				uint coherentAmount = (uint)round(
					coreWeight * coherentMass);
				if (coherentAmount > 0u) {
					InterlockedAdd(CoherentWaterSources[pixel], coherentAmount);
					deposited = true;
				}
				uint mixedAmount = (uint)round(
					WaterSplatWeight(offset, inverseHaloRadiusSquared) * mixedMass);
				if (mixedAmount > 0u) {
					InterlockedAdd(MixedWaterSources[pixel], mixedAmount);
					deposited = true;
				}
			}
		}
	}
	if (deposited) {
		int2 firstTile = max(centerPixel - kernelRadius, 0) >> 3;
		int2 lastTile = min(centerPixel + kernelRadius, dimensions - 1) >> 3;
		[loop] for (int tileY = firstTile.y; tileY <= lastTile.y; ++tileY)
			[loop] for (int tileX = firstTile.x; tileX <= lastTile.x; ++tileX)
				InterlockedOr(WaterTiles[int2(tileX, tileY)], 1u);
	}
	return deposited;
}

#endif
