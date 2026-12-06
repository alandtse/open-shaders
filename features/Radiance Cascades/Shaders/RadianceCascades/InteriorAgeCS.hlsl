// Interior layer, step 2: fold this frame's accumulated pixels into each cache cell, age the cells
// nobody saw, and drop cells unseen for kCacheEvictFrames so the tables keep room for new ones.
// On InteriorReset it empties the cache and the probes instead (a new cell may reuse coordinates).

#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

RWStructuredBuffer<uint> CacheKeys : register(u0);
RWStructuredBuffer<CacheAccum> CacheAccums : register(u1);
RWStructuredBuffer<CacheEntry> CacheEntries : register(u2);
RWStructuredBuffer<ProbeRecord> Probes : register(u3);

// Share of a cell's stored radiance replaced by each frame that sees it.
static const float kCacheBlend = 0.25;

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint index = dtid.x;
	if (index >= kCacheLevels * kCacheSlots)
		return;

	if (InteriorReset) {
		CacheKeys[index] = 0u;
		CacheAccums[index] = (CacheAccum)0;
		CacheEntry empty;
		empty.radiance = 0;
		empty.age = kCacheEvictFrames;
		CacheEntries[index] = empty;
		if (index < kProbeDim * kProbeDim * kProbeDim)
			Probes[index] = (ProbeRecord)0;
		return;
	}

	const CacheAccum acc = CacheAccums[index];
	CacheEntry entry = CacheEntries[index];

	if (acc.count > 0) {
		const float3 seen = float3(acc.r, acc.g, acc.b) / (acc.count * kCacheFixedScale);
		const bool fresh = entry.age >= kCacheEvictFrames;
		entry.radiance = fresh ? seen : lerp(entry.radiance, seen, kCacheBlend);
		entry.age = 0;
		CacheAccums[index] = (CacheAccum)0;
	} else if (CacheKeys[index] != 0u && CacheKeys[index] != 0xFFFFFFFFu) {
		entry.age += 1.0;
		if (entry.age >= kCacheEvictFrames) {
			// Keep a tombstone so colliding keys remain reachable.
			CacheKeys[index] = 0xFFFFFFFFu;
			entry.radiance = 0;
		}
	} else {
		entry.age = kCacheEvictFrames;
	}
	CacheEntries[index] = entry;
}
