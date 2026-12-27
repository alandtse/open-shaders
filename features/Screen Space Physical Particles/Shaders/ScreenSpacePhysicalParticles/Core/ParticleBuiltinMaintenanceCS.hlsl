#include "ScreenSpacePhysicalParticles/Core/Collision/ParticleCollisionFrame.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleForces.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleResting.hlsli"

static const uint SSPP_MAINTENANCE_NONE = 0u;
static const uint SSPP_MAINTENANCE_KEEP_UNTIL_LIFETIME = 1u;
static const uint SSPP_MAINTENANCE_DEBUG_WAKE = 2u;
static const uint SSPP_MAINTENANCE_DRAIN = 3u;
static const uint SSPP_MAINTENANCE_RESTING = 4u;

// Speed a woken particle leaves the surface at, in game units per second.
static const float SSPP_MAINTENANCE_WAKE_SPEED = 96.0f;
// Retirement pressure starts at this fraction of capacity and saturates this much above it; full pressure
// ages particles up to SSPP_MAINTENANCE_PRESSURE_RETIREMENT times faster.
static const float SSPP_MAINTENANCE_PRESSURE_ONSET = 0.65f;
static const float SSPP_MAINTENANCE_PRESSURE_SPAN = 0.30f;
static const float SSPP_MAINTENANCE_PRESSURE_RETIREMENT = 63.0f;

StructuredBuffer<SSPPParticleReference> PersistentInputArena : register(t0);
StructuredBuffer<uint4> ParticleMetadata : register(t1);
StructuredBuffer<SSPPSimulationProfile> SimulationProfiles : register(t2);
StructuredBuffer<float4> Appearance : register(t3);
StructuredBuffer<SSPPRouteDescriptor> MaintenanceRouteDescriptors : register(t7);
Texture2DArray<float> RadialDepth : register(t8);

#include "ScreenSpacePhysicalParticles/RadialCollision.hlsli"

RWStructuredBuffer<float4> PositionAge : register(u0);
RWStructuredBuffer<float4> VelocityLifetime : register(u1);
RWStructuredBuffer<SSPPParticleReference> PersistentDestinationArena : register(u2);
RWStructuredBuffer<SSPPParticleAuxState> WritableParticleAuxiliaryState : register(u3);
RWStructuredBuffer<float4> ContactData : register(u4);
RWStructuredBuffer<SSPPParticleReference> MaintenanceRouteArena : register(u5);
RWStructuredBuffer<uint> Counters : register(u7);

#include "ScreenSpacePhysicalParticles/Core/ParticleVisibility.hlsli"

groupshared uint MaintenanceKeepCount;
groupshared uint MaintenanceKeepBase;
groupshared uint MaintenanceKeepGranted;
groupshared uint MaintenanceKeepCapacity;
groupshared uint MaintenanceKeepOwnerFeature;
groupshared uint MaintenanceKeepDestinationValid;
groupshared uint MaintenanceRouteCount[SSPP_ROUTE_COUNT];
groupshared uint MaintenanceRouteBase[SSPP_ROUTE_COUNT];
groupshared uint MaintenanceRouteGranted[SSPP_ROUTE_COUNT];

void QueueMaintenanceRoute(
	uint routeID,
	uint particleID,
	uint slotGeneration)
{
	SSPPParticleReference outputReference;
	outputReference.ParticleID = particleID;
	outputReference.SlotGeneration = slotGeneration;
	if (routeID >= SSPP_ROUTE_COUNT) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
		routeID = SSPP_FREE_RETURN_ROUTE;
	}

	SSPPRouteDescriptor descriptor = MaintenanceRouteDescriptors[routeID];
	uint routeIndex = descriptor.Capacity;
	if (SSPPReserveBoundedCounter(
			Counters, descriptor.CounterOffset, descriptor.Capacity, routeIndex)) {
		MaintenanceRouteArena[descriptor.BaseOffset + routeIndex] = outputReference;
		return;
	}

	InterlockedAdd(
		Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_LIST_OVERFLOWS],
		1u);
	if (routeID != SSPP_FREE_RETURN_ROUTE && routeID != SSPP_QUARANTINE_ROUTE) {
		SSPPRouteDescriptor freeDescriptor =
			MaintenanceRouteDescriptors[SSPP_FREE_RETURN_ROUTE];
		uint freeIndex = freeDescriptor.Capacity;
		if (SSPPReserveBoundedCounter(
				Counters, freeDescriptor.CounterOffset, freeDescriptor.Capacity, freeIndex)) {
			MaintenanceRouteArena[freeDescriptor.BaseOffset + freeIndex] = outputReference;
			return;
		}
	}

	if (routeID == SSPP_QUARANTINE_ROUTE) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED],
			1u);
		return;
	}
	SSPPRouteDescriptor quarantine =
		MaintenanceRouteDescriptors[SSPP_QUARANTINE_ROUTE];
	uint quarantineIndex = quarantine.Capacity;
	if (SSPPReserveBoundedCounter(
			Counters, quarantine.CounterOffset, quarantine.Capacity, quarantineIndex)) {
		MaintenanceRouteArena[quarantine.BaseOffset + quarantineIndex] = outputReference;
	} else {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED],
			1u);
	}
}

uint MaintenanceDynamicRoute(uint simulationClass)
{
	if (simulationClass < SSPP_SIMULATION_CLASS_COUNT)
		return SSPP_DYNAMIC_ROUTE_BASE + simulationClass;
	InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase +
							SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
		1u);
	return SSPP_FREE_RETURN_ROUTE;
}

void CountStaleReference()
{
	InterlockedAdd(
		Counters[SSPPLifecycleDiagnosticsBase +
				 SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES],
		1u);
}

bool ValidatePersistentReference(
	SSPPParticleReference reference,
	out uint particleID,
	out SSPPParticleAuxState auxiliary)
{
	particleID = reference.ParticleID;
	auxiliary.OwnerFeature = 0u;
	auxiliary.FeaturePayloadID = 0u;
	auxiliary.LifecyclePhase = SSPP_LIFECYCLE_FREE;
	auxiliary.PersistentListID = SSPP_INVALID_ID;
	auxiliary.LastRouteEpoch = 0u;
	auxiliary.Flags = 0u;
	if (particleID >= SSPPCapacity || reference.SlotGeneration == 0u)
		return false;
	if (ParticleMetadata[particleID].w != reference.SlotGeneration)
		return false;
	auxiliary = WritableParticleAuxiliaryState[particleID];
	return auxiliary.LifecyclePhase == SSPP_LIFECYCLE_PERSISTENT &&
	       auxiliary.PersistentListID == SSPPMaintenanceList;
}

bool ClaimPersistentKeep(uint particleID)
{
	if (SSPPClaimRouteEpoch(
			WritableParticleAuxiliaryState, particleID, SSPPRouteEpoch))
		return true;
	InterlockedAdd(
		Counters[SSPPLifecycleDiagnosticsBase +
				 SSPP_LIFECYCLE_DIAGNOSTIC_DUPLICATE_ROUTES],
		1u);
	return false;
}

void RouteDebugWake(
	uint particleID,
	uint slotGeneration,
	uint4 metadata,
	float4 contact,
	out uint route)
{
	route = SSPP_FREE_RETURN_ROUTE;
	if (metadata.x >= SSPPSimulationProfileCount) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			1u);
		return;
	}
	SSPPSimulationProfile profile = SimulationProfiles[metadata.x];
	if (profile.SimulationClass >= SSPP_SIMULATION_CLASS_COUNT) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			1u);
		return;
	}

	float3 normal = SSPPSafeNormalize(contact.xyz, float3(0.0f, 0.0f, 1.0f));
	float angle = SSPPRandom01(
					  particleID,
					  SSPPRouteEpoch,
					  slotGeneration,
					  0u) *
	              Math::TAU;
	float sineValue = 0.0f;
	float cosineValue = 1.0f;
	sincos(angle, sineValue, cosineValue);
	float3 lateral = float3(cosineValue, sineValue, 0.0f);
	float3 wakeDirection = SSPPSafeNormalize(normal + lateral * 0.35f,
		float3(0.0f, 0.0f, 1.0f));
	float4 velocityLifetime = VelocityLifetime[particleID];
	velocityLifetime.xyz = wakeDirection * SSPP_MAINTENANCE_WAKE_SPEED;
	VelocityLifetime[particleID] = velocityLifetime;
	PositionAge[particleID].w = 0.0f;
	route = MaintenanceDynamicRoute(profile.SimulationClass);
}

struct SSPPMaintenanceDecision
{
	SSPPParticleReference Reference;
	SSPPParticleAuxState Auxiliary;
	float4 PositionAge;
	uint ParticleID;
	uint PendingRoute;
	bool Keep;
};

SSPPMaintenanceDecision EmptyMaintenanceDecision()
{
	SSPPMaintenanceDecision decision;
	decision.Reference.ParticleID = SSPP_INVALID_ID;
	decision.Reference.SlotGeneration = 0u;
	decision.ParticleID = SSPP_INVALID_ID;
	decision.Auxiliary.OwnerFeature = 0u;
	decision.Auxiliary.FeaturePayloadID = 0u;
	decision.Auxiliary.LifecyclePhase = SSPP_LIFECYCLE_FREE;
	decision.Auxiliary.PersistentListID = SSPP_INVALID_ID;
	decision.Auxiliary.LastRouteEpoch = 0u;
	decision.Auxiliary.Flags = 0u;
	decision.Keep = false;
	decision.PendingRoute = SSPP_INVALID_ID;
	decision.PositionAge = 0;
	return decision;
}

void InitializeMaintenanceGroup(uint groupIndex)
{
	if (groupIndex == 0u) {
		MaintenanceKeepCount = 0u;
		MaintenanceKeepBase = 0u;
		MaintenanceKeepGranted = 0u;
		MaintenanceKeepCapacity = 0u;
		MaintenanceKeepOwnerFeature = SSPP_INVALID_ID;
		MaintenanceKeepDestinationValid = 0u;
		SSPPRouteDescriptor descriptor = MaintenanceRouteDescriptors[SSPP_PERSISTENT_ROUTE_BASE + SSPPMaintenanceList];
		MaintenanceKeepCapacity = min(
			descriptor.Capacity, SSPPListSegmentCapacity);
		MaintenanceKeepOwnerFeature = descriptor.OwnerFeature;
		MaintenanceKeepDestinationValid =
			descriptor.DestinationKind == SSPP_ROUTE_DESTINATION_PERSISTENT &&
					descriptor.DestinationIndex == SSPPMaintenanceList ?
				1u :
				0u;
	}
	if (groupIndex < SSPP_ROUTE_COUNT) {
		MaintenanceRouteCount[groupIndex] = 0u;
		MaintenanceRouteBase[groupIndex] = 0u;
		MaintenanceRouteGranted[groupIndex] = 0u;
	}
	GroupMemoryBarrierWithGroupSync();
}

void AdvanceMaintenanceAge(inout SSPPMaintenanceDecision decision, float4 velocityLifetime, float elapsed)
{
	float effectiveElapsed = elapsed;
	if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_RESTING && elapsed > 0.0f) {
		float globalLoad = float(Counters[SSPPAllocatedCounter]) / max(float(SSPPCapacity), 1.0f);
		uint featureLimit = RestFeatureBudget > 0u ? min(RestFeatureBudget, SSPPCapacity) : SSPPCapacity;
		float featureLoad = MaintenanceKeepOwnerFeature < SSPPRegisteredFeatureCount ?
		                        float(Counters[SSPPFeatureLiveCounterBase + MaintenanceKeepOwnerFeature]) /
		                            max(float(featureLimit), 1.0f) :
		                        0.0f;
		float pressure = saturate((max(globalLoad, featureLoad) - SSPP_MAINTENANCE_PRESSURE_ONSET) / SSPP_MAINTENANCE_PRESSURE_SPAN);
		if (pressure > 0.0f) {
			float distanceWeight = 0.5f;
			if (RestRetireCenterRadius.w > 0.0f) {
				float2 offset = decision.PositionAge.xy - RestRetireCenterRadius.xy;
				distanceWeight = 0.25f + 0.75f * saturate(length(offset) / RestRetireCenterRadius.w);
			}
			float ageWeight = 0.25f + 0.75f * saturate(decision.PositionAge.w / max(velocityLifetime.w, EPSILON_AGE_WEIGHT_LIFETIME));
			effectiveElapsed = elapsed * (1.0f + SSPP_MAINTENANCE_PRESSURE_RETIREMENT * pressure * pressure * distanceWeight * ageWeight);
		}
	}
	decision.PositionAge.w = max(decision.PositionAge.w, 0.0f) + effectiveElapsed;
	if (SSPPMaintenancePolicy != SSPP_MAINTENANCE_RESTING ||
		velocityLifetime.w <= 0.0f || decision.PositionAge.w >= velocityLifetime.w ||
		ParticleMetadata[decision.ParticleID].x >= SSPPSimulationProfileCount)
		PositionAge[decision.ParticleID] = decision.PositionAge;
}

void DecideMaintenanceLifetime(inout SSPPMaintenanceDecision decision, inout float4 velocityLifetime, float elapsed)
{
	float lifetime = velocityLifetime.w;
	if (lifetime <= 0.0f || decision.PositionAge.w >= lifetime) {
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
	} else if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_KEEP_UNTIL_LIFETIME) {
		decision.Keep = true;
	} else if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_RESTING) {
		uint profileID = ParticleMetadata[decision.ParticleID].x;
		if (profileID >= SSPPSimulationProfileCount) {
			decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
		} else {
			SSPPSimulationProfile profile = SimulationProfiles[profileID];
			float4 contact = ContactData[decision.ParticleID];
			float4 previousContact = contact;
			float4 previousVelocity = velocityLifetime;
			float4 positionAge = decision.PositionAge;
			float radius = Appearance[decision.ParticleID].x;
			float3 supportNormal = SSPPSafeNormalize(contact.xyz, float3(0, 0, 1));
			float contactOffset = max(radius, 0) + max(profile.SurfaceOffset, 0);
			bool wake = contact.w != 1.0f && RadialSupportMissing(positionAge.xyz, supportNormal, contactOffset);
			bool alive = true;
			if (wake)
				velocityLifetime.xyz = 0;
			else
				alive = MaintainResting(positionAge, velocityLifetime, contact, profile,
					Appearance[decision.ParticleID].z, radius, elapsed, wake);
			decision.PositionAge = positionAge;
			PositionAge[decision.ParticleID] = decision.PositionAge;
			if (any(velocityLifetime != previousVelocity))
				VelocityLifetime[decision.ParticleID] = velocityLifetime;
			if (any(contact != previousContact))
				ContactData[decision.ParticleID] = contact;
			if (!alive)
				decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
			else if (wake)
				decision.PendingRoute = MaintenanceDynamicRoute(profile.SimulationClass);
			else
				decision.Keep = true;
		}
	} else if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_DEBUG_WAKE) {
		float wakeAge = min(1.0f, lifetime * 0.5f);
		if (decision.PositionAge.w >= wakeAge) {
			uint route;
			RouteDebugWake(
				decision.ParticleID,
				decision.Reference.SlotGeneration,
				ParticleMetadata[decision.ParticleID],
				ContactData[decision.ParticleID], route);
			decision.PendingRoute = route;
		} else {
			decision.Keep = true;
		}
	} else {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
	}
}

SSPPMaintenanceDecision EvaluateMaintenanceParticle(uint listIndex, uint particleCount)
{
	SSPPMaintenanceDecision decision = EmptyMaintenanceDecision();
	if (listIndex >= particleCount)
		return decision;
	decision.Reference = PersistentInputArena[SSPPListAddress(SSPPMaintenanceList, listIndex)];
	uint particleID = SSPP_INVALID_ID;
	SSPPParticleAuxState auxiliary;
	auxiliary.OwnerFeature = 0u;
	auxiliary.FeaturePayloadID = 0u;
	auxiliary.LifecyclePhase = SSPP_LIFECYCLE_FREE;
	auxiliary.PersistentListID = SSPP_INVALID_ID;
	auxiliary.LastRouteEpoch = 0u;
	auxiliary.Flags = 0u;
	if (!ValidatePersistentReference(decision.Reference, particleID, auxiliary)) {
		CountStaleReference();
		return decision;
	}
	decision.ParticleID = particleID;
	decision.Auxiliary = auxiliary;
	if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_DRAIN) {
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
		return decision;
	}
	decision.PositionAge = PositionAge[decision.ParticleID];
	float4 velocityLifetime = VelocityLifetime[decision.ParticleID];
	float elapsed = max(SSPPMaintenanceElapsed, 0.0f);
	if (!all(isfinite(decision.PositionAge)) || !all(isfinite(velocityLifetime)) ||
		!isfinite(elapsed)) {
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
		return decision;
	}
	if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_NONE) {
		decision.Keep = true;
		return decision;
	}
	if (SSPPMaintenancePolicy == SSPP_MAINTENANCE_RESTING &&
		RestRetireCenterRadius.w > 0.0f &&
		dot(decision.PositionAge.xy - RestRetireCenterRadius.xy,
			decision.PositionAge.xy - RestRetireCenterRadius.xy) >
			RestRetireCenterRadius.w * RestRetireCenterRadius.w) {
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
		return decision;
	}
	AdvanceMaintenanceAge(decision, velocityLifetime, elapsed);
	DecideMaintenanceLifetime(decision, velocityLifetime, elapsed);
	return decision;
}

void ValidateMaintenanceKeep(inout SSPPMaintenanceDecision decision)
{
	if (decision.Keep && (MaintenanceKeepDestinationValid == 0u ||
							 decision.Auxiliary.OwnerFeature != MaintenanceKeepOwnerFeature)) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
		decision.PendingRoute = SSPP_FREE_RETURN_ROUTE;
		decision.Keep = false;
	}
}

void ApplyMaintenanceForce(inout SSPPMaintenanceDecision decision)
{
	if (decision.Keep && SSPPMaintenancePolicy != SSPP_MAINTENANCE_RESTING && SSPPForceEnabled != 0u) {
		uint profileID = ParticleMetadata[decision.ParticleID].x;
		if (profileID < SSPPSimulationProfileCount) {
			SSPPSimulationProfile profile = SimulationProfiles[profileID];
			float3 velocity = VelocityLifetime[decision.ParticleID].xyz;
			bool wake = SSPPTryWakeFromAir(decision.PositionAge.xyz, ContactData[decision.ParticleID].xyz,
				SSPPMaintenanceElapsed, profile, profile.SettleSpeed, 0.35f, velocity);
			if (profile.MassPerArea > 0.0f && profile.MaterialDensity > 0.0f)
				VelocityLifetime[decision.ParticleID].xyz = velocity;
			if (wake) {
				decision.PendingRoute = MaintenanceDynamicRoute(profile.SimulationClass);
				decision.Keep = false;
			}
		}
	}
}

void CommitMaintenanceDecision(SSPPMaintenanceDecision decision, uint groupIndex, uint destinationParity)
{
	uint localRouteIndex = 0u;
	if (decision.PendingRoute != SSPP_INVALID_ID)
		InterlockedAdd(MaintenanceRouteCount[decision.PendingRoute], 1u, localRouteIndex);
	uint localKeepIndex = 0u;
	if (decision.Keep)
		InterlockedAdd(MaintenanceKeepCount, 1u, localKeepIndex);
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex < SSPP_ROUTE_COUNT) {
		if (MaintenanceRouteCount[groupIndex] != 0u) {
			SSPPRouteDescriptor route = MaintenanceRouteDescriptors[groupIndex];
			uint baseIndex;
			MaintenanceRouteGranted[groupIndex] = SSPPReserveBoundedBlock(
				Counters, route.CounterOffset, route.Capacity,
				MaintenanceRouteCount[groupIndex], baseIndex);
			MaintenanceRouteBase[groupIndex] = route.BaseOffset + baseIndex;
		}
	}
	if (groupIndex == 0u) {
		uint destinationCounterBase = destinationParity != 0u ?
		                                  SSPPPersistentCounterBaseB :
		                                  SSPPPersistentCounterBaseA;
		MaintenanceKeepGranted = SSPPReserveAppendBlock(
			Counters,
			destinationCounterBase + SSPPMaintenanceList,
			MaintenanceKeepCapacity,
			MaintenanceKeepCount,
			MaintenanceKeepBase);
		if (MaintenanceKeepGranted != 0u) {
			InterlockedAdd(
				Counters[SSPPLifecycleDiagnosticsBase +
						 SSPP_LIFECYCLE_DIAGNOSTIC_PERSISTENT_TRANSITIONS +
						 SSPPMaintenanceList],
				MaintenanceKeepGranted);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (decision.PendingRoute != SSPP_INVALID_ID) {
		if (localRouteIndex < MaintenanceRouteGranted[decision.PendingRoute])
			MaintenanceRouteArena[MaintenanceRouteBase[decision.PendingRoute] + localRouteIndex] = decision.Reference;
		else
			QueueMaintenanceRoute(decision.PendingRoute, decision.ParticleID, decision.Reference.SlotGeneration);
	}
	uint visibleClass = SSPP_INVALID_ID;
	if (decision.Keep && localKeepIndex < MaintenanceKeepGranted) {
		PersistentDestinationArena[SSPPListAddress(
			SSPPMaintenanceList,
			MaintenanceKeepBase + localKeepIndex)] = decision.Reference;
		visibleClass = SSPPVisibleRenderClass(
			ParticleMetadata[decision.ParticleID].y, decision.PositionAge, Appearance[decision.ParticleID]);
	} else if (decision.Keep) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_LIST_OVERFLOWS], 1u);
		WritableParticleAuxiliaryState[decision.ParticleID].LifecyclePhase =
			SSPP_LIFECYCLE_QUARANTINED;
		WritableParticleAuxiliaryState[decision.ParticleID].PersistentListID = SSPP_INVALID_ID;
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED],
			1u);
	}
	SSPPAppendRenderGroup(groupIndex, decision.ParticleID, visibleClass);
}

[numthreads(SSPP_BUILTIN_MAINTENANCE_THREADS, 1, 1)] void MaintainMain(
	uint3 dispatchID : SV_DispatchThreadID,
	uint groupIndex : SV_GroupIndex) {
	SSPPBeginRenderGroup(groupIndex);
	// Uniform guard must precede all GroupMemoryBarrierWithGroupSync calls.
	if (SSPPMaintenanceList >= SSPPRegisteredPersistentListCount ||
		SSPPMaintenanceList >= SSPP_MAX_PERSISTENT_LISTS)
		return;

	InitializeMaintenanceGroup(groupIndex);

	uint destinationParity =
		(SSPPPersistentDestinationParityMask >> SSPPMaintenanceList) & 1u;
	uint inputParity = destinationParity ^ 1u;
	uint counterBase = inputParity != 0u ?
	                       SSPPPersistentCounterBaseB :
	                       SSPPPersistentCounterBaseA;
	uint particleCount = min(
		Counters[counterBase + SSPPMaintenanceList],
		SSPPListSegmentCapacity);
	SSPPMaintenanceDecision decision = EvaluateMaintenanceParticle(dispatchID.x, particleCount);

	ValidateMaintenanceKeep(decision);
	ApplyMaintenanceForce(decision);
	if (decision.Keep)
		decision.Keep = ClaimPersistentKeep(decision.ParticleID);

	CommitMaintenanceDecision(decision, groupIndex, destinationParity);
}
