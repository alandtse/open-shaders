#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

StructuredBuffer<SSPPParticleReference> InputRouteArena : register(t0);
StructuredBuffer<SSPPRouteDescriptor> FreeRouteDescriptors : register(t1);

RWStructuredBuffer<uint> FreeIDs : register(u0);
RWStructuredBuffer<uint4> ParticleMetadata : register(u1);
RWStructuredBuffer<SSPPParticleAuxState> ParticleAuxiliaryState : register(u2);
RWStructuredBuffer<uint> Counters : register(u7);

groupshared uint GroupReturnCount;
groupshared uint GroupFreeBase;
groupshared uint GroupFreeGranted;
groupshared uint GroupStaleReferences;
groupshared uint GroupDuplicateRoutes;
groupshared uint GroupInvalidProfiles;
groupshared uint GroupQuarantined;
groupshared uint GroupFeatureCounts[SSPP_MAX_FEATURES];

[numthreads(64, 1, 1)] void MergeFreeReturnsMain(
	uint3 dispatchID : SV_DispatchThreadID,
	uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0u) {
		GroupReturnCount = 0u;
		GroupFreeBase = 0u;
		GroupFreeGranted = 0u;
		GroupStaleReferences = 0u;
		GroupDuplicateRoutes = 0u;
		GroupInvalidProfiles = 0u;
		GroupQuarantined = 0u;
	}
	if (groupIndex < SSPP_MAX_FEATURES)
		GroupFeatureCounts[groupIndex] = 0u;
	GroupMemoryBarrierWithGroupSync();

	SSPPRouteDescriptor descriptor =
		FreeRouteDescriptors[SSPP_FREE_RETURN_ROUTE];
	uint returnCount = min(Counters[descriptor.CounterOffset], descriptor.Capacity);
	uint returnIndex = dispatchID.x;
	bool validReturn = false;
	uint particleID = SSPP_INVALID_ID;
	SSPPParticleReference reference;
	reference.ParticleID = SSPP_INVALID_ID;
	reference.SlotGeneration = 0u;
	SSPPParticleAuxState auxiliary = (SSPPParticleAuxState)0;

	if (returnIndex < returnCount) {
		reference = InputRouteArena[descriptor.BaseOffset + returnIndex];
		if (reference.ParticleID >= SSPPCapacity || reference.SlotGeneration == 0u) {
			InterlockedAdd(GroupStaleReferences, 1u);
		} else {
			particleID = reference.ParticleID;
			uint4 metadata = ParticleMetadata[particleID];
			auxiliary = ParticleAuxiliaryState[particleID];
			if (metadata.w != reference.SlotGeneration ||
				auxiliary.LifecyclePhase == SSPP_LIFECYCLE_FREE ||
				auxiliary.LifecyclePhase == SSPP_LIFECYCLE_RECYCLING ||
				auxiliary.LifecyclePhase == SSPP_LIFECYCLE_QUARANTINED) {
				InterlockedAdd(GroupStaleReferences, 1u);
			} else {
				bool claimed;
				if (auxiliary.LifecyclePhase == SSPP_LIFECYCLE_PENDING_FREE)
					claimed = auxiliary.LastRouteEpoch == SSPPRouteEpoch;
				else
					claimed = SSPPClaimRouteEpoch(ParticleAuxiliaryState, particleID, SSPPRouteEpoch);
				if (!claimed) {
					InterlockedAdd(GroupDuplicateRoutes, 1u);
				} else {
					uint originalPhase = SSPP_LIFECYCLE_FREE;
					InterlockedCompareExchange(
						ParticleAuxiliaryState[particleID].LifecyclePhase,
						auxiliary.LifecyclePhase,
						SSPP_LIFECYCLE_RECYCLING,
						originalPhase);
					if (originalPhase == auxiliary.LifecyclePhase)
						validReturn = true;
					else
						InterlockedAdd(GroupStaleReferences, 1u);
				}
			}
		}
	}

	uint localReturnIndex = 0u;
	if (validReturn)
		InterlockedAdd(GroupReturnCount, 1u, localReturnIndex);
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		GroupFreeGranted = SSPPReserveBoundedBlock(
			Counters,
			SSPPFreeTopCounter,
			SSPPCapacity,
			GroupReturnCount,
			GroupFreeBase);
	}
	GroupMemoryBarrierWithGroupSync();

	if (validReturn && localReturnIndex >= GroupFreeGranted) {
		ParticleAuxiliaryState[particleID].LifecyclePhase = SSPP_LIFECYCLE_QUARANTINED;
		ParticleAuxiliaryState[particleID].PersistentListID = SSPP_INVALID_ID;
		InterlockedAdd(GroupQuarantined, 1u);
		validReturn = false;
	}

	if (validReturn) {
		if (auxiliary.OwnerFeature < SSPPRegisteredFeatureCount)
			InterlockedAdd(GroupFeatureCounts[auxiliary.OwnerFeature], 1u);
		else
			InterlockedAdd(GroupInvalidProfiles, 1u);

		ParticleMetadata[particleID] = uint4(
			SSPP_INVALID_ID,
			SSPP_INVALID_ID,
			SSPP_INVALID_ID,
			reference.SlotGeneration);

		auxiliary.OwnerFeature = 0u;
		auxiliary.FeaturePayloadID = 0u;
		auxiliary.LifecyclePhase = SSPP_LIFECYCLE_FREE;
		auxiliary.PersistentListID = SSPP_INVALID_ID;
		auxiliary.LastRouteEpoch = SSPPRouteEpoch;
		auxiliary.Flags = 0u;
		ParticleAuxiliaryState[particleID] = auxiliary;
		FreeIDs[GroupFreeBase + localReturnIndex] = particleID;
	}
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		if (GroupFreeGranted != 0u)
			SSPPDecrementBoundedCounter(Counters, SSPPAllocatedCounter, GroupFreeGranted);
	}
	if (groupIndex < SSPP_MAX_FEATURES) {
		uint requested = GroupFeatureCounts[groupIndex];
		if (requested != 0u) {
			uint decremented = SSPPDecrementBoundedCounter(
				Counters, SSPPFeatureLiveCounterBase + groupIndex, requested);
			if (decremented < requested)
				InterlockedAdd(GroupStaleReferences, requested - decremented);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		if (GroupStaleReferences != 0u)
			InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase +
									SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES],
				GroupStaleReferences);
		if (GroupDuplicateRoutes != 0u)
			InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase +
									SSPP_LIFECYCLE_DIAGNOSTIC_DUPLICATE_ROUTES],
				GroupDuplicateRoutes);
		if (GroupInvalidProfiles != 0u)
			InterlockedAdd(Counters[SSPPDiagnosticsBase +
									SSPP_DIAGNOSTIC_INVALID_PROFILES],
				GroupInvalidProfiles);
		if (GroupQuarantined != 0u) {
			InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase +
									SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED],
				GroupQuarantined);
			InterlockedAdd(Counters[SSPPDiagnosticsBase +
									SSPP_DIAGNOSTIC_LIST_OVERFLOWS],
				GroupQuarantined);
		}
		if (GroupFreeGranted != 0u) {
			InterlockedAdd(Counters[SSPPDiagnosticsBase +
									SSPP_DIAGNOSTIC_RECYCLED_PARTICLES],
				GroupFreeGranted);
			InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase +
									SSPP_LIFECYCLE_DIAGNOSTIC_FREE_RETURNS],
				GroupFreeGranted);
		}
	}
}
