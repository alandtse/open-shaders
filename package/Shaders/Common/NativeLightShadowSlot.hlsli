#ifndef NATIVE_LIGHT_SHADOW_SLOT_HLSLI
#define NATIVE_LIGHT_SHADOW_SLOT_HLSLI

#define NATIVE_LIGHT_VISIBILITY_SLOT 32
#define NATIVE_LIGHT_RECEIVER_DEPTH_SLOT 33
#define NATIVE_LIGHT_HISTORY_CLUSTER_SLOT 37
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	inline constexpr uint32_t kNoLightShadow = 0x3fffffffu;
}
#else
static const uint kNoLightShadow = 0x3fffffffu;
#endif
#endif
