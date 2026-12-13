#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"
StructuredBuffer<float4> Positions : register(t0);
StructuredBuffer<float4> Appearance : register(t1);
StructuredBuffer<uint4> Metadata : register(t2);
StructuredBuffer<float4> Contact : register(t3);
RWStructuredBuffer<uint> Counters : register(u7);
#include "ScreenSpacePhysicalParticles/Core/ParticleVisibility.hlsli"

static const float SSPP_RIBBON_MAXIMUM_LINK_DISTANCE = 48.0f;

groupshared float3 Points[32];
groupshared uint Breaks, Visible, Entries, QueueBase, Alive;

[numthreads(32, 1, 1)] void PrepareMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	uint meta = RibbonMeta(group.x);
	if (lane == 0u)
		Alive = Counters[meta];
	GroupMemoryBarrierWithGroupSync();
	uint alive = Alive;
	if (alive == 0u)
		return;
	if (lane == 0u)
		InterlockedAdd(Counters[RibbonQueueCount + 1u], 1u);
	uint base = RibbonParticleBase + group.x * 32u, id = base + lane;
	Points[lane] = Positions[id].xyz;
	if (lane == 0u) {
		Breaks = RibbonBrokenLinks(alive, Counters[meta + 1u], 0u);
		Visible = 0u;
		Entries = 0u;
	}
	SSPPBeginRenderGroup(lane);
	if (lane < 31u && (alive & (3u << lane)) == (3u << lane)) {
		float3 delta = Points[lane + 1u] - Points[lane];
		float breakupAge = Contact[id].w;
		float separation = max(Appearance[id].x, 0) + max(Appearance[id + 1u].x, 0);
		float distanceSquared = dot(delta, delta);
		bool detached = breakupAge > 0 && min(Positions[id].w, Positions[id + 1u].w) >= breakupAge &&
		                distanceSquared > separation * separation;
		if (detached || !all(isfinite(delta)) || distanceSquared > SSPP_RIBBON_MAXIMUM_LINK_DISTANCE * SSPP_RIBBON_MAXIMUM_LINK_DISTANCE)
			InterlockedOr(Breaks, 1u << lane);
	}
	if ((alive & (1u << lane)) != 0u) {
		float4 size = Appearance[id];
		size.x += SSPP_RIBBON_MAXIMUM_LINK_DISTANCE;
		if (SSPPVisibleRenderClass(Metadata[id].y, Positions[id], size) != SSPP_INVALID_ID)
			InterlockedOr(Visible, 1u);
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u)
		Counters[meta + 1u] = Breaks;
	if (Visible == 0u)
		return;
	uint before = Breaks & ((1u << lane) - 1u);
	uint start = before == 0u ? 0u : (uint)firstbithigh(before) + 1u;
	uint end = (uint)firstbitlow(Breaks & (0xffffffffu << lane));
	bool emit = (alive & (1u << lane)) != 0u && (lane < end || start == end);
	if (emit)
		InterlockedOr(Entries, 1u << lane);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u)
		InterlockedAdd(Counters[RibbonQueueCount], countbits(Entries), QueueBase);
	GroupMemoryBarrierWithGroupSync();
	if (emit) {
		uint entry = QueueBase + countbits(Entries & ((1u << lane) - 1u));
		uint dst = RibbonQueueBase + entry * 4u;
		Counters[dst] = base + start;
		Counters[dst + 1u] = base + end;
		Counters[dst + 2u] = id;
		Counters[dst + 3u] = asuint(Appearance[id].w);
	}
}
