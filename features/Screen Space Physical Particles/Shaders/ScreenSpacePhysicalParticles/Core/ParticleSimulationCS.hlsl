#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleForces.hlsli"

StructuredBuffer<SSPPParticleReference> InputReferences : register(t0);
StructuredBuffer<SSPPSimulationProfile> SimulationProfiles : register(t1);

RWStructuredBuffer<float4> PositionAge : register(u0);
RWStructuredBuffer<float4> VelocityLifetime : register(u1);
RWStructuredBuffer<SSPPParticleReference> DynamicDestination : register(u2);
StructuredBuffer<float4> Appearance : register(t9);
RWStructuredBuffer<uint4> Metadata : register(u3);
RWStructuredBuffer<float4> ContactData : register(u4);

#include "ScreenSpacePhysicalParticles/Core/ParticleRouting.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleVisibility.hlsli"

StructuredBuffer<SSPPParticleAuxState> ParticleAuxiliaryState : register(t8);

#if defined(SSPP_RIBBON_SIMULATION)
#	include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"
static uint RibbonSimulationClass;
#	define SSPPDispatchClass RibbonSimulationClass
#endif

#include "ScreenSpacePhysicalParticles/Core/Collision/ParticleCollision.hlsli"

#include "ScreenSpacePhysicalParticles/Core/Collision/VegetationCollision.hlsli"

#include "ScreenSpacePhysicalParticles/Actors/ActorPaintContact.hlsli"
// Vegetation keeps a particle this fraction of its radius away, clamped to this range, in game units.
static const float SSPP_GRASS_SEPARATION_SCALE = 0.15f;
static const float SSPP_GRASS_SEPARATION_MINIMUM = 0.15f;
static const float SSPP_GRASS_SEPARATION_MAXIMUM = 1.0f;

groupshared uint SSPPSurvivorCount;
groupshared uint SSPPSurvivorBase;
groupshared uint SSPPSurvivorGranted;
static uint SSPPSurvivorIndex = SSPP_INVALID_ID;
static SSPPParticleReference SSPPSurvivorReference;

void KeepVisibleDynamic(SSPPParticleReference reference, uint simulationClass,
	uint4 metadata, float4 position, float4 appearance, out uint visibleClass)
{
	visibleClass = SSPP_INVALID_ID;
#if defined(SSPP_RIBBON_SIMULATION)
	RibbonSurvived = true;
	return;
#endif
	if (simulationClass == SSPPDispatchClass) {
		InterlockedAdd(SSPPSurvivorCount, 1u, SSPPSurvivorIndex);
		SSPPSurvivorReference = reference;
		visibleClass = SSPPVisibleRenderClass(metadata.y, position, appearance);
		return;
	}
	SSPPRouteDynamic(reference, simulationClass);
}

float3 SSPPSamplePlateAir(float3 position)
{
	if (SSPPForceEnabled == 0u)
		return 0;
	float offset = SSPPSurfaceAirOffset(position);
	if (offset <= 0)
		return SSPPSampleWindField(position);
	float support = SSPP_MISSING_HEIGHT;
	float height;
	float2 texel;
	uint2 dimensions;
	if (SSPP_SampleHeightFieldValue(SolidHeightField, SolidHeightAvailable,
			SolidHeightCenter, SolidHeightHalfExtent, SolidHeightTexelSize,
			position.xy, height, texel, dimensions) &&
		height <= position.z)
		support = height;
	if (WaterHeightAvailable != 0u) {
		WaterHeightField.GetDimensions(dimensions.x, dimensions.y);
		if (SSPPSampleWaterHeight(position.xy, dimensions, height) && height <= position.z)
			support = max(support, height);
	}
	position.z = max(position.z, support + offset);
	return SSPPSampleWindField(position);
}

void SSPPRecordInvalidRule()
{
	InterlockedAdd(SSPPCollisionDiagnostics[SSPP_DIAGNOSTIC_INVALID_COLLISION_RULES - SSPP_DIAGNOSTIC_COLLISION_QUERIES], 1u);
}

void SSPPApplyTransitionOverrides(
	SSPPCollisionRule rule,
	bool forceAgeReset,
	inout float4 positionAge,
	inout float4 velocityLifetime,
	inout uint4 metadata)
{
	if (rule.NextSimulationProfileID != SSPP_INVALID_ID)
		metadata.x = rule.NextSimulationProfileID;
	if (forceAgeReset || (rule.Flags & SSPP_COLLISION_RULE_RESET_AGE) != 0u)
		positionAge.w = 0.0f;
	if (rule.NextLifetimeOverride >= 0.0f)
		velocityLifetime.w = max(rule.NextLifetimeOverride, EPSILON_LIFETIME);
}

bool SSPPValidateTransitionTargets(SSPPCollisionRule rule)
{
	if (rule.Response == SSPP_RESPONSE_EMIT_EVENT_AND_KILL &&
		rule.EventRoute >= SSPP_MAX_EVENT_ROUTES)
		return false;
	if (rule.NextSimulationProfileID != SSPP_INVALID_ID) {
		if (rule.NextSimulationProfileID >= SSPPSimulationProfileCount)
			return false;
		SSPPSimulationProfile nextProfile = SimulationProfiles[rule.NextSimulationProfileID];
		if (nextProfile.SimulationClass >= SSPP_SIMULATION_CLASS_COUNT)
			return false;
	}
	return true;
}

float3 SSPPBounceVelocity(
	float3 impactVelocity,
	float3 surfaceVelocity,
	float3 normal,
	float restitution,
	float friction)
{
	float3 relativeVelocity = impactVelocity - surfaceVelocity;
	float normalSpeed = dot(relativeVelocity, normal);
	float3 tangentVelocity = relativeVelocity - normal * normalSpeed;
	float outwardSpeed = normalSpeed < 0.0f ? -normalSpeed * restitution : normalSpeed;
	return tangentVelocity * (1.0f - friction) + normal * outwardSpeed + surfaceVelocity;
}

void SSPPRouteCurrentDynamic(SSPPParticleReference reference, uint4 metadata,
	float4 position, float4 appearance, out uint visibleClass)
{
	visibleClass = SSPP_INVALID_ID;
	if (metadata.x >= SSPPSimulationProfileCount) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			1u);
		SSPPRouteFree(reference);
		return;
	}
	SSPPSimulationProfile outputProfile = SimulationProfiles[metadata.x];
	if (outputProfile.SimulationClass >= SSPP_SIMULATION_CLASS_COUNT) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			1u);
		SSPPRouteFree(reference);
		return;
	}
	KeepVisibleDynamic(reference, outputProfile.SimulationClass, metadata, position, appearance, visibleClass);
}

bool SSPPLoadSimulationReference(uint3 dispatchID, out SSPPParticleReference reference)
{
	reference = (SSPPParticleReference)0;
#if defined(SSPP_RIBBON_SIMULATION)
	uint block = dispatchID.x / 32u, lane = dispatchID.x % 32u;
	if ((Counters[RibbonMeta(block)] & (1u << lane)) == 0u)
		return false;
	reference.ParticleID = RibbonParticleBase + dispatchID.x;
	reference.SlotGeneration = Counters[RibbonMeta(block) + 2u];
	uint profileID = Metadata[reference.ParticleID].x;
	RibbonSimulationClass = profileID < SSPPSimulationProfileCount ?
	                            SimulationProfiles[profileID].SimulationClass :
	                            SSPP_INVALID_ID;
#else
	if (SSPPDispatchClass >= SSPP_SIMULATION_CLASS_COUNT)
		return false;
	uint inputCount = min(
		Counters[SSPPInputCounterBase + SSPPDispatchClass],
		SSPPListSegmentCapacity);
	if (dispatchID.x >= inputCount)
		return false;

	reference = InputReferences[SSPPListAddress(SSPPDispatchClass, dispatchID.x)];
	if (reference.ParticleID >= SSPPCapacity || reference.SlotGeneration == 0u) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES],
			1u);
		return false;
	}
#endif
	return true;
}

#include "ScreenSpacePhysicalParticles/Core/TransportFlow.hlsli"
#include "ScreenSpacePhysicalParticles/Core/TransportSkip.hlsli"
#include "ScreenSpacePhysicalParticles/Core/TransportTrace.hlsli"
#include "ScreenSpacePhysicalParticles/Core/TransportWind.hlsli"
cbuffer STSimulationWind : register(b4) { float4 WindSettings : packoffset(c4); };
void SSPPStoreDynamic(SSPPParticleReference reference, uint4 metadata,
	float4 positionAge, float4 velocityLifetime, float4 appearance, out uint visibleClass)
{
	visibleClass = SSPP_INVALID_ID;
	PositionAge[reference.ParticleID] = positionAge;
	VelocityLifetime[reference.ParticleID] = velocityLifetime;
	if (positionAge.w >= velocityLifetime.w) {
		STCount(ParticleAuxiliaryState[reference.ParticleID].FeaturePayloadID, 8);
		SSPPRouteFree(reference);
	} else
		KeepVisibleDynamic(reference, SSPPDispatchClass, metadata, positionAge, appearance, visibleClass);
}

bool SSPPFollowAttachedVegetation(SSPPParticleReference reference, uint4 metadata,
	float3 previousPosition, float3 previousVelocity, float previousAge, float stepTime,
	float grassSeparation, float4 velocityLifetime, float4 appearance, out uint visibleClass)
{
	visibleClass = SSPP_INVALID_ID;
	uint particleID = reference.ParticleID;
	float3 moved, velocity, surfaceNormal;
	bool attached = SSPPFollowVegetation(previousPosition, previousVelocity, stepTime, grassSeparation, moved, velocity, surfaceNormal);
	if (attached) {
		float4 positionAge = float4(moved, previousAge + stepTime);
		ContactData[particleID] = float4(surfaceNormal, SSPP_CONTACT_ATTACHED);
		velocityLifetime.xyz = velocity;
		SSPPStoreDynamic(reference, metadata, positionAge, velocityLifetime, appearance, visibleClass);
	} else
		ContactData[particleID] = 0;
	return attached;
}

float3 SSPPIntegrateDynamicStep(uint particleID, uint payload, SSPPSimulationProfile profile,
	float3 previousPosition, float3 previousVelocity, float previousAge, float stepTime, float4 appearance)
{
	float3 impactVelocity;
	[branch] if (profile.PlateResponse > 0.0f)
	{
		float4 orientation = ContactData[particleID];
		if (dot(orientation.xyz, orientation.xyz) < EPSILON_LENGTH_SQ_DEGENERATE) {
			float sine, cosine;
			sincos(appearance.z * Math::TAU, sine, cosine);
			orientation = float4(normalize(float3(sine * 0.2f, cosine * 0.2f, 1)), sine < 0 ? -2.0f : 2.0f);
		}
		impactVelocity = SSPPIntegratePlate(SSPPSamplePlateAir(previousPosition), previousVelocity, stepTime, appearance.x,
			profile, previousAge, appearance.z, orientation);
		ContactData[particleID] = orientation;
	}
	else
	{
		float forceSeed = profile.TurbulenceAcceleration > 0.0f ? frac(particleID * 0.61803399f) : appearance.z;
		float4 localAir = 0;
		[branch] if (any(WindSettings.xyz > 0) && SolidHeightAvailable &&
					 (payload == 0x53540302u || payload == 0x53540304u || payload == 0x53540305u))
		{
			float3 raw = SSPPSampleWindField(previousPosition);
			STAir field = STWind(OverheadHeightField, SolidHeightCenter, SolidHeightHalfExtent, previousPosition, raw, WindSettings);
			localAir = float4(field.flow, 1);
		}
		impactVelocity = SSPPIntegrateParticleForces(previousPosition, previousVelocity, stepTime, profile, previousAge, forceSeed, localAir);
	}
	return impactVelocity;
}

bool SSPPAttachToSweptVegetation(SSPPParticleReference reference, uint4 metadata, SSPPCollisionCandidate hit,
	float3 previousPosition, float3 proposedPosition, float grassSeparation, float stepTime,
	float4 positionAge, float4 velocityLifetime, float4 appearance, out uint visibleClass)
{
	visibleClass = SSPP_INVALID_ID;
	float3 grassPosition;
	float grassTime;
	SSPPVegetationSample surface;
	bool supported;
	bool screenHit = SSPPSweepVegetation(previousPosition, proposedPosition, grassSeparation,
						 grassPosition, grassTime, surface, supported) &&
	                 (hit.Valid == 0u || grassTime < hit.TimeOfImpact);
	if (!screenHit || !supported)
		return false;
	positionAge.xyz = surface.Position;
	velocityLifetime.xyz = stepTime > 0 ? VegetationMotion::PredictDelta(surface.Position, surface.ClipW,
											  VegetationMotionVectors.Load(int3(surface.Pixel, 0))) /
	                                          max(stepTime, EPSILON_DIVISION_COARSE) :
	                                      0;
	ContactData[reference.ParticleID] = float4(SSPPVegetationNormal(surface), SSPP_CONTACT_ATTACHED);
	SSPPStoreDynamic(reference, metadata, positionAge, velocityLifetime, appearance, visibleClass);
	return true;
}

bool SSPPLoadHitRule(SSPPSimulationProfile profile, SSPPCollisionCandidate hit, out SSPPCollisionRule rule)
{
	rule = (SSPPCollisionRule)0;
	if (!isfinite(hit.TimeOfImpact) || !all(isfinite(hit.Position)) ||
		!all(isfinite(hit.Normal)) || !all(isfinite(hit.SurfaceVelocity)))
		return false;
	return SSPPLoadCollisionRule(profile, hit.Channel, rule) &&
	       rule.Response <= SSPP_RESPONSE_EMIT_EVENT_AND_KILL &&
	       isfinite(rule.MinimumParticleAge) &&
	       isfinite(rule.RestitutionOverride) && isfinite(rule.FrictionOverride) &&
	       isfinite(rule.CollisionRadiusScale) && isfinite(rule.SeparationOffset) &&
	       isfinite(rule.MinimumSettleNormalZ) && isfinite(rule.NextLifetimeOverride) &&
	       SSPPValidateTransitionTargets(rule);
}

uint SSPPResolveCollisionResponse(SSPPCollisionRule rule, SSPPSimulationProfile profile, SSPPCollisionCandidate hit,
	float3 impactVelocity, float3 bouncedVelocity, float3 normal, float3 contactCenter)
{
	float3 surfaceVelocity = hit.SurfaceVelocity;
	uint resolvedResponse = rule.Response;
	if (hit.Channel == SSPP_COLLISION_PLAYER && resolvedResponse == SSPP_RESPONSE_EMIT_EVENT_AND_KILL &&
		(rule.Flags & SSPP_COLLISION_RULE_BOUNCE_UNPAINTABLE) != 0u &&
		!SSPPActorCanPaint(hit, contactCenter))
		resolvedResponse = SSPP_RESPONSE_BOUNCE;
	if (resolvedResponse == SSPP_RESPONSE_SETTLE) {
		float settleSpeed = max(profile.SettleSpeed, 0.0f);
		float3 settledRelativeVelocity = bouncedVelocity - surfaceVelocity;
		if ((rule.Flags & SSPP_COLLISION_RULE_SETTLE_NORMAL_SPEED) != 0u)
			settledRelativeVelocity = normal * dot(settledRelativeVelocity, normal);
		if (normal.z < rule.MinimumSettleNormalZ ||
			dot(settledRelativeVelocity, settledRelativeVelocity) > settleSpeed * settleSpeed)
			resolvedResponse = SSPP_RESPONSE_BOUNCE;
	}
	return resolvedResponse;
}

SSPPParticleExitEvent SSPPBuildExitEvent(uint particleID, SSPPCollisionCandidate hit, SSPPCollisionRule rule,
	SSPPParticleAuxState auxiliary, float4 appearance, float3 contactCenter, float3 impactVelocity, float3 normal)
{
	SSPPParticleExitEvent eventRecord = (SSPPParticleExitEvent)0;
	eventRecord.SurfaceSlot = hit.Channel == SSPP_COLLISION_PLAYER ? hit.ActorIdentity : hit.Surface.x;
	eventRecord.SurfaceGeneration = hit.Surface.y;
	eventRecord.SurfaceUV = hit.SurfaceUV;
	eventRecord.SurfaceFootprint = hit.SurfaceFootprint;
	eventRecord.Position = contactCenter;
	eventRecord.Radius = max(appearance.x, 0.0f);
	eventRecord.Velocity = impactVelocity;
	eventRecord.Amount = max(appearance.y, 0.0f);
	eventRecord.SurfaceNormal = normal;
	eventRecord.FeatureScalar = appearance.w;
#if defined(SSPP_RIBBON_SIMULATION)
	// Ribbon appearance.w stores rest distance, so preserve splat scale separately.
	uint ribbonMeta = RibbonMeta((particleID - RibbonParticleBase) / 32u);
	eventRecord.FeatureScalar = asfloat(Counters[ribbonMeta + 3u]);
	uint lane = (particleID - RibbonParticleBase) % 32u;
	uint breaks = RibbonBrokenLinks(Counters[ribbonMeta], Counters[ribbonMeta + 1u], 0u);
	bool detached = (breaks & (1u << lane)) != 0u &&
	                (lane == 0u || (breaks & (1u << (lane - 1u))) != 0u);
	eventRecord.SurfacePad.x = detached ? SSPP_EXIT_RIBBON_POINT : 0u;
#endif
	eventRecord.EventRoute = rule.EventRoute;
	eventRecord.EventPayloadID = rule.EventPayloadID != SSPP_INVALID_ID ?
	                                 rule.EventPayloadID :
	                                 auxiliary.FeaturePayloadID;
	eventRecord.CollisionChannel = hit.Channel;
	eventRecord.Variation = appearance.z;
	return eventRecord;
}

void SSPPStorePersistentContact(SSPPParticleReference reference, SSPPCollisionRule rule, uint4 metadata,
	float4 positionAge, float4 velocityLifetime)
{
	uint particleID = reference.ParticleID;
	PositionAge[particleID] = positionAge;
	VelocityLifetime[particleID] = velocityLifetime;
	Metadata[particleID] = metadata;
	if (rule.DestinationListID >= SSPPRegisteredPersistentListCount) {
		SSPPRecordInvalidRule();
		SSPPRouteFree(reference);
	} else {
		SSPPRoutePersistent(reference, rule.DestinationListID);
	}
}

bool SSPPApplyContactMotion(uint resolvedResponse, SSPPCollisionCandidate hit, float3 proposedPosition,
	float3 impactVelocity, float3 bouncedVelocity, float3 normal, float3 contactCenter, float friction, float stepTime,
	inout float4 positionAge, inout float4 velocityLifetime)
{
	float3 surfaceVelocity = hit.SurfaceVelocity;
	if (resolvedResponse == SSPP_RESPONSE_IGNORE) {
		positionAge.xyz = proposedPosition;
	} else if (resolvedResponse == SSPP_RESPONSE_BOUNCE) {
		velocityLifetime.xyz = bouncedVelocity;
		float remainingTime = max(1.0f - saturate(hit.TimeOfImpact), 0.0f) * stepTime;
		positionAge.xyz = contactCenter + bouncedVelocity * remainingTime;
	} else if (resolvedResponse == SSPP_RESPONSE_SLIDE) {
		float3 relativeVelocity = impactVelocity - surfaceVelocity;
		float inwardSpeed = min(dot(relativeVelocity, normal), 0.0f);
		relativeVelocity = (relativeVelocity - normal * inwardSpeed) * (1.0f - friction);
		velocityLifetime.xyz = relativeVelocity + surfaceVelocity;
		float remainingTime = max(1.0f - saturate(hit.TimeOfImpact), 0.0f) * stepTime;
		positionAge.xyz = contactCenter + velocityLifetime.xyz * remainingTime;
	} else {
		return false;
	}
	return true;
}

void SimulateParticle(uint3 dispatchID, out uint visibleID, out uint visibleClass)
{
	visibleID = SSPP_INVALID_ID;
	visibleClass = SSPP_INVALID_ID;
	SSPPParticleReference reference;
	if (!SSPPLoadSimulationReference(dispatchID, reference))
		return;
	uint particleID = reference.ParticleID;
	visibleID = particleID;
	uint4 metadata = Metadata[particleID];
	uint inputSimulationProfile = metadata.x;
	SSPPParticleAuxState auxiliary = ParticleAuxiliaryState[particleID];
	if (metadata.w != reference.SlotGeneration ||
		auxiliary.LifecyclePhase != SSPP_LIFECYCLE_DYNAMIC) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES],
			1u);
		return;
	}
	if (SSPPRetiringOwnerFeature != SSPP_INVALID_ID &&
		auxiliary.OwnerFeature == SSPPRetiringOwnerFeature) {
		SSPPRouteFree(reference);
		return;
	}

	STCount(auxiliary.FeaturePayloadID, 6);
	if (SSPPDeltaTime <= 0.0f) {
		KeepVisibleDynamic(reference, SSPPDispatchClass, metadata,
			PositionAge[particleID], Appearance[particleID], visibleClass);
		return;
	}
	if (metadata.x >= SSPPSimulationProfileCount) {
		InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES], 1u);
		SSPPRouteFree(reference);
		return;
	}
	SSPPSimulationProfile profile = SimulationProfiles[metadata.x];
	if (profile.SimulationClass != SSPPDispatchClass ||
		profile.SimulationClass >= SSPP_SIMULATION_CLASS_COUNT) {
		InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES], 1u);
		SSPPRouteFree(reference);
		return;
	}

	float4 positionAge = PositionAge[particleID];
	float4 velocityLifetime = VelocityLifetime[particleID];
	float4 appearance = Appearance[particleID];
	if (!all(isfinite(positionAge)) || !all(isfinite(velocityLifetime)) ||
		!all(isfinite(appearance)) || velocityLifetime.w <= 0.0f ||
		positionAge.w >= velocityLifetime.w) {
		STCount(auxiliary.FeaturePayloadID, 15);
		SSPPRouteFree(reference);
		return;
	}

	float stepTime = min(max(SSPPDeltaTime, 0.0f),
		max(velocityLifetime.w - positionAge.w, 0.0f));
	float3 previousPosition = positionAge.xyz;
	float3 previousVelocity = velocityLifetime.xyz;
	float previousAge = positionAge.w;
	bool vegetationEnabled = SSPPDispatchClass == SSPP_SIMULATION_WORLD_WATER &&
	                         (profile.CollisionMask & SSPP_COLLISION_VEGETATION) != 0u;
	float grassSeparation = clamp(appearance.x * SSPP_GRASS_SEPARATION_SCALE, SSPP_GRASS_SEPARATION_MINIMUM, SSPP_GRASS_SEPARATION_MAXIMUM);
	[branch] if (vegetationEnabled && ContactData[particleID].w == SSPP_CONTACT_ATTACHED)
	{
		if (SSPPFollowAttachedVegetation(reference, metadata, previousPosition, previousVelocity, previousAge,
				stepTime, grassSeparation, velocityLifetime, appearance, visibleClass))
			return;
		vegetationEnabled = false;
	}
	float3 impactVelocity = SSPPIntegrateDynamicStep(particleID, auxiliary.FeaturePayloadID, profile, previousPosition, previousVelocity,
		previousAge, stepTime, appearance);
	// Only surface-origin Snow Transport grains use the extra height samples.
	// Direct edge releases and previously detached grains keep their ballistic path.
	bool crossedDrop = false;
	[branch] if (auxiliary.FeaturePayloadID == 0x53540304u)
	{
		[branch] if (ContactData[particleID].w != -11.0)
		{
			crossedDrop = STGlide(OverheadHeightField, previousPosition, stepTime, appearance.z, impactVelocity) == 2u;
		}
	}
	float3 proposedPosition = previousPosition + impactVelocity * stepTime;
	float nextAge = positionAge.w + stepTime;
	if (!all(isfinite(impactVelocity)) || !all(isfinite(proposedPosition)) ||
		!isfinite(nextAge)) {
		InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES], 1u);
		SSPPRouteFree(reference);
		return;
	}

	SSPPCollisionCandidate hit;
	SSPPQueryCollision(previousPosition, proposedPosition, max(appearance.x, 0.0f), positionAge.w, profile, hit);
	positionAge.w = nextAge;
	velocityLifetime.xyz = impactVelocity;
	[branch] if (vegetationEnabled)
	{
		if (SSPPAttachToSweptVegetation(reference, metadata, hit, previousPosition, proposedPosition,
				grassSeparation, stepTime, positionAge, velocityLifetime, appearance, visibleClass))
			return;
	}
	if (hit.Valid == 0u) {
		if (crossedDrop) {
			ContactData[particleID] = float4(0, 0, 0, -11);
			STCount(auxiliary.FeaturePayloadID, 13);
		}
		positionAge.xyz = proposedPosition;
		SSPPStoreDynamic(reference, metadata, positionAge, velocityLifetime, appearance, visibleClass);
		return;
	}

	STCount(auxiliary.FeaturePayloadID, 9);
	SSPPCollisionRule rule;
	if (!SSPPLoadHitRule(profile, hit, rule)) {
		SSPPRecordInvalidRule();
		SSPPRouteFree(reference);
		return;
	}

	float3 normal = SSPPSafeNormalize(hit.Normal, float3(0.0f, 0.0f, 1.0f));
	float collisionRadius = max(appearance.x, 0.0f) * max(rule.CollisionRadiusScale, 0.0f);
	float separation = max(collisionRadius + profile.SurfaceOffset + rule.SeparationOffset, 0.0f);
	float3 contactCenter = hit.Position + normal * separation;
	if (auxiliary.FeaturePayloadID == 0x53540302u && normal.z > .72)
		STActivity(hit.Position.xy, 1u);
	float restitution = saturate(rule.RestitutionOverride >= 0.0f ?
									 rule.RestitutionOverride :
									 profile.Restitution);
	float friction = saturate(rule.FrictionOverride >= 0.0f ?
								  rule.FrictionOverride :
								  profile.Friction);
	float3 bouncedVelocity = SSPPBounceVelocity(
		impactVelocity, hit.SurfaceVelocity, normal, restitution, friction);
	uint resolvedResponse = SSPPResolveCollisionResponse(rule, profile, hit, impactVelocity, bouncedVelocity,
		normal, contactCenter);
	[branch] if (auxiliary.FeaturePayloadID == 0x53540302u &&
				 hit.Channel == SSPP_COLLISION_WORLD_SOLID && resolvedResponse == SSPP_RESPONSE_KILL)
	{
		float3 relativeVelocity = impactVelocity - hit.SurfaceVelocity;
		if (STSkip(appearance.z, normal.z, -dot(relativeVelocity, normal), ContactData[particleID].w)) {
			bouncedVelocity = hit.SurfaceVelocity + STRebound(relativeVelocity, normal);
			resolvedResponse = SSPP_RESPONSE_BOUNCE;
			ContactData[particleID] = float4(normal, -8);
			contactCenter += normal * .35;
			velocityLifetime.w = min(velocityLifetime.w, positionAge.w + .145);
		}
	}
	InterlockedAdd(SSPPCollisionDiagnostics[SSPP_DIAGNOSTIC_COLLISION_RESPONSES + resolvedResponse - SSPP_DIAGNOSTIC_COLLISION_QUERIES], 1u);
	if (resolvedResponse == SSPP_RESPONSE_KILL) {
		SSPPRouteFree(reference);
		return;
	}
	if (resolvedResponse == SSPP_RESPONSE_EMIT_EVENT_AND_KILL) {
		if (SSPPAppendExitEvent(SSPPBuildExitEvent(particleID, hit, rule, auxiliary, appearance, contactCenter,
				impactVelocity, normal))) {
			SSPPRouteFree(reference);
		} else {
			positionAge.xyz = previousPosition;
			positionAge.w = previousAge;
			velocityLifetime.xyz = previousVelocity;
			PositionAge[particleID] = positionAge;
			VelocityLifetime[particleID] = velocityLifetime;
			KeepVisibleDynamic(reference, SSPPDispatchClass, metadata, positionAge, appearance, visibleClass);
		}
		return;
	}
	if (profile.PlateResponse <= 0.0f || resolvedResponse == SSPP_RESPONSE_SETTLE || resolvedResponse == SSPP_RESPONSE_STICK)
		ContactData[particleID] = float4(normal, hit.Channel == SSPP_COLLISION_WATER ? 1.0f : 0.0f);

	bool settleFallback = rule.Response == SSPP_RESPONSE_SETTLE &&
	                      resolvedResponse == SSPP_RESPONSE_BOUNCE;
	if (!settleFallback)
		SSPPApplyTransitionOverrides(rule,
			resolvedResponse == SSPP_RESPONSE_STICK, positionAge, velocityLifetime, metadata);
	positionAge.xyz = contactCenter;
	if (resolvedResponse == SSPP_RESPONSE_SETTLE || resolvedResponse == SSPP_RESPONSE_STICK) {
		velocityLifetime.xyz = resolvedResponse == SSPP_RESPONSE_SETTLE && profile.MassPerArea > 0.0f ?
		                           float3(0, 0, 0) :
		                           impactVelocity;
		SSPPStorePersistentContact(reference, rule, metadata, positionAge, velocityLifetime);
		return;
	}

	if (!SSPPApplyContactMotion(resolvedResponse, hit, proposedPosition, impactVelocity, bouncedVelocity, normal,
			contactCenter, friction, stepTime, positionAge, velocityLifetime) ||
		!all(isfinite(positionAge)) || !all(isfinite(velocityLifetime))) {
		SSPPRecordInvalidRule();
		SSPPRouteFree(reference);
		return;
	}
	PositionAge[particleID] = positionAge;
	VelocityLifetime[particleID] = velocityLifetime;
	Metadata[particleID] = metadata;
	if (positionAge.w >= velocityLifetime.w) {
		STCount(ParticleAuxiliaryState[reference.ParticleID].FeaturePayloadID, 8);
		SSPPRouteFree(reference);
	} else if (metadata.x == inputSimulationProfile)
		KeepVisibleDynamic(reference, SSPPDispatchClass, metadata, positionAge, appearance, visibleClass);
	else
		SSPPRouteCurrentDynamic(reference, metadata, positionAge, appearance, visibleClass);
}

#if !defined(SSPP_RIBBON_SIMULATION)
[numthreads(64, 1, 1)] void SimulateMain(uint3 dispatchID : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (lane < SSPPCollisionDiagnosticCount)
		SSPPCollisionDiagnostics[lane] = 0u;
	if (lane == 0u)
		SSPPSurvivorCount = 0u;
	SSPPBeginRenderGroup(lane);
	uint visibleID;
	uint visibleClass;
	SimulateParticle(dispatchID, visibleID, visibleClass);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u) {
		SSPPSurvivorGranted = 0u;
		SSPPSurvivorBase = 0u;
		if (SSPPSurvivorCount != 0u)
			SSPPSurvivorGranted = SSPPReserveAppendBlock(Counters,
				SSPPOutputCounterBase + SSPPDispatchClass, SSPPListSegmentCapacity,
				SSPPSurvivorCount, SSPPSurvivorBase);
	}
	GroupMemoryBarrierWithGroupSync();
	if (SSPPSurvivorIndex != SSPP_INVALID_ID) {
		if (SSPPSurvivorIndex < SSPPSurvivorGranted)
			DynamicDestination[SSPPListAddress(SSPPDispatchClass, SSPPSurvivorBase + SSPPSurvivorIndex)] = SSPPSurvivorReference;
		else {
			SSPPRouteDynamic(SSPPSurvivorReference, SSPPDispatchClass);
			visibleClass = SSPP_INVALID_ID;
		}
	}
	if (visibleClass != SSPP_INVALID_ID && visibleID < SSPPCapacity)
		STCount(ParticleAuxiliaryState[visibleID].FeaturePayloadID, 7);
	SSPPAppendRenderGroup(lane, visibleID, visibleClass);
	if (lane < SSPPCollisionDiagnosticCount && SSPPCollisionDiagnostics[lane] != 0u)
		InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_COLLISION_QUERIES + lane], SSPPCollisionDiagnostics[lane]);
}

#else
groupshared uint RibbonAlive, RibbonOldMask;
[numthreads(32, 1, 1)] void RibbonMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	if (lane == 0u)
		RibbonOldMask = Counters[RibbonMeta(group.x)];
	GroupMemoryBarrierWithGroupSync();
	uint oldMask = RibbonOldMask;
	if (oldMask == 0u)
		return;  // uniform for the entire group
	for (uint d = lane; d < SSPPCollisionDiagnosticCount; d += 32u)
		SSPPCollisionDiagnostics[d] = 0u;
	if (lane == 0u)
		RibbonAlive = 0u;
	GroupMemoryBarrierWithGroupSync();
	uint id, visibleClass;
	SimulateParticle(uint3(group.x * 32u + lane, 0, 0), id, visibleClass);
	if (RibbonSurvived)
		InterlockedOr(RibbonAlive, 1u << lane);
	else if ((oldMask & (1u << lane)) != 0u) {
		uint owner = ParticleAuxiliaryState[RibbonParticleBase + group.x * 32u + lane].OwnerFeature;
		if (owner < SSPPRegisteredFeatureCount)
			InterlockedAdd(Counters[SSPPFeatureLiveCounterBase + owner], 0xffffffffu);
		InterlockedAdd(Counters[SSPPAllocatedCounter], 0xffffffffu);
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u)
		Counters[RibbonMeta(group.x)] = RibbonAlive;
	for (uint diagnostic = lane; diagnostic < SSPPCollisionDiagnosticCount; diagnostic += 32u)
		if (SSPPCollisionDiagnostics[diagnostic] != 0u)
			InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_COLLISION_QUERIES + diagnostic], SSPPCollisionDiagnostics[diagnostic]);
}
#endif
