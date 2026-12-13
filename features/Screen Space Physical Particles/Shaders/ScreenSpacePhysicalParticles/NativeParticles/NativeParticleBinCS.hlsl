#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/NativeParticles/NativeParticleLimits.hlsli"

cbuffer NativeBins : register(b4)
{
	uint VisibleBase, Capacity, RenderClass, MaterialCount;
};
StructuredBuffer<uint> VisibleIDs : register(t0);
StructuredBuffer<SSPPParticleAuxState> Auxiliary : register(t1);
StructuredBuffer<uint> Counters : register(t2);
RWStructuredBuffer<uint> Bins : register(u0);
RWByteAddressBuffer Arguments : register(u1);
RWStructuredBuffer<uint> SortedIDs : register(u2);
groupshared uint LocalCounts[SSPP_NATIVE_MATERIAL_LIMIT];
groupshared uint LocalOffsets[SSPP_NATIVE_MATERIAL_LIMIT];

[numthreads(SSPP_NATIVE_MATERIAL_LIMIT, 1, 1)] void CountMain(uint index : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	LocalCounts[lane] = 0;
	GroupMemoryBarrierWithGroupSync();
	if (index < min(Counters[SSPPRenderCounterBase + RenderClass], Capacity)) {
		uint id = VisibleIDs[VisibleBase + index];
		if (id < Capacity) {
			uint material = Auxiliary[id].Flags >> 24;
			if (material < MaterialCount)
				InterlockedAdd(LocalCounts[material], 1);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane < MaterialCount && LocalCounts[lane] != 0)
		InterlockedAdd(Bins[lane], LocalCounts[lane]);
}

	[numthreads(SSPP_NATIVE_MATERIAL_LIMIT, 1, 1)] void PrefixMain(uint lane : SV_GroupIndex)
{
	uint count = lane < MaterialCount ? Bins[lane] : 0;
	LocalCounts[lane] = count;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 1; stride < SSPP_NATIVE_MATERIAL_LIMIT; stride *= 2)
	{
		uint sum = LocalCounts[lane] + (lane >= stride ? LocalCounts[lane - stride] : 0);
		GroupMemoryBarrierWithGroupSync();
		LocalCounts[lane] = sum;
		GroupMemoryBarrierWithGroupSync();
	}
	if (lane < MaterialCount) {
		Arguments.Store4(lane * 16, uint4(4, count * SSPPEyeCount, 0, 0));
		Bins[MaterialCount + lane] = LocalCounts[lane] - count;
		Bins[lane] = 0;
	}
}

[numthreads(SSPP_NATIVE_MATERIAL_LIMIT, 1, 1)] void ScatterMain(uint index : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	LocalCounts[lane] = 0;
	GroupMemoryBarrierWithGroupSync();
	uint id = Capacity, material = MaterialCount, local = 0;
	if (index < min(Counters[SSPPRenderCounterBase + RenderClass], Capacity)) {
		id = VisibleIDs[VisibleBase + index];
		if (id < Capacity) {
			material = Auxiliary[id].Flags >> 24;
			if (material < MaterialCount)
				InterlockedAdd(LocalCounts[material], 1, local);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane < MaterialCount && LocalCounts[lane] != 0) {
		uint offset;
		InterlockedAdd(Bins[lane], LocalCounts[lane], offset);
		LocalOffsets[lane] = Bins[MaterialCount + lane] + offset;
	}
	GroupMemoryBarrierWithGroupSync();
	if (id < Capacity && material < MaterialCount)
		SortedIDs[LocalOffsets[material] + local] = id;
}
