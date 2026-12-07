#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	using uint = uint32_t;
#	define RT_CONST inline constexpr
#	define RT_FUNC inline constexpr
#else
#	define RT_CONST static const
#	define RT_FUNC
#endif

	RT_CONST float kOffloadingNearRadius = 16.0f;
	RT_CONST float kRayTracedFade = 0.5f;
	RT_CONST float kNativeSurfaceShadowReach = 1.2f;
	RT_CONST uint kMaxLightVisibilitySlots = 2048u;
	RT_CONST uint kSurfaceVisibilityBits = 2u;
	RT_CONST uint kSurfaceLightsPerWord = 32u / kSurfaceVisibilityBits;
	RT_CONST uint kSurfaceOcclusionMax = (1u << kSurfaceVisibilityBits) - 1u;

	RT_FUNC uint ShadowVisibilityCount(uint lightCount)
	{
		return lightCount < kMaxLightVisibilitySlots ? lightCount : kMaxLightVisibilitySlots;
	}

	RT_FUNC uint ShadowVisibilityCapacity(uint count)
	{
		// Keep a texture array for even a single visibility word.
		const uint words = (count + kSurfaceLightsPerWord - 1u) / kSurfaceLightsPerWord;
		return words == 1u ? 2u : words;
	}
#ifdef __cplusplus
}
#endif
#undef RT_CONST
#undef RT_FUNC
#endif
