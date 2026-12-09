// Interior layer, step 1: fold last frame's accumulated pixels into each cache bin, age the bins
// nobody saw (faster when the camera now sees through their cell), and drop bins unseen for
// kCacheEvictAge so the tables keep room for new ones.
// On InteriorReset it empties the cache and the probes instead (a new cell may reuse coordinates).

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

Texture2D<float4> DepthNormal : register(t0);

RWStructuredBuffer<uint> CacheKeys : register(u0);
RWStructuredBuffer<CacheAccum> CacheAccums : register(u1);
RWStructuredBuffer<CacheBin> CacheBins : register(u2);
RWStructuredBuffer<ProbeRecord> Probes : register(u3);
RWStructuredBuffer<ProbeRecord> Cycles : register(u4);

// Share of a bin's stored radiance replaced by each frame that sees it.
static const float kCacheBlend = 0.25;
static const uint kSlabGeneration = 32;  // frames between slab mask turnovers

bool SeenThrough(uint key, uint level)
{
	const float size = kCacheCellSize[level];
	const int3 cell = CacheCell(key, (int3)floor(FrameBuffer::CameraPosAdjust[0].xyz / size));
	const float3 centre = FrameBuffer::WorldToView((cell + 0.5) * size - FrameBuffer::CameraPosAdjust[0].xyz);
	const float radius = 0.87 * size;
	if (centre.z <= radius)
		return false;
	const float2 pixel = (centre.xy / centre.z - NDCToViewAdd) / NDCToViewMul * WorkSize;
	if (any(pixel < 0) || any(pixel >= (float2)WorkSize))
		return false;
	return DepthNormal[(uint2)pixel].x > centre.z + radius;
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint index = dtid.x;
	if (index >= kCacheLevels * kCacheSlots)
		return;

	if (InteriorReset) {
		CacheKeys[index] = 0u;
		CacheBin empty;
		empty.radiance = 0u;
		empty.state = kCacheEvictAge;
		[unroll] for (uint f = 0; f < kCacheFaces; ++f)
		{
			CacheAccums[index * kCacheFaces + f] = (CacheAccum)0;
			CacheBins[index * kCacheFaces + f] = empty;
		}
		if (index < kProbeDim * kProbeDim * kProbeDim) {
			Probes[index] = (ProbeRecord)0;
			Cycles[index] = (ProbeRecord)0;
		}
		return;
	}

	const uint key = CacheKeys[index];
	if (key == 0u)
		return;
	const uint level = index / kCacheSlots;
	if (key == kCacheTombstone) {
		if (CacheKeys[level * kCacheSlots + ((index + 1) & (kCacheSlots - 1))] == 0u)
			CacheKeys[index] = 0u;
		return;
	}

	const uint ageStep = SeenThrough(key, level) ? kCacheSeeThroughAge : 1u;
	const bool turnover = (FrameIndex % kSlabGeneration) == 0;
	bool alive = false;
	[unroll] for (uint f = 0; f < kCacheFaces; ++f)
	{
		const uint binIndex = index * kCacheFaces + f;
		const CacheAccum acc = CacheAccums[binIndex];
		CacheBin bin = CacheBins[binIndex];
		uint age = bin.state & 0xFFFFu;
		uint slabs = bin.state >> 16;
		// An unseen bin keeps its last observed occupancy for the same lifetime as its radiance.
		// A new nonempty generation replaces that mask; age/see-through eviction clears both.
		if (turnover && (slabs & 0xFFu) != 0u)
			slabs = (slabs & 0xFFu) << 8;

		if (acc.count > 0) {
			const float3 seen = float3(acc.r, acc.g, acc.b) / (acc.count * kCacheFixedScale);
			bin.radiance = PackRadiance(age >= kCacheEvictAge ? seen : lerp(UnpackRadiance(bin.radiance), seen, kCacheBlend));
			bin.state = slabs << 16;
			CacheAccums[binIndex] = (CacheAccum)0;
			CacheBins[binIndex] = bin;
			alive = true;
		} else if (age < kCacheEvictAge) {
			age = min(age + ageStep, kCacheEvictAge);
			bin.state = age < kCacheEvictAge ? ((slabs << 16) | age) : kCacheEvictAge;
			CacheBins[binIndex] = bin;
			alive = alive || age < kCacheEvictAge;
		}
	}
	if (!alive)
		CacheKeys[index] = kCacheTombstone;
}
