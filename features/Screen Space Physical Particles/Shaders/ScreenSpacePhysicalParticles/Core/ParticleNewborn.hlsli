#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_NEWBORN_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_NEWBORN_INCLUDED

#include "Common/FrameBuffer.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleEmitterCommon.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleSpawnShape.hlsli"

// Every accepted newborn must call SSPPCompleteNewborn or SSPPRejectNewborn to avoid leaking slots.
StructuredBuffer<SSPPBurstRequest> SSPPNewbornRequests : register(t0);
StructuredBuffer<SSPPEmissionChunk> SSPPNewbornChunks : register(t1);
StructuredBuffer<uint> SSPPNewbornFreeIDs : register(t2);
StructuredBuffer<SSPPParticleTemplate> SSPPNewbornTemplates : register(t3);
Texture2DArray<float> RadialDepth : register(t4);
Texture2D<float> SSPPNewbornSolidHeight : register(t5);
Texture2D<float> SSPPNewbornWaterHeight : register(t6);
StructuredBuffer<SSPPRouteDescriptor> SSPPNewbornRouteDescriptors : register(t7);
StructuredBuffer<SSPPSimulationProfile> SSPPNewbornSimulationProfiles : register(t8);

RWStructuredBuffer<float4> SSPPNewbornPositionAge : register(u0);
RWStructuredBuffer<float4> SSPPNewbornVelocityLifetime : register(u1);
RWStructuredBuffer<float4> SSPPNewbornAppearance : register(u2);
RWStructuredBuffer<uint4> SSPPNewbornMetadata : register(u3);
RWStructuredBuffer<float4> SSPPNewbornContactData : register(u4);
RWStructuredBuffer<SSPPParticleReference> SSPPNewbornRouteArena : register(u5);
RWStructuredBuffer<SSPPParticleAuxState> SSPPNewbornAuxiliaryState : register(u6);
RWStructuredBuffer<uint> Counters : register(u7);

#include "ScreenSpacePhysicalParticles/Core/Collision/ParticleCollisionFrame.hlsli"

#include "ScreenSpacePhysicalParticles/RadialCollision.hlsli"

#include "ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"

bool SSPPLoadNewborn(
	uint chunkIndex,
	uint localOrdinal,
	uint expectedInitializer,
	out SSPPEmissionChunk chunk,
	out SSPPBurstRequest request,
	out SSPPParticleTemplate particleTemplate,
	out SSPPParticleReference reference)
{
	chunk = (SSPPEmissionChunk)0;
	request = (SSPPBurstRequest)0;
	particleTemplate = (SSPPParticleTemplate)0;
	reference.ParticleID = SSPP_INVALID_ID;
	reference.SlotGeneration = 0u;
	uint chunkCount = min(Counters[SSPPEmissionChunkCounter], SSPPMaxEmissionChunks);
	if (chunkIndex >= chunkCount)
		return false;
	chunk = SSPPNewbornChunks[chunkIndex];
	if (chunk.CustomInitialization != expectedInitializer ||
		localOrdinal >= chunk.Count ||
		chunk.RequestIndex >= min(Counters[SSPPFrameRequestCounter], SSPPMaxFrameRequests))
		return false;
	request = SSPPNewbornRequests[chunk.RequestIndex];
	if (request.ParticleTemplate >= SSPPParticleTemplateCount)
		return false;
	particleTemplate = SSPPNewbornTemplates[request.ParticleTemplate];
	uint freeIndex = chunk.FreeBase + localOrdinal;
	if (freeIndex >= SSPPCapacity)
		return false;
	uint particleID = SSPPNewbornFreeIDs[freeIndex];
	if (particleID >= SSPPCapacity)
		return false;
	if (SSPPNewbornAuxiliaryState[particleID].LifecyclePhase != SSPP_LIFECYCLE_RESERVED)
		return false;
	reference.ParticleID = particleID;
	reference.SlotGeneration = SSPPNewbornMetadata[particleID].w;
	return reference.SlotGeneration != 0u;
}

bool SSPPAppendNewbornRoute(uint routeID, SSPPParticleReference reference)
{
	if (routeID >= SSPP_ROUTE_COUNT)
		return false;
	return SSPPTryAppendRoute(
		SSPPNewbornRouteArena,
		Counters,
		SSPPNewbornRouteDescriptors[routeID],
		reference);
}

void SSPPRejectNewborn(SSPPParticleReference reference)
{
	SSPPAppendNewbornRoute(SSPP_FREE_RETURN_ROUTE, reference);
}

void SSPPCompleteNewborn(
	SSPPEmissionChunk chunk,
	SSPPParticleReference reference)
{
	uint routeID = (chunk.Flags & SSPP_PLAN_FLAG_PERSISTENT) != 0u ?
	                   SSPP_PERSISTENT_ROUTE_BASE + chunk.PersistentListID :
	                   SSPP_DYNAMIC_ROUTE_BASE + chunk.SimulationClass;
	if (!SSPPAppendNewbornRoute(routeID, reference))
		SSPPRejectNewborn(reference);
}

#endif
