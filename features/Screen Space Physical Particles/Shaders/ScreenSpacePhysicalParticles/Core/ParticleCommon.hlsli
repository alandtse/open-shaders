#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_CORE_COMMON_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_CORE_COMMON_INCLUDED

#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleMarkers.hlsli"

// Mirrors ParticleTypes.h and ParticleRuntime frame records; preserve field order and layout.
static const uint SSPP_INVALID_ID = 4294967295u;  // 0xFFFFFFFF
static const uint SSPP_EXIT_RIBBON_POINT = 1u;

static const uint SSPP_SIMULATION_NO_COLLISION = 0u;
static const uint SSPP_SIMULATION_WORLD_WATER = 2u;
static const uint SSPP_SIMULATION_CLASS_COUNT = 4u;
static const uint SSPP_MAX_NEWBORN_INITIALIZERS = 8u;
static const uint SSPP_MAX_FEATURES = 32u;

static const uint SSPP_RENDER_CULL_FRUSTUM = 1u << 0u;
static const uint SSPP_RENDER_CULL_DISTANCE = 1u << 1u;

static const uint SSPP_LIFECYCLE_FREE = 0u;
static const uint SSPP_LIFECYCLE_RESERVED = 1u;
static const uint SSPP_LIFECYCLE_DYNAMIC = 2u;
static const uint SSPP_LIFECYCLE_PERSISTENT = 3u;
static const uint SSPP_LIFECYCLE_PENDING_FREE = 4u;
static const uint SSPP_LIFECYCLE_RECYCLING = 5u;
static const uint SSPP_LIFECYCLE_QUARANTINED = 6u;

static const uint SSPP_MAX_PERSISTENT_LISTS = 8u;
static const uint SSPP_MAX_EVENT_ROUTES = 8u;
static const uint SSPP_DYNAMIC_ROUTE_BASE = 0u;
static const uint SSPP_PERSISTENT_ROUTE_BASE = 4u;
static const uint SSPP_FREE_RETURN_ROUTE = 12u;
static const uint SSPP_QUARANTINE_ROUTE = 13u;
static const uint SSPP_ROUTE_COUNT = 14u;
static const uint SSPP_TRANSITION_THREADS = 256u;
static const uint SSPP_BUILTIN_MAINTENANCE_THREADS = 64u;

static const uint SSPP_ROUTE_DESTINATION_DYNAMIC = 0u;
static const uint SSPP_ROUTE_DESTINATION_PERSISTENT = 1u;
static const uint SSPP_ROUTE_DESTINATION_QUARANTINE = 3u;

static const uint SSPP_DISTRIBUTION_CONSTANT = 0u;
static const uint SSPP_DISTRIBUTION_UNIFORM = 1u;
static const uint SSPP_DISTRIBUTION_NORMAL = 2u;
static const uint SSPP_DISTRIBUTION_BIAS_LOW = 3u;
static const uint SSPP_DISTRIBUTION_BIAS_HIGH = 4u;

static const uint SSPP_TRAJECTORY_PERCENTILE_HEAVY_TAIL_COUPLED = 1u;

static const uint SSPP_PLACEMENT_DIRECT = 0u;

static const uint SSPP_EMITTER_SHAPE_BOX = 1u;
static const uint SSPP_EMITTER_SHAPE_CANOPY = 2u;
static const uint SSPP_EMITTER_SHAPE_VIEW_SECTOR = 3u;

static const uint SSPP_COLLISION_WORLD_SOLID = 1u << 0u;
static const uint SSPP_COLLISION_WATER = 1u << 1u;
static const uint SSPP_COLLISION_PLAYER = 1u << 2u;
static const uint SSPP_COLLISION_VEGETATION = 1u << 3u;

static const uint SSPP_QUERY_RADIAL_DEPTH = 1u << 0u;
static const uint SSPP_QUERY_SOLID_HEIGHT = 1u << 1u;
static const uint SSPP_QUERY_OVERHEAD_HEIGHT = 1u << 4u;
static const uint SSPP_QUERY_WATER_HEIGHT = 1u << 2u;

static const uint SSPP_RESPONSE_IGNORE = 0u;
static const uint SSPP_RESPONSE_BOUNCE = 1u;
static const uint SSPP_RESPONSE_SLIDE = 2u;
static const uint SSPP_RESPONSE_SETTLE = 3u;
static const uint SSPP_RESPONSE_STICK = 4u;
static const uint SSPP_RESPONSE_KILL = 5u;
static const uint SSPP_RESPONSE_EMIT_EVENT_AND_KILL = 6u;
static const uint SSPP_COLLISION_RULE_RESET_AGE = 1u << 0u;
static const uint SSPP_COLLISION_RULE_SETTLE_NORMAL_SPEED = 1u << 2u;

static const uint SSPP_DIAGNOSTIC_BURST_REQUESTS = 0u;
static const uint SSPP_DIAGNOSTIC_REQUESTED_PARTICLES = 1u;
static const uint SSPP_DIAGNOSTIC_GRANTED_PARTICLES = 2u;
static const uint SSPP_DIAGNOSTIC_DROPPED_PARTICLES = 3u;
static const uint SSPP_DIAGNOSTIC_RECYCLED_PARTICLES = 4u;
static const uint SSPP_DIAGNOSTIC_INVALID_PROFILES = 5u;
static const uint SSPP_DIAGNOSTIC_LIST_OVERFLOWS = 6u;
static const uint SSPP_DIAGNOSTIC_EVENT_OVERFLOWS = 7u;
static const uint SSPP_DIAGNOSTIC_COLLISION_QUERIES = 8u;
static const uint SSPP_DIAGNOSTIC_COLLISION_HITS = 11u;
static const uint SSPP_DIAGNOSTIC_COLLISION_RESPONSES = 14u;
static const uint SSPP_DIAGNOSTIC_INVALID_COLLISION_RULES = 21u;

struct SSPPScalarDistribution
{
	float2 Range;
	uint Type;
	float Shape;
};

struct SSPPSimulationProfile
{
	float3 Acceleration;
	float Drag;

	float Restitution;
	float Friction;
	float SettleSpeed;
	float SurfaceOffset;

	uint CollisionMask;
	uint QueryPolicy;
	uint SimulationClass;
	uint ResponseTableOffset;

	float AerodynamicDragCoefficient;
	float MassPerArea;
	float MaterialDensity;
	float PlateResponse;
	float FlutterStrength;
	float FlutterFrequency;
	float AerodynamicVariation;
	float TurbulenceAcceleration;

	float4 SphericalCenterStrength[2];
	float2 SphericalDecay;
	uint SphericalCount;
	float FallSpeed;
	float3 LinearDragDiagonal;
	float WindInfluence;
	float4 LinearDragOffDiagonal;
};

static const uint SSPP_QUERY_ACTOR_CAPSULES = 1u << 5u;
static const uint SSPP_COLLISION_RULE_BOUNCE_UNPAINTABLE = 1u << 5u;

struct SSPPCollisionRule
{
	uint Response;
	uint DestinationListID;
	uint NextSimulationProfileID;
	uint RenderClassIDPad;

	uint EventRoute;
	uint EventPayloadID;
	float RestitutionOverride;
	float FrictionOverride;

	float MinimumParticleAge;
	float CollisionRadiusScale;
	float SeparationOffset;
	float MinimumSettleNormalZ;

	float NextLifetimeOverride;
	uint Flags;
	float MaximumNormalSpeed;
	float MaximumTangentSpeed;
};

struct SSPPParticleTemplate
{
	uint SimulationProfile;
	uint RenderClass;
	uint Pad0;
	uint LifecyclePhase;

	uint PersistentListID;
	uint CustomInitialization;
	uint SpawnPlacement;
	uint Flags;
};

struct SSPPParticleFeature
{
	uint MaximumLiveParticles;
	uint3 Pad;
};

struct SSPPBurstRequest
{
	float3 Origin;
	float Strength;

	float3 Forward;
	uint Seed;

	float3 Right;
	uint Count;

	float3 Vertical;
	uint ParticleTemplate;

	SSPPScalarDistribution InitialSpeed;
	SSPPScalarDistribution HorizontalAngleDegrees;
	SSPPScalarDistribution VerticalAngleDegrees;
	SSPPScalarDistribution Lifetime;
	SSPPScalarDistribution Radius;
	SSPPScalarDistribution Opacity;

	float GeneralScalar;
	uint Priority;
	uint PayloadID;
	uint OwnerFeature;
	uint Flags;
	uint TrajectoryPolicy;
	float EmissionStartPhase;
	float EmissionSpan;

	float3 SpawnBoundsMin;
	uint SpawnShape;

	float3 SpawnBoundsMax;
	uint SpawnPlacement;

	float4 ShapeParameters;
};

struct SSPPEmissionChunk
{
	uint RequestIndex;
	uint FreeBase;
	uint FirstOrdinal;
	uint Count;

	uint SimulationClass;
	uint PersistentListID;
	uint CustomInitialization;
	uint Flags;
};

struct SSPPParticleReference
{
	uint ParticleID;
	uint SlotGeneration;
};

struct SSPPParticleAuxState
{
	uint OwnerFeature;
	uint FeaturePayloadID;

	uint LifecyclePhase;
	uint PersistentListID;
	uint LastRouteEpoch;
	uint Flags;
};

struct SSPPRouteDescriptor
{
	uint BaseOffset;
	uint Capacity;
	uint CounterOffset;
	uint DestinationKind;

	uint DestinationIndex;
	uint OwnerFeature;
	uint Flags;
	uint Pad;
};

struct SSPPParticleExitEvent
{
	float3 Position;
	float Radius;

	float3 Velocity;
	float Amount;

	float3 SurfaceNormal;
	float FeatureScalar;

	uint EventRoute;
	uint EventPayloadID;
	uint CollisionChannel;
	float Variation;

	float2 SurfaceUV;
	float2 SurfaceFootprint;
	uint SurfaceSlot;
	uint SurfaceGeneration;
	uint2 SurfacePad;  // x: SSPP_EXIT_* flags.
};

struct SSPPRenderClass
{
	uint Enabled;
	uint VertexCountPerInstance;
	uint StartVertexLocation;
	uint PreparationThreads;

	float CullRadiusScale;
	float MaximumDistance;
	uint CullingFlags;
	uint FlatDraw;
};

// Exact mirror of ParticleRuntime::FrameConstants.
cbuffer SSPPFrameConstants : register(b0)
{
	uint SSPPCapacity;
	uint SSPPListSegmentCapacity;
	uint SSPPInputCounterBase;
	uint SSPPOutputCounterBase;

	uint SSPPDispatchClass;
	uint SSPPPersistentRebuildMask;
	uint SSPPSimulationProfileCount;
	uint SSPPParticleTemplateCount;

	float SSPPDeltaTime;
	uint SSPPRenderClassCount;
	uint SSPPRenderCounterBase;
	uint SSPPFrameCulledCounter;

	uint SSPPFreeTopCounter;
	uint SSPPAllocatedCounter;
	uint SSPPHighWaterCounter;
	uint SSPPDiagnosticsBase;

	uint SSPPRegisteredFeatureCount;
	uint SSPPFeatureLiveCounterBase;
	uint SSPPFeatureRequestedCounterBase;
	uint SSPPFeatureGrantedCounterBase;

	uint SSPPFeatureDroppedCounterBase;
	uint SSPPFeatureBudgetClampedCounterBase;
	uint2 SSPPFeatureCounterPad;
};

// Exact 64-byte mirror of ParticleRuntime::LifecycleFrameConstants at b3.
cbuffer SSPPLifecycleFrameConstants : register(b3)
{
	uint SSPPRouteCounterBase;
	uint SSPPEventCountCounter;
	uint SSPPEventCapacity;
	uint SSPPRouteEpoch;

	uint SSPPPersistentCounterBaseA;
	uint SSPPPersistentCounterBaseB;
	uint SSPPPersistentDestinationParityMask;
	uint SSPPRegisteredPersistentListCount;

	uint SSPPEventsProducedCounterBase;
	uint SSPPEventsConsumedCounterBase;
	uint SSPPLifecycleDiagnosticsBase;
	uint SSPPDispatchRoute;

	uint SSPPMaintenanceList;
	uint SSPPMaintenancePolicy;
	float SSPPMaintenanceElapsed;
	uint SSPPRetiringOwnerFeature;
};

static const uint SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES = 0u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_DUPLICATE_ROUTES = 1u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS = 2u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED = 3u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_FREE_RETURNS = 4u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_MAINTENANCE_RUNS = 5u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_DYNAMIC_TRANSITIONS = 6u;
static const uint SSPP_LIFECYCLE_DIAGNOSTIC_PERSISTENT_TRANSITIONS = 10u;

// Exact 16-byte mirror of ParticleRuntime::RenderFrameConstants at b5.
cbuffer SSPPRenderFrameConstants : register(b5)
{
	uint SSPPRenderDiagnosticsBase;
	uint SSPPRegisteredRenderClassCount;
	uint SSPPRenderClassCapacity;
	uint SSPPRenderIndexBase;
};

static const uint SSPP_RENDER_DIAGNOSTIC_CANDIDATES = 0u;
static const uint SSPP_RENDER_DIAGNOSTIC_FRUSTUM_CULLED = 1u;
static const uint SSPP_RENDER_DIAGNOSTIC_DISTANCE_CULLED = 2u;
static const uint SSPP_RENDER_DIAGNOSTIC_DISABLED_OR_MISSING = 3u;
static const uint SSPP_RENDER_DIAGNOSTIC_INVALID_CLASS = 4u;
static const uint SSPP_RENDER_DIAGNOSTIC_STALE_REFERENCES = 5u;
static const uint SSPP_RENDER_DIAGNOSTIC_BIN_OVERFLOWS = 6u;
static const uint SSPP_RENDER_DIAGNOSTIC_COUNT = 7u;

float SSPPRandom01(uint seed, uint particleOrdinal, uint generation, uint stream)
{
	uint value = seed;
	value ^= particleOrdinal * 2654435769u;  // 0x9E3779B9
	value ^= generation * 2246822507u;       // 0x85EBCA6B
	value ^= stream * 3266489909u;           // 0xC2B2AE35
	return (float)(Random::lowbias32(value) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

float SSPPSampleDistribution(
	SSPPScalarDistribution distribution,
	uint seed,
	uint particleOrdinal,
	uint generation,
	uint stream)
{
	if (distribution.Type == SSPP_DISTRIBUTION_CONSTANT)
		return distribution.Range.x;

	float sample = SSPPRandom01(seed, particleOrdinal, generation, stream * 4u);
	if (distribution.Type == SSPP_DISTRIBUTION_NORMAL) {
		sample = (sample +
					 SSPPRandom01(seed, particleOrdinal, generation, stream * 4u + 1u) +
					 SSPPRandom01(seed, particleOrdinal, generation, stream * 4u + 2u) +
					 SSPPRandom01(seed, particleOrdinal, generation, stream * 4u + 3u)) *
		         0.25f;
	} else if (distribution.Type == SSPP_DISTRIBUTION_BIAS_LOW) {
		sample = pow(sample, 1.0f + max(distribution.Shape, 0.0f));
	} else if (distribution.Type == SSPP_DISTRIBUTION_BIAS_HIGH) {
		sample = 1.0f - pow(1.0f - sample, 1.0f + max(distribution.Shape, 0.0f));
	}

	return lerp(distribution.Range.x, distribution.Range.y, saturate(sample));
}

float3 SSPPSafeNormalize(float3 value, float3 fallback)
{
	float lengthSquared = dot(value, value);
	return lengthSquared > EPSILON_DIVISION_FINE ? value * rsqrt(lengthSquared) : fallback;
}

bool SSPPReferenceInRange(SSPPParticleReference reference)
{
	return reference.ParticleID < SSPPCapacity && reference.SlotGeneration != 0u;
}

bool SSPPParticleIsStale(SSPPParticleReference reference, uint4 metadata, SSPPParticleAuxState auxiliary)
{
	return metadata.w != reference.SlotGeneration ||
	       auxiliary.LifecyclePhase == SSPP_LIFECYCLE_FREE ||
	       auxiliary.LifecyclePhase == SSPP_LIFECYCLE_RECYCLING ||
	       auxiliary.LifecyclePhase == SSPP_LIFECYCLE_QUARANTINED;
}

uint SSPPListAddress(uint listID, uint listIndex)
{
	return listID * SSPPListSegmentCapacity + listIndex;
}

uint SSPPNextGeneration(uint generation)
{
	uint next = generation + 1u;
	return next == 0u ? 1u : next;
}

bool SSPPReserveBoundedCounter(
	RWStructuredBuffer<uint> counters,
	uint counterIndex,
	uint limit,
	out uint reservedIndex)
{
	reservedIndex = limit;
	uint observed = counters[counterIndex];
	[allow_uav_condition] while (observed < limit)
	{
		uint original;
		InterlockedCompareExchange(counters[counterIndex], observed, observed + 1u, original);
		if (original == observed) {
			reservedIndex = observed;
			return true;
		}
		observed = original;
	}
	return false;
}

uint SSPPReserveBoundedBlock(
	RWStructuredBuffer<uint> counters,
	uint counterIndex,
	uint limit,
	uint requested,
	out uint reservationBase)
{
	reservationBase = limit;
	uint observed = counters[counterIndex];
	[allow_uav_condition] while (requested != 0u && observed < limit)
	{
		uint granted = min(requested, limit - observed);
		uint original;
		InterlockedCompareExchange(
			counters[counterIndex], observed, observed + granted, original);
		if (original == observed) {
			reservationBase = observed;
			return granted;
		}
		observed = original;
	}
	return 0u;
}

// Consumers must wait for dispatch completion; concurrent removal and uint wrap are forbidden.
uint SSPPReserveAppendBlock(RWStructuredBuffer<uint> counters, uint counterIndex,
	uint limit, uint requested, out uint reservationBase)
{
	InterlockedAdd(counters[counterIndex], requested, reservationBase);
	uint granted = min(requested, limit - min(reservationBase, limit));
	uint rejected = requested - granted;
	if (rejected != 0u)
		InterlockedAdd(counters[counterIndex], 0u - rejected);
	return granted;
}

uint SSPPDecrementBoundedCounter(
	RWStructuredBuffer<uint> counters,
	uint counterIndex,
	uint requested)
{
	uint observed = counters[counterIndex];
	[allow_uav_condition] while (requested != 0u && observed != 0u)
	{
		uint decrement = min(requested, observed);
		uint original;
		InterlockedCompareExchange(
			counters[counterIndex], observed, observed - decrement, original);
		if (original == observed)
			return decrement;
		observed = original;
	}
	return 0u;
}

bool SSPPClaimRouteEpoch(
	RWStructuredBuffer<SSPPParticleAuxState> auxiliaryState,
	uint particleID,
	uint routeEpoch)
{
	uint observed = auxiliaryState[particleID].LastRouteEpoch;
	[allow_uav_condition] while (observed != routeEpoch)
	{
		uint original;
		InterlockedCompareExchange(
			auxiliaryState[particleID].LastRouteEpoch, observed, routeEpoch, original);
		if (original == observed)
			return true;
		observed = original;
	}
	return false;
}

bool SSPPTryAppendRoute(
	RWStructuredBuffer<SSPPParticleReference> routeArena,
	RWStructuredBuffer<uint> counters,
	SSPPRouteDescriptor descriptor,
	SSPPParticleReference reference)
{
	uint routeIndex = 0u;
	InterlockedAdd(counters[descriptor.CounterOffset], 1u, routeIndex);
	bool accepted = routeIndex < descriptor.Capacity;
	if (accepted) {
		routeArena[descriptor.BaseOffset + routeIndex] = reference;
	} else {
		InterlockedAdd(
			counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_LIST_OVERFLOWS], 1u);
	}
	return accepted;
}

#endif
