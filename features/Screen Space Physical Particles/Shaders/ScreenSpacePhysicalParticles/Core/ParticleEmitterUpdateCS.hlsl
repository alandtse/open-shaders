#include "ScreenSpacePhysicalParticles/Core/ParticleEmitterCommon.hlsli"

StructuredBuffer<SSPPEmitterHandle> ActiveEmitterHandles : register(t0);
StructuredBuffer<SSPPEmissionProfile> EmissionProfiles : register(t1);

RWStructuredBuffer<SSPPPersistentEmitter> EmitterStates : register(u0);
RWStructuredBuffer<SSPPBurstRequest> FrameRequests : register(u1);
RWStructuredBuffer<uint> Counters : register(u7);

[numthreads(64, 1, 1)] void UpdateEmittersMain(uint3 dispatchID : SV_DispatchThreadID) {
	uint activeIndex = dispatchID.x;
	if (activeIndex >= SSPPActiveEmitterCount)
		return;

	SSPPEmitterHandle handle = ActiveEmitterHandles[activeIndex];
	uint emitterIndex = handle.EmitterIndex;
	if (emitterIndex >= SSPPMaxEmitters)
		return;

	SSPPPersistentEmitter emitter = EmitterStates[emitterIndex];
	if (emitter.State != SSPP_EMITTER_STATE_ACTIVE ||
		emitter.Generation != handle.EmitterGeneration)
		return;

	InterlockedAdd(Counters[SSPPActiveEmitterCounter], 1u);
	if ((emitter.Flags & SSPP_EMITTER_FLAG_ENABLED) == 0u) {
		EmitterStates[emitterIndex] = emitter;
		return;
	}

	float3 playerOffset = emitter.Origin - SSPPEmitterPlayerPosition;
	if (SSPPMaximumEmitterDistanceSquared > 0.0f &&
		dot(playerOffset, playerOffset) > SSPPMaximumEmitterDistanceSquared)
		return;

	if (emitter.EmissionProfile >= SSPPEmissionProfileCount) {
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_INVALID_COMMANDS],
			1u);
		return;
	}
	if (emitter.OwnerFeature >= SSPPRegisteredFeatureCount) {
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_INVALID_COMMANDS],
			1u);
		return;
	}

	SSPPEmissionProfile profile = EmissionProfiles[emitter.EmissionProfile];
	float spawnAccumulatorBefore = max(emitter.SpawnAccumulator, 0.0f);
	float accumulated = spawnAccumulatorBefore +
	                    max(emitter.ParticlesPerSecond, 0.0f) * max(SSPPEmitterDeltaTime, 0.0f);
	uint rateCount = (uint)min(floor(accumulated), (float)SSPPCapacity);
	emitter.SpawnAccumulator = accumulated - (float)rateCount;

	uint requested = rateCount;

	if (requested == 0u) {
		EmitterStates[emitterIndex] = emitter;
		return;
	}

	InterlockedAdd(
		Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_REQUESTS],
		1u);
	InterlockedAdd(
		Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_REQUESTED],
		requested);

	uint requestIndex = SSPPMaxFrameRequests;
	if (!SSPPReserveBoundedCounter(
			Counters, SSPPFrameRequestCounter, SSPPMaxFrameRequests, requestIndex)) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_BURST_REQUESTS],
			1u);
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_REQUESTED_PARTICLES],
			requested);
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_DROPPED_PARTICLES],
			requested);
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_REQUEST_OVERFLOWS],
			1u);
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_DROPPED],
			requested);
		InterlockedAdd(
			Counters[SSPPFeatureRequestedCounterBase + emitter.OwnerFeature],
			requested);
		InterlockedAdd(
			Counters[SSPPFeatureDroppedCounterBase + emitter.OwnerFeature],
			requested);
		EmitterStates[emitterIndex] = emitter;
		return;
	}

	SSPPBurstRequest request = (SSPPBurstRequest)0;
	request.Origin = emitter.Origin;
	request.Strength = emitter.Strength;
	request.Forward = emitter.Forward;
	request.Seed = Random::lowbias32(emitter.Seed ^ emitter.RequestOrdinal * 0x9E3779B9u);
	request.Right = emitter.Right;
	request.Count = requested;
	request.Vertical = emitter.Vertical;
	request.ParticleTemplate = emitter.ParticleTemplate;
	request.InitialSpeed = profile.InitialSpeed;
	request.HorizontalAngleDegrees = profile.HorizontalAngleDegrees;
	request.VerticalAngleDegrees = profile.VerticalAngleDegrees;
	request.Lifetime = profile.Lifetime;
	request.Radius = profile.Radius;
	request.Opacity = profile.Opacity;
	request.GeneralScalar = profile.GeneralScalar;
	request.Priority = emitter.Priority;
	request.PayloadID = emitter.PayloadID;
	request.OwnerFeature = emitter.OwnerFeature;
	request.Flags = profile.Flags;
	request.TrajectoryPolicy = profile.TrajectoryPolicy;
	request.SpawnBoundsMin = emitter.BoundsMin;
	request.SpawnShape = profile.SpawnShape;
	request.SpawnBoundsMax = emitter.BoundsMax;
	request.SpawnPlacement = profile.SpawnPlacement;
	request.ShapeParameters = emitter.ShapeParameters;
	FrameRequests[requestIndex] = request;

	emitter.RequestOrdinal += 1u;
	EmitterStates[emitterIndex] = emitter;
}
