#ifndef NATIVE_CLUSTER_LAYOUT_HLSLI
#define NATIVE_CLUSTER_LAYOUT_HLSLI

#define NATIVE_CLUSTER_THREADS 64

#ifdef __cplusplus
#include <cstdint>
namespace DX12Native
{
	inline constexpr uint32_t kClusterTextureWidth = 2048;
	inline constexpr uint32_t kClusterLightLimit = 128;
	inline constexpr uint32_t kClusterThreads = NATIVE_CLUSTER_THREADS;
}
#else
static const uint kClusterTextureWidth = 2048;
static const uint kClusterLightLimit = 128;

uint2 NativeClusterTexel(uint offset)
{
	return uint2(offset % kClusterTextureWidth, offset / kClusterTextureWidth);
}
#endif
#endif
