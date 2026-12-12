#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

StructuredBuffer<SSPPParticleReference> LifecycleIndexArena : register(t0);
StructuredBuffer<float4> PositionAge : register(t1);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<uint4> Metadata : register(t3);
StructuredBuffer<SSPPParticleAuxState> ParticleAuxiliaryState : register(t4);
RWStructuredBuffer<uint> Counters : register(u7);

#include "ScreenSpacePhysicalParticles/Core/ParticleVisibility.hlsli"

[numthreads(64, 1, 1)] void ClassifyPersistentMain(uint3 dispatchID : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (SSPPMaintenanceList >= SSPPRegisteredPersistentListCount)
		return;
	SSPPBeginRenderGroup(lane);
	uint count = min(Counters[SSPPInputCounterBase + SSPPMaintenanceList], SSPPListSegmentCapacity);
	uint particleID = SSPP_INVALID_ID;
	uint visibleClass = SSPP_INVALID_ID;
	if (dispatchID.x < count) {
		SSPPParticleReference reference = LifecycleIndexArena[SSPPListAddress(SSPPMaintenanceList, dispatchID.x)];
		particleID = reference.ParticleID;
		bool valid = false;
		if (particleID < SSPPCapacity && reference.SlotGeneration != 0u) {
			uint4 metadata = Metadata[particleID];
			SSPPParticleAuxState auxiliary = ParticleAuxiliaryState[particleID];
			valid = metadata.w == reference.SlotGeneration &&
			        auxiliary.LifecyclePhase == SSPP_LIFECYCLE_PERSISTENT &&
			        auxiliary.PersistentListID == SSPPMaintenanceList;
			if (valid)
				visibleClass = SSPPVisibleRenderClass(metadata.y, PositionAge[particleID], Appearance[particleID]);
		}
		if (!valid)
			InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_STALE_REFERENCES], 1u);
	}
	SSPPAppendRenderGroup(lane, particleID, visibleClass);
}
