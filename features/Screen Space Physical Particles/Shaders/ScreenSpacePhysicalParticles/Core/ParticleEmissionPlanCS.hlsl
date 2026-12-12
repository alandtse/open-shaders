#include "ScreenSpacePhysicalParticles/Core/ParticleEmitterCommon.hlsli"

StructuredBuffer<SSPPBurstRequest> FrameRequests : register(t0);
StructuredBuffer<SSPPParticleTemplate> ParticleTemplates : register(t1);
StructuredBuffer<SSPPSimulationProfile> SimulationProfiles : register(t2);
StructuredBuffer<SSPPParticleFeature> Features : register(t3);

RWByteAddressBuffer IndirectArguments : register(u0);
RWStructuredBuffer<SSPPEmissionChunk> EmissionChunks : register(u2);
RWStructuredBuffer<uint> Counters : register(u7);

groupshared uint RequestedOwners[4];
groupshared uint InvalidPriorities;
groupshared uint PlanningRequestCount;

bool TryGetDestination(
	SSPPBurstRequest request,
	out uint simulationClass,
	out uint persistentListID,
	out uint customInitialization,
	out bool persistent)
{
	simulationClass = SSPP_INVALID_ID;
	persistentListID = SSPP_INVALID_ID;
	customInitialization = SSPP_INVALID_ID;
	persistent = false;
	if (request.ParticleTemplate >= SSPPParticleTemplateCount)
		return false;

	SSPPParticleTemplate particleTemplate = ParticleTemplates[request.ParticleTemplate];
	if (particleTemplate.SimulationProfile >= SSPPSimulationProfileCount)
		return false;
	if (particleTemplate.LifecyclePhase != SSPP_LIFECYCLE_DYNAMIC &&
		particleTemplate.LifecyclePhase != SSPP_LIFECYCLE_PERSISTENT)
		return false;
	persistent = particleTemplate.LifecyclePhase == SSPP_LIFECYCLE_PERSISTENT;
	if (persistent &&
		particleTemplate.PersistentListID >= SSPPRegisteredPersistentListCount)
		return false;
	if (particleTemplate.SpawnPlacement != request.SpawnPlacement)
		return false;
	if (particleTemplate.CustomInitialization == SSPP_INVALID_ID) {
		if (request.SpawnPlacement != SSPP_PLACEMENT_DIRECT)
			return false;
	} else if (particleTemplate.CustomInitialization >= SSPP_MAX_NEWBORN_INITIALIZERS ||
			   (SSPPReadyInitializerMask &
				   (1u << particleTemplate.CustomInitialization)) == 0u) {
		return false;
	}

	SSPPSimulationProfile profile = SimulationProfiles[particleTemplate.SimulationProfile];
	simulationClass = profile.SimulationClass;
	persistentListID = particleTemplate.PersistentListID;
	customInitialization = particleTemplate.CustomInitialization;
	return simulationClass < SSPP_SIMULATION_CLASS_COUNT;
}

uint ReserveGlobalFree(uint requested, out uint freeBase)
{
	uint observed = Counters[SSPPFreeTopCounter];
	freeBase = observed;
	[allow_uav_condition] while (requested != 0u && observed != 0u)
	{
		uint granted = min(requested, observed);
		freeBase = observed - granted;
		uint original = 0u;
		InterlockedCompareExchange(
			Counters[SSPPFreeTopCounter], observed, freeBase, original);
		if (original == observed)
			return granted;
		observed = original;
	}
	freeBase = 0u;
	return 0u;
}

void CountFeatureDrop(uint featureID, uint amount)
{
	InterlockedAdd(Counters[SSPPFeatureDroppedCounterBase + featureID], amount);
}

void PlanRequest(
	uint requestIndex,
	SSPPBurstRequest request,
	bool validFeature)
{
	InterlockedAdd(
		Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_BURST_REQUESTS],
		1u);
	InterlockedAdd(
		Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_REQUESTED_PARTICLES],
		request.Count);
	if (!validFeature) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_DROPPED_PARTICLES],
			request.Count);
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			request.Count);
		if (requestIndex >= SSPPCPURequestCount) {
			InterlockedAdd(
				Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_DROPPED],
				request.Count);
		}
		return;
	}
	InterlockedAdd(
		Counters[SSPPFeatureRequestedCounterBase + request.OwnerFeature],
		request.Count);
	if (SSPPRetiringOwnerFeature != SSPP_INVALID_ID &&
		request.OwnerFeature == SSPPRetiringOwnerFeature) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_DROPPED_PARTICLES],
			request.Count);
		if (requestIndex >= SSPPCPURequestCount) {
			InterlockedAdd(
				Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_DROPPED],
				request.Count);
		}
		CountFeatureDrop(request.OwnerFeature, request.Count);
		return;
	}

	if (request.Count == 0u) {
		return;
	}

	uint simulationClass;
	uint persistentListID;
	uint customInitialization;
	bool persistent;
	if (!TryGetDestination(
			request, simulationClass, persistentListID, customInitialization, persistent)) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_DROPPED_PARTICLES],
			request.Count);
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES],
			request.Count);
		if (requestIndex >= SSPPCPURequestCount) {
			InterlockedAdd(
				Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_DROPPED],
				request.Count);
		}
		CountFeatureDrop(request.OwnerFeature, request.Count);
		return;
	}

	SSPPParticleFeature feature = Features[request.OwnerFeature];
	uint maximumLive = feature.MaximumLiveParticles == 0u ?
	                       SSPPCapacity :
	                       min(feature.MaximumLiveParticles, SSPPCapacity);
	uint featureLiveCounter = SSPPFeatureLiveCounterBase + request.OwnerFeature;
	uint ignoredFeatureReservationBase = 0u;
	uint featureReserved = SSPPReserveBoundedBlock(
		Counters,
		featureLiveCounter,
		maximumLive,
		request.Count,
		ignoredFeatureReservationBase);
	uint budgetClamped = request.Count - featureReserved;
	if (budgetClamped != 0u) {
		InterlockedAdd(
			Counters[SSPPFeatureBudgetClampedCounterBase + request.OwnerFeature],
			budgetClamped);
	}

	uint freeBase = 0u;
	uint granted = ReserveGlobalFree(featureReserved, freeBase);
	if (granted < featureReserved)
		SSPPDecrementBoundedCounter(
			Counters, featureLiveCounter, featureReserved - granted);

	uint chunkCount =
		(granted + SSPPEmissionChunkSize - 1u) / SSPPEmissionChunkSize;
	uint chunkBase = 0u;
	InterlockedAdd(Counters[SSPPEmissionChunkCounter], chunkCount, chunkBase);

	uint planFlags = 0u;
	if (persistent)
		planFlags |= SSPP_PLAN_FLAG_PERSISTENT;

	for (uint chunkOrdinal = 0u; chunkOrdinal < chunkCount; ++chunkOrdinal) {
		uint firstOrdinal = chunkOrdinal * SSPPEmissionChunkSize;
		SSPPEmissionChunk chunk;
		chunk.RequestIndex = requestIndex;
		chunk.FreeBase = freeBase + firstOrdinal;
		chunk.FirstOrdinal = firstOrdinal;
		chunk.Count = min(SSPPEmissionChunkSize, granted - firstOrdinal);
		chunk.SimulationClass = simulationClass;
		chunk.PersistentListID = persistentListID;
		chunk.CustomInitialization = customInitialization;
		chunk.Flags = planFlags;
		EmissionChunks[chunkBase + chunkOrdinal] = chunk;
	}

	InterlockedAdd(
		Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_GRANTED_PARTICLES],
		granted);
	InterlockedAdd(
		Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_DROPPED_PARTICLES],
		request.Count - granted);
	InterlockedAdd(
		Counters[SSPPFeatureGrantedCounterBase + request.OwnerFeature],
		granted);
	CountFeatureDrop(request.OwnerFeature, request.Count - granted);

	if (requestIndex >= SSPPCPURequestCount) {
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_GRANTED],
			granted);
		InterlockedAdd(
			Counters[SSPPEmitterDiagnosticsBase + SSPP_EMITTER_DIAGNOSTIC_DROPPED],
			request.Count - granted);
	}

	if (granted != 0u) {
		uint previousAllocated;
		InterlockedAdd(Counters[SSPPAllocatedCounter], granted, previousAllocated);
		InterlockedMax(Counters[SSPPHighWaterCounter], previousAllocated + granted);
	}
}

[numthreads(64, 1, 1)] void PlanMain(uint groupIndex : SV_GroupIndex) {
	uint featureCount = min(SSPPRegisteredFeatureCount, SSPP_MAX_FEATURES);
	if (groupIndex < 4u)
		RequestedOwners[groupIndex] = 0u;
	if (groupIndex == 0u) {
		InvalidPriorities = 0u;
		PlanningRequestCount = min(Counters[SSPPFrameRequestCounter], SSPPMaxFrameRequests);
	}
	GroupMemoryBarrierWithGroupSync();
	uint requestCount = PlanningRequestCount;
	if (requestCount == 0u) {
		if (groupIndex == 0u)
			IndirectArguments.Store3(0u, uint3(0u, 1u, 1u));
		return;
	}
	for (uint index = groupIndex; index < requestCount; index += 64u) {
		uint priority = min(FrameRequests[index].Priority, 3u);
		uint owner = FrameRequests[index].OwnerFeature;
		if (owner < featureCount)
			InterlockedOr(RequestedOwners[priority], 1u << owner);
		else
			InterlockedOr(InvalidPriorities, 1u << priority);
	}
	GroupMemoryBarrierWithGroupSync();

	[loop] for (uint priority = 4u; priority-- > 0u;)
	{
		uint owners = RequestedOwners[priority];
		if (featureCount != 0u) {
			uint firstFeature = (SSPPPlanningFeature + priority) % featureCount;
			[loop] for (uint ordinal = 0u; ordinal < featureCount; ++ordinal)
			{
				uint featureID = (firstFeature + ordinal) % featureCount;
				if ((owners & (1u << featureID)) == 0u)
					continue;
				[loop] for (uint requestIndex = groupIndex;
					requestIndex < requestCount;
					requestIndex += 64u)
				{
					SSPPBurstRequest request = FrameRequests[requestIndex];
					if (min(request.Priority, 3u) == priority &&
						request.OwnerFeature == featureID) {
						PlanRequest(requestIndex, request, true);
					}
				}
				DeviceMemoryBarrierWithGroupSync();
			}
		}

		if ((InvalidPriorities & (1u << priority)) == 0u)
			continue;
		[loop] for (uint requestIndex = groupIndex;
			requestIndex < requestCount;
			requestIndex += 64u)
		{
			SSPPBurstRequest request = FrameRequests[requestIndex];
			if (min(request.Priority, 3u) == priority &&
				request.OwnerFeature >= featureCount) {
				PlanRequest(requestIndex, request, false);
			}
		}
		DeviceMemoryBarrierWithGroupSync();
	}
	DeviceMemoryBarrierWithGroupSync();
	if (groupIndex == 0u) {
		uint chunks = min(Counters[SSPPEmissionChunkCounter], SSPPMaxEmissionChunks);
		IndirectArguments.Store3(0u, uint3(chunks, 1u, 1u));
	}
}
