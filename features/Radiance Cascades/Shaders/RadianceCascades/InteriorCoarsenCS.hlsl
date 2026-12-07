// Interior layer, step 3: rebuild a coarse cache level as the mean of its live finer bins, finest first.

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

#ifndef COARSE_LEVEL
#	define COARSE_LEVEL 1
#endif

StructuredBuffer<uint> CacheKeys : register(t0);

RWStructuredBuffer<CacheBin> CacheBins : register(u0);

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= kCacheSlots)
		return;
	const uint index = COARSE_LEVEL * kCacheSlots + dtid.x;
	const uint key = CacheKeys[index];
	if (key == 0u || key == kCacheTombstone)
		return;

	const int3 cell = CacheCell(key, (int3)floor(FrameBuffer::CameraPosAdjust[0].xyz / kCacheCellSize[COARSE_LEVEL]));
	float3 sum[6] = { float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0) };
	float count[6] = { 0, 0, 0, 0, 0, 0 };
	[loop] for (uint child = 0; child < 64; ++child)
	{
		const int slot = FindCacheSlot(CacheKeys, COARSE_LEVEL - 1, cell * 4 + int3(child & 3u, (child >> 2) & 3u, child >> 4));
		if (slot < 0)
			continue;
		[unroll] for (uint f = 0; f < kCacheFaces; ++f)
		{
			const CacheBin bin = CacheBins[(uint)slot * kCacheFaces + f];
			if (LiveBin(bin)) {
				sum[f] += UnpackRadiance(bin.radiance);
				count[f] += 1.0;
			}
		}
	}
	[unroll] for (uint f = 0; f < kCacheFaces; ++f)
	{
		const uint binIndex = index * kCacheFaces + f;
		if (count[f] > 0 && LiveBin(CacheBins[binIndex]))
			CacheBins[binIndex].radiance = PackRadiance(sum[f] / count[f]);
	}
}
