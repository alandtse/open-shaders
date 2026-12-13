#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

StructuredBuffer<SSPPParticleReference> InputReferences : register(t0);
StructuredBuffer<uint> InputCounters : register(t1);
StructuredBuffer<float4> Positions : register(t2);
StructuredBuffer<float4> Contacts : register(t3);
RWStructuredBuffer<uint> Scratch : register(u0);
RWStructuredBuffer<SSPPParticleReference> OutputReferences : register(u1);
static const uint BucketCount = 6;
static const uint SSPP_REORDER_MINIMUM_COUNT = 4096u;
groupshared uint GroupCount[BucketCount], GroupBase[BucketCount];

uint Bucket(uint id)
{
	float3 relative = Positions[id].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	float squared = dot(relative, relative);
	uint region = squared < 2048.0 * 2048.0 ? 0 : (squared < 4096.0 * 4096.0 ? 1 : 2);
	return region * 2 + (Contacts[id].w == SSPP_CONTACT_ATTACHED ? 1 : 0);
}

[numthreads(64, 1, 1)] void IndexMain(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	uint count = min(InputCounters[SSPPInputCounterBase + SSPPDispatchClass], SSPPListSegmentCapacity);
	if (count < SSPP_REORDER_MINIMUM_COUNT)
		return;
	if (lane < BucketCount)
		GroupCount[lane] = 0;
	GroupMemoryBarrierWithGroupSync();
	if (id.x < count) {
		SSPPParticleReference reference = InputReferences[SSPPListAddress(SSPPDispatchClass, id.x)];
		if (reference.ParticleID >= SSPPCapacity || reference.SlotGeneration == 0)
			InterlockedOr(Scratch[SSPPCapacity + 1], 1);
		else {
			uint previous;
			InterlockedCompareExchange(Scratch[reference.ParticleID], 0, reference.SlotGeneration, previous);
			if (previous != 0)
				InterlockedOr(Scratch[SSPPCapacity + 1], 1);
			else
				InterlockedAdd(GroupCount[Bucket(reference.ParticleID)], 1);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane < BucketCount)
		if (GroupCount[lane] != 0)
			InterlockedAdd(Scratch[SSPPCapacity + 2 + lane], GroupCount[lane]);
}

	[numthreads(256, 1, 1)] void ReorderMain(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
	uint count = min(InputCounters[SSPPInputCounterBase + SSPPDispatchClass], SSPPListSegmentCapacity);
	bool enabled = count >= SSPP_REORDER_MINIMUM_COUNT && Scratch[SSPPCapacity + 1] == 0;
	if (lane < BucketCount)
		GroupCount[lane] = 0;
	GroupMemoryBarrierWithGroupSync();
	uint generation = enabled && id.x < SSPPCapacity ? Scratch[id.x] : 0;
	uint bucket = 0, offset = 0;
	if (generation != 0) {
		bucket = Bucket(id.x);
		InterlockedAdd(GroupCount[bucket], 1, offset);
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane < BucketCount) {
		uint base = 0;
		if (GroupCount[lane] != 0)
			InterlockedAdd(Scratch[SSPPCapacity + 2 + BucketCount + lane], GroupCount[lane], base);
		for (uint i = 0; i < lane; ++i) base += Scratch[SSPPCapacity + 2 + i];
		GroupBase[lane] = base;
	}
	GroupMemoryBarrierWithGroupSync();
	if (generation != 0) {
		SSPPParticleReference reference;
		reference.ParticleID = id.x;
		reference.SlotGeneration = generation;
		OutputReferences[SSPPListAddress(SSPPDispatchClass, GroupBase[bucket] + offset)] = reference;
	}
}
