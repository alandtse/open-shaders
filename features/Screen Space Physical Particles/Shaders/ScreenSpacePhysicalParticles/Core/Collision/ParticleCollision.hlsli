#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_CORE_COLLISION_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_CORE_COLLISION_INCLUDED

#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"

StructuredBuffer<SSPPCollisionRule> CollisionRules : register(t2);
Texture2DArray<float> RadialDepth : register(t3);
Texture2D<float> SolidHeightField : register(t4);
Texture2D<float> WaterHeightField : register(t5);
Texture2D<float> OverheadHeightField : register(t10);

#include "ScreenSpacePhysicalParticles/Core/Collision/ActorCollision.hlsli"

#include "ScreenSpacePhysicalParticles/Core/Collision/ParticleCollisionFrame.hlsli"

#include "ScreenSpacePhysicalParticles/RadialCollision.hlsli"

#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

static const float SSPP_COLLISION_TIE_EPSILON = 1.0e-4f;

static const uint SSPPCollisionDiagnosticCount = SSPP_DIAGNOSTIC_INVALID_COLLISION_RULES - SSPP_DIAGNOSTIC_COLLISION_QUERIES + 1u;
groupshared uint SSPPCollisionDiagnostics[SSPPCollisionDiagnosticCount];

struct SSPPCollisionCandidate
{
	uint Valid;
	float TimeOfImpact;
	float3 Position;
	float3 Normal;
	uint Channel;
	float3 SurfaceVelocity;
	uint ActorIdentity;
	uint2 Surface;
	float2 SurfaceUV, SurfaceFootprint;
};

SSPPCollisionCandidate SSPPInvalidCollisionCandidate()
{
	SSPPCollisionCandidate candidate = (SSPPCollisionCandidate)0;
	candidate.TimeOfImpact = 1;
	candidate.Normal = float3(0, 0, 1);
	return candidate;
}

uint SSPPCollisionChannelOrdinal(uint channel)
{
	if (channel == SSPP_COLLISION_WORLD_SOLID)
		return 0u;
	if (channel == SSPP_COLLISION_WATER)
		return 1u;
	if (channel == SSPP_COLLISION_PLAYER)
		return 2u;
	return SSPP_INVALID_ID;
}

uint SSPPCollisionPriority(uint channel)
{
	uint ordinal = SSPPCollisionChannelOrdinal(channel);
	return ordinal == SSPP_INVALID_ID ? 0xFFFFFFFEu : ordinal;
}

void SSPPRecordCollisionDiagnostic(uint channel, uint diagnosticBase)
{
	uint ordinal = SSPPCollisionChannelOrdinal(channel);
	if (ordinal != SSPP_INVALID_ID)
		InterlockedAdd(SSPPCollisionDiagnostics[diagnosticBase + ordinal - SSPP_DIAGNOSTIC_COLLISION_QUERIES], 1u);
}

void SSPPSelectEarlierCandidate(
	SSPPCollisionCandidate candidate,
	inout SSPPCollisionCandidate selected)
{
	if (candidate.Valid == 0u)
		return;
	if (selected.Valid == 0u ||
		candidate.TimeOfImpact < selected.TimeOfImpact - SSPP_COLLISION_TIE_EPSILON ||
		(abs(candidate.TimeOfImpact - selected.TimeOfImpact) <= SSPP_COLLISION_TIE_EPSILON &&
			SSPPCollisionPriority(candidate.Channel) < SSPPCollisionPriority(selected.Channel)))
		selected = candidate;
}

float SSPPSegmentParameter(float3 startPosition, float3 endPosition, float3 samplePosition)
{
	float3 segment = endPosition - startPosition;
	return saturate(dot(samplePosition - startPosition, segment) /
					max(dot(segment, segment), EPSILON_DIVISION_FINE));
}

SSPPCollisionCandidate SSPPQueryHeightSolid(
	Texture2D<float> heightField,
	float3 startPosition,
	float3 endPosition,
	float separation)
{
	SSPPCollisionCandidate candidate = SSPPInvalidCollisionCandidate();
	float3 hitPosition, hitNormal;
	if (SSPP_SweepHeightField(heightField, SolidHeightAvailable,
			SolidHeightCenter, SolidHeightHalfExtent, SolidHeightTexelSize, 0.0f,
			separation, startPosition, endPosition, hitPosition, hitNormal)) {
		candidate.Valid = 1u;
		candidate.Position = hitPosition;
		candidate.Normal = hitNormal;
		candidate.TimeOfImpact = SSPPSegmentParameter(startPosition, endPosition,
			hitPosition + float3(0.0f, 0.0f, separation));
		candidate.Channel = SSPP_COLLISION_WORLD_SOLID;
	}
	return candidate;
}

void SSPPQueryWorldSolid(
	float3 startPosition,
	float3 endPosition,
	float collisionRadius,
	float separationOffset,
	SSPPSimulationProfile profile, out SSPPCollisionCandidate selected)
{
	selected = SSPPInvalidCollisionCandidate();
	bool radialEnabled = RadialDepthAvailable != 0u &&
	                     (profile.QueryPolicy & SSPP_QUERY_RADIAL_DEPTH) != 0u;
	bool heightEnabled = SolidHeightAvailable != 0u &&
	                     (profile.QueryPolicy & SSPP_QUERY_SOLID_HEIGHT) != 0u;
	bool overheadEnabled = SolidHeightAvailable != 0u &&
	                       (profile.QueryPolicy & SSPP_QUERY_OVERHEAD_HEIGHT) != 0u;
	if (!radialEnabled && !heightEnabled && !overheadEnabled)
		return;

	SSPPRecordCollisionDiagnostic(
		SSPP_COLLISION_WORLD_SOLID, SSPP_DIAGNOSTIC_COLLISION_QUERIES);
	float separation = max(collisionRadius + profile.SurfaceOffset + separationOffset, 0.0f);
	if (radialEnabled) {
		float hitTime;
		float3 hitPosition;
		float3 hitNormal;
		if (SweepRadial(startPosition, endPosition, separation, hitTime, hitPosition, hitNormal)) {
			SSPPCollisionCandidate candidate = SSPPInvalidCollisionCandidate();
			candidate.Valid = 1u;
			candidate.TimeOfImpact = hitTime;
			candidate.Position = hitPosition;
			candidate.Normal = SSPPSafeNormalize(hitNormal, float3(0.0f, 0.0f, 1.0f));
			candidate.Channel = SSPP_COLLISION_WORLD_SOLID;
			SSPPSelectEarlierCandidate(candidate, selected);
		}
	}

	if (heightEnabled)
		SSPPSelectEarlierCandidate(SSPPQueryHeightSolid(
									   SolidHeightField, startPosition, endPosition, separation),
			selected);
	if (overheadEnabled)
		SSPPSelectEarlierCandidate(SSPPQueryHeightSolid(
									   OverheadHeightField, startPosition, endPosition, separation),
			selected);

	if (selected.Valid != 0u)
		SSPPRecordCollisionDiagnostic(
			SSPP_COLLISION_WORLD_SOLID, SSPP_DIAGNOSTIC_COLLISION_HITS);
	return;
}

bool SSPPSampleWaterHeight(float2 worldXY, uint2 dimensions, out float waterHeight)
{
	waterHeight = SSPP_MISSING_HEIGHT;
	if (WaterHeightAvailable == 0u || WaterHeightHalfExtent <= 0.0f ||
		WaterHeightTexelSize <= 0.0f)
		return false;
	if (any(dimensions == 0u))
		return false;
	float2 pixelPosition = float2(
		(worldXY.x - (WaterHeightCenter.x - WaterHeightHalfExtent)) / WaterHeightTexelSize,
		((WaterHeightCenter.y + WaterHeightHalfExtent) - worldXY.y) / WaterHeightTexelSize);
	int2 pixel = int2(floor(pixelPosition));
	if (any(pixel < 0) || pixel.x >= (int)dimensions.x || pixel.y >= (int)dimensions.y)
		return false;
	waterHeight = WaterHeightField.Load(int3(pixel, 0));
	return isfinite(waterHeight) && waterHeight > SSPP_MISSING_HEIGHT;
}

bool SSPPWaterOverlapIsExposed(float3 position, float waterHeight, float separation)
{
	if (SolidHeightAvailable == 0u)
		return true;
	float solidHeight;
	float2 solidTexelPosition;
	uint2 solidDimensions;
	if (SSPP_SampleHeightFieldValue(
			SolidHeightField,
			SolidHeightAvailable,
			SolidHeightCenter,
			SolidHeightHalfExtent,
			SolidHeightTexelSize,
			position.xy,
			solidHeight,
			solidTexelPosition,
			solidDimensions))
		return solidHeight <= waterHeight + separation;
	return true;
}

void SSPPQueryWater(
	float3 startPosition,
	float3 endPosition,
	float collisionRadius,
	float separationOffset,
	SSPPSimulationProfile profile, out SSPPCollisionCandidate candidate)
{
	candidate = SSPPInvalidCollisionCandidate();
	if (WaterHeightAvailable == 0u ||
		(profile.QueryPolicy & SSPP_QUERY_WATER_HEIGHT) == 0u)
		return;
	SSPPRecordCollisionDiagnostic(
		SSPP_COLLISION_WATER, SSPP_DIAGNOSTIC_COLLISION_QUERIES);
	uint waterWidth, waterHeight;
	WaterHeightField.GetDimensions(waterWidth, waterHeight);
	uint2 waterDimensions = uint2(waterWidth, waterHeight);
	if (any(waterDimensions == 0u))
		return;

	float separation = max(collisionRadius + profile.SurfaceOffset + separationOffset, 0.0f);
	float3 segment = endPosition - startPosition;
	uint steps = clamp(
		(uint)ceil(length(segment.xy) / max(WaterHeightTexelSize, 1.0f)),
		1u,
		16u);
	float previousHeight;
	bool previousValid = SSPPSampleWaterHeight(startPosition.xy, waterDimensions, previousHeight);
	float previousSignedHeight = startPosition.z - previousHeight - separation;
	float3 previousPosition = startPosition;
	float previousT = 0.0f;

	bool exposedOverlap = false;
	if (previousValid && previousSignedHeight < 0.0f)
		exposedOverlap = SSPPWaterOverlapIsExposed(startPosition, previousHeight, separation);
	if (exposedOverlap) {
		candidate.Valid = 1u;
		candidate.TimeOfImpact = 0.0f;
		candidate.Position = float3(startPosition.xy, previousHeight);
		candidate.Normal = float3(0.0f, 0.0f, 1.0f);
		candidate.Channel = SSPP_COLLISION_WATER;
		SSPPRecordCollisionDiagnostic(candidate.Channel, SSPP_DIAGNOSTIC_COLLISION_HITS);
		return;
	}

	[loop] for (uint step = 1u; step <= steps; ++step)
	{
		float currentT = (float)step / (float)steps;
		float3 currentPosition = lerp(startPosition, endPosition, currentT);
		float currentHeight;
		bool currentValid = SSPPSampleWaterHeight(currentPosition.xy, waterDimensions, currentHeight);
		float currentSignedHeight = currentPosition.z - currentHeight - separation;
		if (previousValid && currentValid && previousSignedHeight >= 0.0f &&
			currentSignedHeight <= 0.0f && segment.z < 0.0f) {
			float crossing = saturate(previousSignedHeight /
									  max(previousSignedHeight - currentSignedHeight, EPSILON_DIVISION));
			candidate.Valid = 1u;
			candidate.TimeOfImpact = lerp(previousT, currentT, crossing);
			float3 center = lerp(previousPosition, currentPosition, crossing);
			candidate.Position = float3(center.xy, lerp(previousHeight, currentHeight, crossing));
			candidate.Normal = float3(0.0f, 0.0f, 1.0f);
			candidate.Channel = SSPP_COLLISION_WATER;
			SSPPRecordCollisionDiagnostic(candidate.Channel, SSPP_DIAGNOSTIC_COLLISION_HITS);
			return;
		}
		exposedOverlap = false;
		if (!previousValid && currentValid && currentSignedHeight < 0.0f)
			exposedOverlap = SSPPWaterOverlapIsExposed(currentPosition, currentHeight, separation);
		if (exposedOverlap) {
			candidate.Valid = 1u;
			candidate.TimeOfImpact = currentT;
			candidate.Position = float3(currentPosition.xy, currentHeight);
			candidate.Normal = float3(0.0f, 0.0f, 1.0f);
			candidate.Channel = SSPP_COLLISION_WATER;
			SSPPRecordCollisionDiagnostic(candidate.Channel, SSPP_DIAGNOSTIC_COLLISION_HITS);
			return;
		}
		previousValid = currentValid;
		previousHeight = currentHeight;
		previousSignedHeight = currentSignedHeight;
		previousPosition = currentPosition;
		previousT = currentT;
	}
	return;
}

void SSPPQueryActors(float3 startPosition, float3 endPosition,
	float collisionRadius, float separationOffset, SSPPSimulationProfile profile, out SSPPCollisionCandidate selected)
{
	selected = SSPPInvalidCollisionCandidate();
	if (ActorCount == 0 || (profile.QueryPolicy & SSPP_QUERY_ACTOR_CAPSULES) == 0)
		return;
	float separation = max(collisionRadius + profile.SurfaceOffset + separationOffset, 0);
	if (!SSPPWithinActorCollisionRange(startPosition, endPosition, separation, ActorCollisionSphere))
		return;
	SSPPRecordCollisionDiagnostic(SSPP_COLLISION_PLAYER, SSPP_DIAGNOSTIC_COLLISION_QUERIES);
	SSPPActorHit hit = SSPPQueryActorVolumes(startPosition, endPosition, separation, ActorCount);
	if (hit.Valid == 0)
		return;
	selected.Valid = 1;
	selected.TimeOfImpact = hit.Time;
	selected.Position = hit.Position;
	selected.Normal = hit.Normal;
	selected.SurfaceVelocity = hit.Velocity;
	selected.ActorIdentity = hit.Identity;
	selected.Channel = SSPP_COLLISION_PLAYER;
	selected.Surface.y = hit.Capsule + 1;  // 1-based capsule ID (0 = none) for the equip-time paint LUT.
	SSPPRecordCollisionDiagnostic(SSPP_COLLISION_PLAYER, SSPP_DIAGNOSTIC_COLLISION_HITS);
}

bool SSPPLoadCollisionRule(
	SSPPSimulationProfile profile,
	uint collisionChannel,
	inout SSPPCollisionRule rule);

void SSPPQueryCollision(
	float3 startPosition,
	float3 endPosition,
	float particleRadius,
	float particleAge,
	SSPPSimulationProfile profile, out SSPPCollisionCandidate selected)
{
	selected = SSPPInvalidCollisionCandidate();
	if (SSPPDispatchClass == SSPP_SIMULATION_NO_COLLISION)
		return;

	if ((profile.CollisionMask & SSPP_COLLISION_WORLD_SOLID) != 0u) {
		SSPPCollisionRule rule = (SSPPCollisionRule)0;
		if (SSPPLoadCollisionRule(profile, SSPP_COLLISION_WORLD_SOLID, rule) &&
			particleAge >= max(rule.MinimumParticleAge, 0.0f)) {
			SSPPCollisionCandidate solid;
			SSPPQueryWorldSolid(
				startPosition,
				endPosition,
				particleRadius * max(rule.CollisionRadiusScale, 0.0f),
				rule.SeparationOffset,
				profile, solid);
			SSPPSelectEarlierCandidate(solid, selected);
		}
	}
	if (SSPPDispatchClass == SSPP_SIMULATION_WORLD_WATER &&
		(profile.CollisionMask & SSPP_COLLISION_WATER) != 0u) {
		SSPPCollisionRule rule = (SSPPCollisionRule)0;
		if (SSPPLoadCollisionRule(profile, SSPP_COLLISION_WATER, rule) &&
			particleAge >= max(rule.MinimumParticleAge, 0.0f)) {
			SSPPCollisionCandidate water;
			SSPPQueryWater(
				startPosition,
				endPosition,
				particleRadius * max(rule.CollisionRadiusScale, 0.0f),
				rule.SeparationOffset,
				profile, water);
			SSPPSelectEarlierCandidate(water, selected);
		}
	}
	if ((profile.CollisionMask & SSPP_COLLISION_PLAYER) != 0u) {
		SSPPCollisionRule rule = (SSPPCollisionRule)0;
		if (SSPPLoadCollisionRule(profile, SSPP_COLLISION_PLAYER, rule) &&
			particleAge >= max(rule.MinimumParticleAge, 0.0f)) {
			SSPPCollisionCandidate player;
			SSPPQueryActors(
				startPosition,
				endPosition,
				particleRadius * max(rule.CollisionRadiusScale, 0.0f),
				rule.SeparationOffset,
				profile, player);
			SSPPSelectEarlierCandidate(player, selected);
		}
	}
	return;
}

bool SSPPLoadCollisionRule(
	SSPPSimulationProfile profile,
	uint collisionChannel,
	inout SSPPCollisionRule rule)
{
	rule = (SSPPCollisionRule)0;
	uint slot = SSPPCollisionChannelOrdinal(collisionChannel);
	if (slot == SSPP_INVALID_ID)
		return false;
	uint ruleIndex = profile.ResponseTableOffset + slot;
	if (ruleIndex >= CollisionRuleCount)
		return false;
	rule = CollisionRules[ruleIndex];
	return true;
}

#endif
