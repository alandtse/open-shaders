#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#include "Common/NativeShadowVisibilityABI.hlsli"
#ifdef __cplusplus
namespace DX12Native
{
#	define NATIVE_POLICY_CONST inline constexpr
#	define NATIVE_POLICY_FUNC inline constexpr
#else
#	define NATIVE_POLICY_CONST static const
#	define NATIVE_POLICY_FUNC
#endif
	NATIVE_POLICY_CONST float kNativeNearExclusionRadius = 16.0f;
	NATIVE_POLICY_CONST float kRayTracedFade = 0.5f;
	NATIVE_POLICY_CONST float kNativeSurfaceShadowReach = 1.2f;

	NATIVE_POLICY_FUNC uint ShadowVisibilityCount(uint lightCount)
	{
		return lightCount < kMaxLightVisibilitySlots ? lightCount : kMaxLightVisibilitySlots;
	}

	NATIVE_POLICY_FUNC uint ShadowVisibilityCapacity(uint count)
	{
		const uint words = (count + kSurfaceLightsPerWord - 1u) / kSurfaceLightsPerWord;
		return words == 1u ? 2u : words;
	}

	NATIVE_POLICY_FUNC uint ShadowVisibilityLayers(uint count, bool shareReceiver)
	{
		// Keep the Texture2DArray binding even on frames with only a receiver slice.
		const uint minimumArrayLayers = 2u;
		return shareReceiver && count == 0u ? minimumArrayLayers : ShadowVisibilityCapacity(count) + (shareReceiver ? 1u : 0u);
	}
#ifdef __cplusplus
}
#endif
#undef NATIVE_POLICY_CONST
#undef NATIVE_POLICY_FUNC
#endif
