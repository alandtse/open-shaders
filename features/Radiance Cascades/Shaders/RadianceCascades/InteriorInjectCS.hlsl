// Interior layer, step 1: drop a sixteenth of this frame's work pixels (a rotating 4x4 pattern)
// into the world-space surface cache. Each pixel adds its lit radiance to the cell holding it at
// every cache level, inserting the cell into that level's hash table if it is new.

#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Radiance : register(t1);

RWStructuredBuffer<uint> CacheKeys : register(u0);
RWStructuredBuffer<CacheAccum> CacheAccums : register(u1);
RWStructuredBuffer<CacheBin> CacheBins : register(u2);

// Linear luminance a single pixel may add (bright lights stay bright, fireflies stop dominating).
static const float kMaxInjectLuminance = 8.0;
static const float kMaxInjectChannel = 16.0;
static const uint2 kCellPick[16] = {
	uint2(0, 0), uint2(2, 2), uint2(2, 0), uint2(0, 2), uint2(1, 1), uint2(3, 3), uint2(3, 1), uint2(1, 3),
	uint2(1, 0), uint2(3, 2), uint2(3, 0), uint2(1, 2), uint2(0, 1), uint2(2, 3), uint2(2, 1), uint2(0, 3)
};

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 cellPick = kCellPick[FrameIndex & 15];
	const uint2 pixel = dtid.xy * 4 + cellPick;
	if (any(pixel >= WorkSize))
		return;

	const float4 dn = DepthNormal[pixel];
	const float viewZ = dn.x;
	if (viewZ <= max(SharedData::CameraData.y, kFirstPersonDepth) || viewZ > 1e6)
		return;

	const float3 posWS = FrameBuffer::ViewToWorld(WorkToViewPosition(pixel + 0.5, viewZ)) + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 normalWS = FrameBuffer::ViewToWorld(dn.yzw, false);
	const float3 steep = abs(normalWS);
	const uint axis = steep.x >= steep.y ? (steep.x >= steep.z ? 0 : 2) : (steep.y >= steep.z ? 1 : 2);
	const uint face = axis * 2 + (normalWS[axis] < 0 ? 1 : 0);
	const float4 sampleRadiance = Radiance.Load(int3(pixel, 0));
	if (sampleRadiance.a <= 0)
		return;
	float3 L = sampleRadiance.rgb / sampleRadiance.a;
	const float lum = dot(L, float3(0.2126, 0.7152, 0.0722));
	L *= kMaxInjectLuminance / max(lum, kMaxInjectLuminance);
	L *= kMaxInjectChannel / max(max(L.r, max(L.g, L.b)), kMaxInjectChannel);
	const float dither = frac(52.9829189 * frac(dot(pixel + (FrameIndex & 63) * 5.588238, float2(0.06711056, 0.00583715))));
	const uint3 fixedL = (uint3)(L * kCacheFixedScale + dither);

	[unroll] for (uint level = 0; level < kCacheLevels; ++level)
	{
		if (viewZ >= kCacheRange[level])
			continue;
		const float3 cellPos = posWS / kCacheCellSize[level];
		const uint slab = (uint)clamp(frac(cellPos[axis]) * kCacheSlabs, 0.0, kCacheSlabs - 1.0);
		const uint key = CacheKey((int3)floor(cellPos));
		const uint start = CacheHash(key);
		[loop] for (uint attempt = 0; attempt < kCacheMaxProbe; ++attempt)
		{
			uint target = 0xFFFFFFFFu;
			uint expected = 0u;
			[loop] for (uint i = 0; i < kCacheMaxProbe; ++i)
			{
				const uint index = level * kCacheSlots + ((start + i) & (kCacheSlots - 1));
				uint stored;
				InterlockedOr(CacheKeys[index], 0u, stored);
				if (stored == key) {
					target = index;
					expected = key;
					break;
				}
				if (target == 0xFFFFFFFFu && (stored == 0u || stored == kCacheTombstone)) {
					target = index;
					expected = stored;
				}
				if (stored == 0u)
					break;
			}
			if (target == 0xFFFFFFFFu)
				break;
			uint previous;
			InterlockedCompareExchange(CacheKeys[target], expected, key, previous);
			if (previous == expected || previous == key) {
				const uint bin = target * kCacheFaces + face;
				InterlockedAdd(CacheAccums[bin].r, fixedL.r);
				InterlockedAdd(CacheAccums[bin].g, fixedL.g);
				InterlockedAdd(CacheAccums[bin].b, fixedL.b);
				InterlockedAdd(CacheAccums[bin].count, 1u);
				InterlockedOr(CacheBins[bin].state, 1u << (16 + slab));
				break;
			}
		}
	}
}
