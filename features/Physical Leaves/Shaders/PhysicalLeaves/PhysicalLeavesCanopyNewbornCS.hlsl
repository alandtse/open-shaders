#include "ScreenSpacePhysicalParticles/Core/ParticleNewborn.hlsli"

cbuffer PhysicalLeavesCanopyNewborn : register(b4)
{
	uint ExpectedInitializer;
	float MinimumGroundNormalZ;
	float HistorySeconds;
	float CanopyNewbornPad;
};

bool InitializeCanopyLeaf(
	SSPPEmissionChunk chunk,
	SSPPBurstRequest request,
	SSPPParticleTemplate particleTemplate,
	SSPPParticleReference reference,
	uint localOrdinal)
{
	if ((chunk.Flags & SSPP_PLAN_FLAG_PERSISTENT) == 0u ||
		particleTemplate.SimulationProfile >= SSPPSimulationProfileCount ||
		SolidHeightAvailable == 0u)
		return false;

	uint ordinal = chunk.FirstOrdinal + localOrdinal;
	uint generation = reference.SlotGeneration;
	float3 canopyPosition = SSPPBuildSpawnPosition(request, ordinal, generation);
	float3 surfacePosition;
	float3 surfaceNormal;
	if (!all(isfinite(canopyPosition)) ||
		!SSPP_SampleHeightField(
			SSPPNewbornSolidHeight,
			SolidHeightAvailable,
			SolidHeightCenter,
			SolidHeightHalfExtent,
			SolidHeightTexelSize,
			clamp(MinimumGroundNormalZ, 0.0f, 1.0f),
			canopyPosition.xy,
			surfacePosition,
			surfaceNormal))
		return false;

	SSPPSimulationProfile profile =
		SSPPNewbornSimulationProfiles[particleTemplate.SimulationProfile];
	float radius = max(SSPPSampleDistribution(
						   request.Radius, request.Seed, ordinal, generation, 4u),
		0.0f);
	float lifetime = max(SSPPSampleDistribution(
							 request.Lifetime, request.Seed, ordinal, generation, 3u),
		EPSILON_LIFETIME);
	float opacity = saturate(SSPPSampleDistribution(
		request.Opacity, request.Seed, ordinal, generation, 5u));
	float variation = SSPPRandom01(request.Seed, ordinal, generation, 24u);
	// GeneralScalar of 1 spawns the leaf at age 0 instead of a seeded history age.
	float age = min(max(HistorySeconds, 0.0f), lifetime) * (1.0f - saturate(request.GeneralScalar)) *
	            SSPPRandom01(request.Seed, ordinal, generation, 42u);
	float3 position = surfacePosition + surfaceNormal * max(profile.SurfaceOffset, 0.05f);
	if (!all(isfinite(position)) || !all(isfinite(surfaceNormal)) ||
		!isfinite(radius) || !isfinite(lifetime) ||
		!isfinite(age) || !isfinite(request.GeneralScalar) || age >= lifetime)
		return false;

	SSPPNewbornPositionAge[reference.ParticleID] = float4(position, age);
	SSPPNewbornVelocityLifetime[reference.ParticleID] = float4(0.0f, 0.0f, 0.0f, lifetime);
	SSPPNewbornAppearance[reference.ParticleID] =
		float4(radius, opacity, variation, age);
	SSPPNewbornContactData[reference.ParticleID] = float4(surfaceNormal, 0.0f);
	return true;
}

[numthreads(64, 1, 1)] void InitializeMain(
	uint3 groupID : SV_GroupID,
	uint3 groupThreadID : SV_GroupThreadID) {
	for (uint localOrdinal = groupThreadID.x;
		localOrdinal < SSPPEmissionChunkSize;
		localOrdinal += 64u) {
		SSPPEmissionChunk chunk;
		SSPPBurstRequest request;
		SSPPParticleTemplate particleTemplate;
		SSPPParticleReference reference;
		if (!SSPPLoadNewborn(groupID.x, localOrdinal, ExpectedInitializer,
				chunk, request, particleTemplate, reference))
			continue;
		// Keep rejection at one call site: the HLSL compiler can drop side-effecting calls before separate continue statements.
		bool initialized = InitializeCanopyLeaf(chunk, request, particleTemplate, reference, localOrdinal);
		if (initialized)
			SSPPCompleteNewborn(chunk, reference);
		else
			SSPPRejectNewborn(reference);
	}
}
