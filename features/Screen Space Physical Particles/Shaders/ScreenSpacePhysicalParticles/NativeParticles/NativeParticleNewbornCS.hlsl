#include "ScreenSpacePhysicalParticles/Core/ParticleNewborn.hlsli"

struct NativeParticle
{
	float4 PositionAge;
	float4 VelocityLifetime;
	float4 Appearance;
	uint AtlasAlpha;
	uint Material;
	uint Physics;
	uint RenderClass;
	uint AtlasState;
	uint3 Padding;
};
StructuredBuffer<NativeParticle> Imports : register(t9);
cbuffer NativeImport : register(b4)
{
	uint2 Unused;
	uint ExpectedInitializer;
	uint ImportCapacity;
};

[numthreads(64, 1, 1)] void InitializeMain(uint3 groupID : SV_GroupID, uint3 threadID : SV_GroupThreadID) {
	for (uint local = threadID.x; local < SSPPEmissionChunkSize; local += 64) {
		SSPPEmissionChunk chunk;
		SSPPBurstRequest request;
		SSPPParticleTemplate particleTemplate;
		SSPPParticleReference reference;
		if (!SSPPLoadNewborn(groupID.x, local, ExpectedInitializer, chunk, request, particleTemplate, reference))
			continue;
		uint index = request.PayloadID + chunk.FirstOrdinal + local;
		if (index >= ImportCapacity) {
			SSPPRejectNewborn(reference);
			continue;
		}
		NativeParticle particle = Imports[index];
		uint id = reference.ParticleID;
		uint4 metadata = SSPPNewbornMetadata[id];
		metadata.xy = uint2(particle.Physics, particle.RenderClass);
		SSPPNewbornMetadata[id] = metadata;
		SSPPNewbornPositionAge[id] = particle.PositionAge;
		SSPPNewbornVelocityLifetime[id] = particle.VelocityLifetime;
		SSPPNewbornAppearance[id] = particle.Appearance;
		SSPPParticleAuxState auxiliary = SSPPNewbornAuxiliaryState[id];
		auxiliary.FeaturePayloadID = particle.AtlasAlpha;
		auxiliary.Flags = particle.AtlasState | (particle.Material << 24);
		SSPPNewbornAuxiliaryState[id] = auxiliary;
		SSPPCompleteNewborn(chunk, reference);
	}
}
