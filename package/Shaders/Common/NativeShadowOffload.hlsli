#ifndef NATIVE_SHADOW_OFFLOAD_HLSLI
#define NATIVE_SHADOW_OFFLOAD_HLSLI

#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	using uint = uint32_t;
	inline constexpr float kOffloadingNearRadius = 16.0f;
}
#else
static const float kOffloadingNearRadius = 16.0f;
#endif
#endif
