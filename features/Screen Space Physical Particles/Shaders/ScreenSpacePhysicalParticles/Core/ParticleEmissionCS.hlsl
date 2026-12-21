#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleEmitterCommon.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleSpawnShape.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleSpawnOcclusion.hlsli"

StructuredBuffer<SSPPBurstRequest> FrameRequests : register(t0);
StructuredBuffer<SSPPEmissionChunk> EmissionChunks : register(t1);
StructuredBuffer<uint> FreeIDs : register(t2);
StructuredBuffer<SSPPParticleTemplate> ParticleTemplates : register(t3);
StructuredBuffer<SSPPRouteDescriptor> RouteDescriptors : register(t7);

RWStructuredBuffer<float4> PositionAge : register(u0);
RWStructuredBuffer<float4> VelocityLifetime : register(u1);
RWStructuredBuffer<float4> Appearance : register(u2);
RWStructuredBuffer<uint4> Metadata : register(u3);
RWStructuredBuffer<float4> ContactData : register(u4);
RWStructuredBuffer<SSPPParticleReference> OutputRouteArena : register(u5);
RWStructuredBuffer<SSPPParticleAuxState> ParticleAuxiliaryState : register(u6);
RWStructuredBuffer<uint> Counters : register(u7);

#include "ScreenSpacePhysicalParticles/Core/SnowActivity.hlsli"
#if defined(SSPP_SNOW_TRANSPORT)
#	include "PhysicalSnow/SnowTransport.hlsli"
#	include "PhysicalSnow/SnowPowder.hlsli"
#endif
static const float SSPP_TRAJECTORY_NORMAL_PERCENTILE = 1.90f;
static const float SSPP_TRAJECTORY_UNIFORM_PERCENTILE = 2.05f;
static const float SSPP_TRANSPORT_ELEVATED_WIND_HEIGHT = 36.0f;
static const uint SSPP_TRANSPORT_INVALID_REASON = 14u;
static const uint SSPP_TRANSPORT_SUPPLY_STREAM = 51u;
static const uint SSPP_TRANSPORT_GRAIN_STREAM = 47u;

groupshared float3 GroupForward;
groupshared float3 GroupRight;
groupshared float3 GroupVertical;
groupshared float3 GroupSpawnBoundsMin;
groupshared float3 GroupSpawnBoundsMax;

float2 SSPPSampleStandardNormalPair(
	uint seed,
	uint particleOrdinal,
	uint generation,
	uint streamBase)
{
	float u1 = max(
		SSPPRandom01(seed, particleOrdinal, generation, streamBase),
		EPSILON_LOG_INPUT);
	float u2 = SSPPRandom01(seed, particleOrdinal, generation, streamBase + 1u);
	float radius = sqrt(-2.0f * log(u1));
	float angle = Math::TAU * u2;
	float sine;
	float cosine;
	sincos(angle, sine, cosine);
	return radius * float2(cosine, sine);
}

float SSPPSampleHeavyTailShape(
	SSPPScalarDistribution distribution,
	uint seed,
	uint particleOrdinal,
	uint generation,
	uint propertyIndex)
{
	if (distribution.Type == SSPP_DISTRIBUTION_CONSTANT)
		return 0.0f;

	uint streamBase = 32u + propertyIndex * 8u;
	float shape = 0.0f;
	if (distribution.Type == SSPP_DISTRIBUTION_UNIFORM) {
		shape = (SSPPRandom01(
					 seed, particleOrdinal, generation, streamBase) -
					0.5f) *
		        (2.0f * SSPP_TRAJECTORY_NORMAL_PERCENTILE / 0.90f);
	} else {
		float2 gaussian = SSPPSampleStandardNormalPair(
			seed, particleOrdinal, generation, streamBase);
		if (distribution.Type == SSPP_DISTRIBUTION_NORMAL) {
			shape = gaussian.x;
		} else if (distribution.Type == SSPP_DISTRIBUTION_BIAS_LOW ||
				   distribution.Type == SSPP_DISTRIBUTION_BIAS_HIGH) {
			static const float skew = 0.70f;
			float skewed = skew * abs(gaussian.x) +
			               sqrt(1.0f - skew * skew) * gaussian.y;
			shape = distribution.Type == SSPP_DISTRIBUTION_BIAS_LOW ? -skewed : skewed;
		} else {
			shape = (SSPPRandom01(
						 seed, particleOrdinal, generation, streamBase) -
						0.5f) *
			        (2.0f * SSPP_TRAJECTORY_NORMAL_PERCENTILE / 0.90f);
		}
	}

	float component = SSPPRandom01(
		seed, particleOrdinal, generation, streamBase + 2u);
	shape *= component < 0.85f ? 1.0f : (component < 0.97f ? 1.8f : 3.0f);
	return clamp(shape, -8.0f, 8.0f);
}

float SSPPMapHeavyTailRange(SSPPScalarDistribution distribution, float shape)
{
	if (distribution.Type == SSPP_DISTRIBUTION_CONSTANT)
		return distribution.Range.x;
	float center = (distribution.Range.x + distribution.Range.y) * 0.5f;
	float halfRange = (distribution.Range.y - distribution.Range.x) * 0.5f;
	float percentile = distribution.Type == SSPP_DISTRIBUTION_UNIFORM ?
	                       SSPP_TRAJECTORY_UNIFORM_PERCENTILE :
	                       SSPP_TRAJECTORY_NORMAL_PERCENTILE;
	return center + halfRange * shape / percentile;
}

float3 BuildEmissionDirection(
	uint trajectoryPolicy,
	float3 forward,
	float3 right,
	float3 vertical,
	float horizontalDegrees,
	float verticalDegrees)
{
	if (trajectoryPolicy == SSPP_TRAJECTORY_PERCENTILE_HEAVY_TAIL_COUPLED) {
		float horizontalAngle = radians(clamp(horizontalDegrees, -80.0f, 80.0f));
		float verticalAngle = radians(clamp(verticalDegrees, -80.0f, 80.0f));
		return SSPPSafeNormalize(
			forward + right * tan(horizontalAngle) + vertical * tan(verticalAngle),
			forward);
	}

	float horizontalSine;
	float horizontalCosine;
	float verticalSine;
	float verticalCosine;
	sincos(radians(horizontalDegrees), horizontalSine, horizontalCosine);
	sincos(radians(verticalDegrees), verticalSine, verticalCosine);
	float3 horizontalDirection =
		forward * horizontalCosine + right * horizontalSine;
	return SSPPSafeNormalize(
		horizontalDirection * verticalCosine + vertical * verticalSine,
		forward);
}

bool AppendEmissionRoute(uint routeID, SSPPParticleReference reference)
{
	if (routeID >= SSPP_ROUTE_COUNT)
		return false;
	return SSPPTryAppendRoute(
		OutputRouteArena, Counters, RouteDescriptors[routeID], reference);
}

[numthreads(64, 1, 1)] void EmitMain(
	uint3 groupID : SV_GroupID,
	uint3 groupThreadID : SV_GroupThreadID) {
	uint chunkIndex = groupID.x;
	SSPPEmissionChunk chunk = EmissionChunks[chunkIndex];
	SSPPBurstRequest request = FrameRequests[chunk.RequestIndex];
	SSPPParticleTemplate particleTemplate = ParticleTemplates[request.ParticleTemplate];
	if (groupThreadID.x == 0u) {
		GroupForward = SSPPSafeNormalize(request.Forward, float3(0.0f, 1.0f, 0.0f));
		float3 referenceUp = abs(GroupForward.z) < SSPP_VERTICAL_REFERENCE ?
		                         float3(0.0f, 0.0f, 1.0f) :
		                         float3(0.0f, 1.0f, 0.0f);
		float3 fallbackRight = SSPPSafeNormalize(
			cross(GroupForward, referenceUp), float3(1.0f, 0.0f, 0.0f));
		GroupRight = request.Right - GroupForward * dot(request.Right, GroupForward);
		GroupRight = SSPPSafeNormalize(GroupRight, fallbackRight);
		GroupVertical = request.Vertical -
		                GroupForward * dot(request.Vertical, GroupForward) -
		                GroupRight * dot(request.Vertical, GroupRight);
		GroupVertical = SSPPSafeNormalize(GroupVertical, cross(GroupRight, GroupForward));
		GroupSpawnBoundsMin = min(request.SpawnBoundsMin, request.SpawnBoundsMax);
		GroupSpawnBoundsMax = max(request.SpawnBoundsMin, request.SpawnBoundsMax);
	}
	GroupMemoryBarrierWithGroupSync();

	for (uint localOrdinal = groupThreadID.x;
		localOrdinal < chunk.Count;
		localOrdinal += 64u) {
		uint ordinal = chunk.FirstOrdinal + localOrdinal;
		uint particleID = FreeIDs[chunk.FreeBase + localOrdinal];
		if (particleID >= SSPPCapacity) {
			InterlockedAdd(
				Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_LIST_OVERFLOWS],
				1u);
			continue;
		}

		uint generation = SSPPNextGeneration(Metadata[particleID].w);
		float speed = 0.0f;
		float horizontalDegrees = 0.0f;
		float verticalDegrees = 0.0f;
		if (request.TrajectoryPolicy == SSPP_TRAJECTORY_PERCENTILE_HEAVY_TAIL_COUPLED) {
			float speedShape = SSPPSampleHeavyTailShape(
				request.InitialSpeed, request.Seed, ordinal, generation, 0u);
			float horizontalShape = SSPPSampleHeavyTailShape(
				request.HorizontalAngleDegrees, request.Seed, ordinal, generation, 1u);
			float verticalShape = SSPPSampleHeavyTailShape(
				request.VerticalAngleDegrees, request.Seed, ordinal, generation, 2u);
			speed = max(SSPPMapHeavyTailRange(request.InitialSpeed, speedShape), 0.0f);
			horizontalDegrees = SSPPMapHeavyTailRange(
				request.HorizontalAngleDegrees, horizontalShape);
			verticalDegrees = SSPPMapHeavyTailRange(
				request.VerticalAngleDegrees, verticalShape);
			float angularPeriphery = length(float2(horizontalShape, verticalShape));
			float peripheralSpeedScale = lerp(
				1.0f, 0.78f, saturate((angularPeriphery - 1.0f) / 4.0f));
			float speedNoise = lerp(
				0.90f,
				1.10f,
				SSPPRandom01(request.Seed, ordinal, generation, 35u));
			speed *= peripheralSpeedScale * speedNoise;
		} else {
			speed = max(SSPPSampleDistribution(
							request.InitialSpeed, request.Seed, ordinal, generation, 0u),
				0.0f);
			horizontalDegrees = SSPPSampleDistribution(
				request.HorizontalAngleDegrees, request.Seed, ordinal, generation, 1u);
			verticalDegrees = SSPPSampleDistribution(
				request.VerticalAngleDegrees, request.Seed, ordinal, generation, 2u);
		}
		float lifetime = max(SSPPSampleDistribution(
								 request.Lifetime, request.Seed, ordinal, generation, 3u),
			EPSILON_LIFETIME);
		float radius = max(SSPPSampleDistribution(
							   request.Radius, request.Seed, ordinal, generation, 4u),
			0.0f);
		float opacity = saturate(SSPPSampleDistribution(
			request.Opacity, request.Seed, ordinal, generation, 5u));
		float variation = SSPPRandom01(request.Seed, ordinal, generation, 24u);
		float3 direction = BuildEmissionDirection(
			request.TrajectoryPolicy,
			GroupForward,
			GroupRight,
			GroupVertical,
			horizontalDegrees,
			verticalDegrees);
		float3 spawnPosition = SSPPBuildSpawnPosition(
			request,
			ordinal,
			generation,
			GroupSpawnBoundsMin,
			GroupSpawnBoundsMax);
		float strength = request.Strength;
		float generalScalar = request.GeneralScalar;
		bool finiteParticle = isfinite(speed) && isfinite(horizontalDegrees) &&
		                      isfinite(verticalDegrees) && isfinite(lifetime) && isfinite(radius) &&
		                      all(isfinite(spawnPosition)) && isfinite(strength) &&
		                      isfinite(generalScalar);
		if (!finiteParticle) {
			speed = 0.0f;
			lifetime = EPSILON_LIFETIME;
			radius = 0.0f;
			opacity = 0.0f;
			direction = float3(0.0f, 0.0f, 1.0f);
			spawnPosition = float3(0.0f, 0.0f, 0.0f);
			strength = 0.0f;
			generalScalar = 0.0f;
			InterlockedAdd(
				Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
				1u);
		}

		bool rejectBirth = !finiteParticle;
		if (finiteParticle && request.SpawnShape == SSPP_EMITTER_SHAPE_VIEW_SECTOR)
			rejectBirth = !SSPPSpawnIsExposed(spawnPosition, radius);

		float3 transportVelocity = direction * speed * max(strength, 0.0f);
#if defined(SSPP_SNOW_TRANSPORT)
		[branch] if (STTagged(request.PayloadID))
		{
			uint reason = SSPP_TRANSPORT_INVALID_REASON;
			if (!rejectBirth) {
				float supplyRoll = SSPPRandom01(request.Seed, ordinal, generation, SSPP_TRANSPORT_SUPPLY_STREAM);
				[branch] if ((request.PayloadID & STPayloadKindMask) >= STFirstElevatedPayloadKind)
				{
					float3 localFlow = SSPPSampleWindField(request.Origin + float3(0, 0, SSPP_TRANSPORT_ELEVATED_WIND_HEIGHT));
					reason = STElevated(request, spawnPosition, transportVelocity, radius, opacity, generalScalar, variation, supplyRoll, localFlow);
				}
				else
				{
					reason = STBirth(request, spawnPosition, transportVelocity, radius, opacity, generalScalar, variation, supplyRoll);
				}
			}
			if (reason == 0 && generalScalar >= STOpaquePowderScalarLimit && generalScalar < STPowderScalarLimit) {
				variation = SSPPRandom01(request.Seed, ordinal, generation, SSPP_TRANSPORT_GRAIN_STREAM);
				STGrainBirth(variation, radius, opacity, transportVelocity);
			}
			if (reason != 0)
				rejectBirth = true;
		}
#endif
		PositionAge[particleID] = float4(spawnPosition, 0);
		VelocityLifetime[particleID] = float4(transportVelocity, lifetime);
		Appearance[particleID] = float4(
			radius, opacity, variation, generalScalar);
		Metadata[particleID] = uint4(
			particleTemplate.SimulationProfile,
			particleTemplate.RenderClass,
			0u,
			generation);
		ContactData[particleID] = 0.0f;

		SSPPParticleAuxState auxiliary;
		auxiliary.OwnerFeature = request.OwnerFeature;
		auxiliary.FeaturePayloadID = request.PayloadID;
		auxiliary.LifecyclePhase = rejectBirth ?
		                               SSPP_LIFECYCLE_PENDING_FREE :
		                               SSPP_LIFECYCLE_RESERVED;
		auxiliary.PersistentListID = SSPP_INVALID_ID;
		auxiliary.LastRouteEpoch = 0u;
		auxiliary.Flags = request.Flags;
		ParticleAuxiliaryState[particleID] = auxiliary;

		SSPPParticleReference reference;
		reference.ParticleID = particleID;
		reference.SlotGeneration = generation;
		uint routeID = (chunk.Flags & SSPP_PLAN_FLAG_PERSISTENT) != 0u ?
		                   SSPP_PERSISTENT_ROUTE_BASE + chunk.PersistentListID :
		                   SSPP_DYNAMIC_ROUTE_BASE + chunk.SimulationClass;
		if (rejectBirth) {
			AppendEmissionRoute(SSPP_FREE_RETURN_ROUTE, reference);
		} else if (chunk.CustomInitialization == SSPP_INVALID_ID) {
			// Keep side-effecting appends out of short-circuit expressions for FXC.
			bool routed = AppendEmissionRoute(routeID, reference);
#if defined(SSPP_SNOW_TRANSPORT)
			if (routed && request.PayloadID == STGround)
				STActivity(spawnPosition.xy, 0u);
#endif
			if (!routed)
				AppendEmissionRoute(SSPP_FREE_RETURN_ROUTE, reference);
		}
	}
}
