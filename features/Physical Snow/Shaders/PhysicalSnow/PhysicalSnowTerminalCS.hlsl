#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleForces.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleResting.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"

#include "PhysicalSnow/PhysicalSnowTerminal.hlsli"

#include "ScreenSpacePhysicalParticles/Core/WaterRipples.hlsli"

StructuredBuffer<SnowTerminal> InputSnow : register(t0);
ByteAddressBuffer InputArgs : register(t1);
StructuredBuffer<SSPPParticleExitEvent> Events : register(t0);
RWStructuredBuffer<SnowTerminal> OutputSnow : register(u0);
RWByteAddressBuffer OutputArgs : register(u1);
RWByteAddressBuffer WorkArgs : register(u2);
RWStructuredBuffer<SnowTerminal> WaterSnow : register(u2);
RWByteAddressBuffer WaterArgs : register(u3);
RWStructuredBuffer<uint> Counters : register(u7);

cbuffer SnowTerminalFrame : register(b7)
{
	float Now;
	float Delta;
	uint Water;
	uint Capacity;
	float SolidLifetime;
	float WaterLifetime;
	uint SolidCapacity;
	uint WaterCapacity;
	float4 RippleMapping;
};

static const uint SnowUpdateThreads = 64u;
static const uint SnowTerminalVertexCount = 4u;
static const uint SnowMaxWaterSteps = 16u;
static const float SnowMaxWaterHeightChange = 4.0f;
static const float SnowWaterSurfaceOffset = 0.15f;
static const float SnowWaterStepMidpoint = 0.5f;
static const float SnowMinimumWaterTexel = 1.0f;
static const uint SnowArgInstanceCountOffset = 4u;
static const uint SnowArgRecordCountOffset = 16u;
static const uint SnowArgDroppedCountOffset = 28u;

[numthreads(1, 1, 1)] void PrepareMain() {
	WorkArgs.Store3(0, uint3((min(InputArgs.Load(SnowArgRecordCountOffset), Capacity) + SnowUpdateThreads - 1u) / SnowUpdateThreads, 1, 1));
	OutputArgs.Store4(0, uint4(SnowTerminalVertexCount, 0, 0, 0));
	OutputArgs.Store(SnowArgRecordCountOffset, 0);
	OutputArgs.Store(SnowArgDroppedCountOffset, InputArgs.Load(SnowArgDroppedCountOffset));
}

groupshared uint KeepCount;
groupshared uint KeepBase;

[numthreads(SnowUpdateThreads, 1, 1)] void UpdateMain(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (lane == 0)
		KeepCount = 0;
	GroupMemoryBarrierWithGroupSync();
	SnowTerminal snow = (SnowTerminal)0;
	bool keep = id.x < min(InputArgs.Load(SnowArgRecordCountOffset), Capacity);
	if (keep) {
		snow = InputSnow[id.x];
		keep = Now < snow.PositionBirth.w + snow.NormalLifetime.w;
		if (keep && Water != 0u && RestWaterAvailable != 0u) {
			float2 xy = snow.PositionBirth.xy;
			if (all(abs(xy - RestWaterMapping.xy) < RestWaterMapping.z)) {
				float height;
				keep = RestWaterHeight(xy, height);
				if (keep) {
					float2 ripple = SSPPWaterRippleVelocity(float3(xy, height), RippleMapping);
					float2 flow = RestFlow(xy) + ripple;
					[branch] if (Delta > 0 && any(flow != 0))
					{
						float2 displacement = (RestFlow(xy + flow * (Delta * SnowWaterStepMidpoint)) + ripple) * Delta;
						uint steps = clamp((uint)ceil(length(displacement) / max(RestWaterMapping.w, SnowMinimumWaterTexel)), 1u, SnowMaxWaterSteps);
						[loop] for (uint step = 0; step < steps; ++step)
						{
							float2 next = xy + displacement / steps;
							float nextHeight;
							if (!RestWaterHeight(next, nextHeight) || abs(nextHeight - height) > SnowMaxWaterHeightChange)
								break;
							xy = next;
							height = nextHeight;
						}
					}
					snow.PositionBirth.xyz = float3(xy, height + SnowWaterSurfaceOffset);
				}
			}
		}
	}
	uint local = 0;
	if (keep)
		InterlockedAdd(KeepCount, 1, local);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0) {
		OutputArgs.InterlockedAdd(SnowArgRecordCountOffset, KeepCount, KeepBase);
		uint scaledOriginal;
		OutputArgs.InterlockedMax(SnowArgInstanceCountOffset, (KeepBase + KeepCount) * SSPPEyeCount, scaledOriginal);
	}
	GroupMemoryBarrierWithGroupSync();
	if (keep && KeepBase + local < Capacity)
		OutputSnow[KeepBase + local] = snow;
}

uint ReserveSnow(RWByteAddressBuffer args, uint capacity, uint count, out uint index)
{
	index = args.Load(SnowArgRecordCountOffset);
	if (count == 0u)
		return 0u;
	[allow_uav_condition] while (index < capacity)
	{
		uint granted = min(count, capacity - index);
		uint observed;
		args.InterlockedCompareExchange(SnowArgRecordCountOffset, index, index + granted, observed);
		if (observed == index) {
			if (granted < count)
				args.InterlockedAdd(SnowArgDroppedCountOffset, count - granted);
			return granted;
		}
		index = observed;
	}
	args.InterlockedAdd(SnowArgDroppedCountOffset, count);
	return 0u;
}

groupshared uint LandCount[2];
groupshared uint LandBase[2];
groupshared uint LandGranted[2];

[numthreads(64, 1, 1)] void TransferMain(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (lane < 2u)
		LandCount[lane] = 0u;
	GroupMemoryBarrierWithGroupSync();
	SSPPParticleExitEvent event = (SSPPParticleExitEvent)0;
	bool accept = id.x < min(Counters[SSPPEventCountCounter], SSPPEventCapacity);
	if (accept) {
		event = Events[id.x];
		accept = event.EventRoute == SSPPDispatchRoute;
	}
	uint kind = event.CollisionChannel == SSPP_COLLISION_WATER ? 1u : 0u;
	uint local = 0u;
	if (accept)
		InterlockedAdd(LandCount[kind], 1u, local);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u) {
		LandGranted[0] = ReserveSnow(OutputArgs, SolidCapacity, LandCount[0], LandBase[0]);
		LandGranted[1] = ReserveSnow(WaterArgs, WaterCapacity, LandCount[1], LandBase[1]);
		OutputArgs.Store(0, SnowTerminalVertexCount);
		WaterArgs.Store(0, SnowTerminalVertexCount);
		uint scaledSolidOriginal, scaledWaterOriginal;
		OutputArgs.InterlockedMax(SnowArgInstanceCountOffset, (LandBase[0] + LandGranted[0]) * SSPPEyeCount, scaledSolidOriginal);
		WaterArgs.InterlockedMax(SnowArgInstanceCountOffset, (LandBase[1] + LandGranted[1]) * SSPPEyeCount, scaledWaterOriginal);
		InterlockedAdd(Counters[SSPPEventsConsumedCounterBase + SSPPDispatchRoute], LandGranted[0] + LandGranted[1]);
	}
	GroupMemoryBarrierWithGroupSync();
	if (!accept || local >= LandGranted[kind])
		return;
	SnowTerminal snow;
	snow.PositionBirth = float4(event.Position, Now);
	snow.NormalLifetime = float4(event.SurfaceNormal, kind != 0u ? WaterLifetime : SolidLifetime);
	snow.Appearance = float4(event.Radius, event.Amount, event.Variation, 0);
	uint index = LandBase[kind] + local;
	if (kind != 0u)
		WaterSnow[index] = snow;
	else
		OutputSnow[index] = snow;
}
