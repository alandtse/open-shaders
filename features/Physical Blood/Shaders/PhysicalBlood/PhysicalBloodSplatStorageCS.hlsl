#include "Common/Math.hlsli"
#include "PhysicalBlood/PhysicalBloodCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"

StructuredBuffer<PhysicalBloodOwnedSplat> OwnedSplats : register(t0);
StructuredBuffer<uint> ParticleCounters : register(t6);
RWStructuredBuffer<uint> SplatState : register(u0);
RWByteAddressBuffer SplatDrawArguments : register(u1);

cbuffer PhysicalBloodSharedRender : register(b1)
{
	uint VisibleSegmentBase;
	uint ParticleCapacity;
	uint RenderClass;
	uint OwnedSplatCapacity;

	float CurrentTime;
	float SplatLifetime;
	uint OwnedSplatSegment;
	float PhysicalBloodSharedRenderPadding;

	float RainAge;
	uint AirborneRenderClass;
	uint DepthSyncGroupsX;
	uint DepthSyncGroupsY;
};

void StoreDrawArguments(uint byteOffset, uint instanceCount)
{
	SplatDrawArguments.Store(byteOffset + 0u, 14u);
	SplatDrawArguments.Store(byteOffset + 4u, instanceCount * SSPPEyeCount);
	SplatDrawArguments.Store(byteOffset + 8u, 0u);
	// D3D11 does not offset SV_InstanceID by StartInstanceLocation; VS maps ring slots explicitly.
	SplatDrawArguments.Store(byteOffset + 12u, 0u);
}

[numthreads(1, 1, 1)] void BuildDrawArgumentsMain(uint3 dispatchID : SV_DispatchThreadID) {
	uint writeSerial = SplatState[0];
	uint oldestSerial = SplatState[1];
	uint capacity = max(OwnedSplatCapacity, 1u);
	uint retained = writeSerial - oldestSerial;
	if (retained > capacity) {
		uint overwritten = retained - capacity;
		oldestSerial += overwritten;
		SplatState[3] += overwritten;
		retained = capacity;
	}

	uint low = 0u;
	uint high = retained;
	float lifetime = max(SplatLifetime, EPSILON_LIFETIME_COARSE);
	[loop] while (low < high)
	{
		uint middle = low + (high - low) / 2u;
		uint serial = oldestSerial + middle;
		PhysicalBloodOwnedSplat splat = OwnedSplats[serial % capacity];
		bool expired = splat.Serial != serial + 1u ||
		               !isfinite(splat.SpawnTime) ||
		               CurrentTime >= splat.SpawnTime + lifetime;
		if (expired)
			low = middle + 1u;
		else
			high = middle;
	}
	oldestSerial += low;

	SplatState[1] = oldestSerial;
	uint liveCount = min(writeSerial - oldestSerial, capacity);
	// Second monotone watermark keeps rain expiry irreversible when lifetime grows; VS skips washed records.
	uint rainRetained = min(writeSerial - SplatState[5], liveCount);
	uint rainOldest = writeSerial - rainRetained;
	low = 0u;
	high = rainRetained;
	[loop] while (low < high)
	{
		uint middle = low + (high - low) / 2u;
		uint serial = rainOldest + middle;
		PhysicalBloodOwnedSplat splat = OwnedSplats[serial % capacity];
		bool expired = splat.Serial != serial + 1u ||
		               !isfinite(splat.SpawnTime) || !isfinite(splat.RainAgeAtSpawn) ||
		               PhysicalBloodRainAge(splat, CurrentTime, RainAge) >= lifetime;
		if (expired)
			low = middle + 1u;
		else
			high = middle;
	}
	SplatState[5] = rainOldest + low;
	SplatState[2] = liveCount;
	uint firstSlot = oldestSerial % capacity;
	uint firstCount = min(liveCount, capacity - firstSlot);
	StoreDrawArguments(0u, firstCount);
	StoreDrawArguments(16u, liveCount - firstCount);
	bool depthNeeded = liveCount != 0u || ParticleCounters[SSPPRenderCounterBase + AirborneRenderClass] != 0u ||
	                   ParticleCounters[RibbonQueueCount] != 0u;
	SplatDrawArguments.Store3(32u, uint3(depthNeeded ? DepthSyncGroupsX : 0u, DepthSyncGroupsY, 1u));
}
