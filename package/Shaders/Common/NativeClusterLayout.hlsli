#ifndef NATIVE_CLUSTER_LAYOUT_HLSLI
#define NATIVE_CLUSTER_LAYOUT_HLSLI

#define NATIVE_CLUSTER_THREADS 64

#ifdef __cplusplus
#include <cstdint>
namespace DX12Native
{
	inline constexpr uint32_t kClusterTextureWidth = 2048;
	inline constexpr uint32_t kFroxelTextureRows = 8192;
	inline constexpr uint32_t kClusterLightLimit = 128;
	inline constexpr uint32_t kClusterThreads = NATIVE_CLUSTER_THREADS;
}
#else
static const uint kClusterTextureWidth = 2048;
static const uint kFroxelTextureRows = 8192;
static const uint kClusterLightLimit = 128;

uint2 NativeClusterTexel(uint offset)
{
	return uint2(offset % kClusterTextureWidth, offset / kClusterTextureWidth);
}
uint3 NativeFroxelTexel(uint offset)
{
	const uint row = offset / kClusterTextureWidth;
	return uint3(offset % kClusterTextureWidth, row % kFroxelTextureRows, row / kFroxelTextureRows);
}
#endif
#endif
