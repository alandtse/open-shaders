#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#include "NativeShadowVisibilityABI.hlsli"
#ifdef __cplusplus
namespace DX12Native
{
	inline constexpr float kOffloadingNearRadius = 16.0f;
}
#else
static const float kOffloadingNearRadius = 16.0f;
#endif
#endif
