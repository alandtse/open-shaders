#include "GPUParticles/Common.hlsli"

RWStructuredBuffer<ParticleData> Particles : register(u0);
RWStructuredBuffer<uint> DeadList : register(u1);
RWStructuredBuffer<uint> DeadCounts : register(u2);

StructuredBuffer<InstanceSimData> Instances : register(t0);
StructuredBuffer<ActiveSlabChunk> Chunks : register(t1);

cbuffer SimulateCB : register(b0)
{
	float DeltaTime;
	uint ChunkCount;
	uint2 Pad0;
};

[numthreads(64, 1, 1)] void main(uint3 groupID : SV_GroupID, uint3 groupThreadID : SV_GroupThreadID) {
	if (groupID.x >= ChunkCount)
		return;
	const ActiveSlabChunk chunk = Chunks[groupID.x];
	const uint slot = chunk.chunkBase + groupThreadID.x;
	const InstanceSimData instance = Instances[chunk.instanceSlot];
	const uint slotBase = instance.slotParams.x;
	const uint quota = instance.slotParams.y;
	if (slot < slotBase || slot - slotBase >= quota)
		return;

	ParticleData particle = Particles[slot];
	if (!(particle.maxLife > 0.0))
		return;

	if (particle.life < 0.0) {
		particle.life = GPUParticlesPool::BornLife(particle.life);
		Particles[slot] = particle;
		return;
	}

	particle.life += DeltaTime;
	if (!(particle.life < particle.maxLife)) {
		particle.maxLife = 0.0;
		Particles[slot] = particle;
		uint freeIndex = 0u;
		InterlockedAdd(DeadCounts[instance.slotParams.w], 1u, freeIndex);
		if (freeIndex < quota)
			DeadList[slotBase + freeIndex] = slot - slotBase;
		return;
	}

	particle.velocity += instance.gravityAndSpeedMax.xyz * DeltaTime;
	particle.position += particle.velocity * DeltaTime;
	Particles[slot] = particle;
}
