#ifndef NATIVE_CLUSTER_LAYOUT_HLSLI
#define NATIVE_CLUSTER_LAYOUT_HLSLI

#define NATIVE_CLUSTER_THREADS 64
#define NATIVE_PATCH_ADDRESS_BITS 22u
#define NATIVE_PATCH_MASK_BITS 8u

#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	inline constexpr uint32_t kRasterPatchAddressBits = NATIVE_PATCH_ADDRESS_BITS;
	inline constexpr uint32_t kRasterPatchMaskBits = NATIVE_PATCH_MASK_BITS;
	inline constexpr uint32_t kClusterTextureWidth = 2048;
	inline constexpr uint32_t kClusterHeaderWords = 12;
	inline constexpr uint32_t kFroxelTextureRows = 8192;
	inline constexpr uint32_t kClusterLightLimit = 1024;
	inline constexpr uint32_t kClusterDirectIndices = 32;
	inline constexpr uint32_t kClusterStorageWords = 1 + 2 * (kClusterLightLimit / 32) + kClusterDirectIndices;
	inline constexpr uint32_t kClusterThreads = NATIVE_CLUSTER_THREADS;
}
#else
static const uint kClusterTextureWidth = 2048;
static const uint kClusterHeaderWords = 12;
static const uint kNativeUnculledOffset = 0x80000000u;
static const uint kNativeUnculledCluster = 0xffffffffu;
static const uint kFroxelTextureRows = 8192;
static const uint kClusterLightLimit = 1024;

static const uint kClusterMaskWords = kClusterLightLimit / 32;
static const uint kClusterDirectIndices = 32;
static const uint kClusterStorageWords = 1 + 2 * kClusterMaskWords + kClusterDirectIndices;

uint2 NativeClusterTexel(uint offset)
{
	return uint2(offset % kClusterTextureWidth, offset / kClusterTextureWidth);
}
uint NativeClusterOffset(uint cluster)
{
	return kClusterHeaderWords + cluster * kClusterStorageWords;
}

bool NativeClusterWorldIndex(Texture2D<uint> words, float3 world, out uint cluster)
{
	cluster = 0;
	const float3 origin = asfloat(uint3(words.Load(int3(0, 0, 0)), words.Load(int3(1, 0, 0)), words.Load(int3(2, 0, 0))));
	const float3 inverseCell = asfloat(uint3(words.Load(int3(3, 0, 0)), words.Load(int3(4, 0, 0)), words.Load(int3(5, 0, 0))));
	const uint3 size = uint3(words.Load(int3(6, 0, 0)), words.Load(int3(7, 0, 0)), words.Load(int3(8, 0, 0)));
	const float3 tile = floor((world - origin) * inverseCell);
	if (!all(isfinite(tile)) || any(tile < 0.0) || any(tile >= float3(size)))
		return false;
	const uint3 index = uint3(tile);
	cluster = index.x + size.x * (index.y + size.y * index.z);
	return true;
}

static const uint kPackedClusterBase = 9u;
static const uint kPackedClusterStride = 10u;

uint NativePackedLightIndex(Texture2D<uint> words, uint cluster, uint ordinal)
{
	const uint base = words.Load(int3(kPackedClusterBase, 0, 0));
	const uint stride = words.Load(int3(kPackedClusterStride, 0, 0));
	const uint pair = words.Load(int3(NativeClusterTexel(base + cluster * stride + (ordinal >> 1u)), 0));
	return (pair >> ((ordinal & 1u) * 16u)) & 0xffffu;
}

uint NativeClusterLightIndex(Texture2D<uint> words, uint cluster, uint ordinal)
{
	const uint base = NativeClusterOffset(cluster) + 1;
	uint result = 0;
	[branch] if (ordinal < kClusterDirectIndices)
	{
		result = words.Load(int3(NativeClusterTexel(base + 2 * kClusterMaskWords + ordinal), 0));
	}
	else
	{
		uint lo = 0, hi = kClusterMaskWords - 1;
		[unroll] for (uint level = 0; level < 5; ++level)
		{
			uint mid = (lo + hi) / 2;
			if (words.Load(int3(NativeClusterTexel(base + 2 * mid + 1), 0)) <= ordinal)
				lo = mid + 1;
			else
				hi = mid;
		}
		uint mask = words.Load(int3(NativeClusterTexel(base + 2 * lo), 0));
		uint preceding = lo ? words.Load(int3(NativeClusterTexel(base + 2 * lo - 1), 0)) : 0;
		uint rank = ordinal - preceding;
		uint bit = 0;
		[unroll] for (uint width = 16; width > 0; width >>= 1)
		{
			uint below = countbits(mask & ((1u << width) - 1));
			if (rank >= below) {
				rank -= below;
				mask >>= width;
				bit += width;
			}
		}
		result = 32 * lo + bit;
	}
	return result;
}
uint3 NativeFroxelTexel(uint offset)
{
	const uint row = offset / kClusterTextureWidth;
	return uint3(offset % kClusterTextureWidth, row % kFroxelTextureRows, row / kFroxelTextureRows);
}
#endif
#endif
