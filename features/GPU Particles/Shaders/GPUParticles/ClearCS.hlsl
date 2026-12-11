#include "/Shaders/GPUParticles/Common.hlsli"

RWStructuredBuffer<ParticleData> Particles : register(u0);
RWStructuredBuffer<uint> DeadList : register(u1);
RWStructuredBuffer<uint> DeadCounts : register(u2);

#if defined(WIPE)
cbuffer WipeCB : register(b0)
{
	uint PoolSlots;
	uint CountSlots;
	uint2 Pad0;
};

[numthreads(64, 1, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID) {
	const uint index = dispatchThreadID.x;
	if (index < PoolSlots)
		Particles[index] = (ParticleData)0;
	if (index < CountSlots)
		DeadCounts[index] = 0u;
}
#else
/// x = first slot, y = quota, z = dead-count index of one range a new instance takes.
StructuredBuffer<uint4> Ranges : register(t0);
/// x = first slot of a 64-slot chunk, y = its range.
StructuredBuffer<uint2> Chunks : register(t1);

cbuffer ClearCB : register(b0)
{
	uint ChunkCount;
	uint3 Pad0;
};

[numthreads(64, 1, 1)] void main(uint3 groupID : SV_GroupID, uint3 groupThreadID : SV_GroupThreadID) {
	if (groupID.x >= ChunkCount)
		return;
	const uint2 chunk = Chunks[groupID.x];
	const uint4 range = Ranges[chunk.y];
	const uint slot = chunk.x + groupThreadID.x;
	if (slot < range.x || slot - range.x >= range.y)
		return;
	Particles[slot] = (ParticleData)0;
	DeadList[slot] = slot - range.x;
	if (slot == range.x)
		DeadCounts[range.z] = range.y;
}
#endif
