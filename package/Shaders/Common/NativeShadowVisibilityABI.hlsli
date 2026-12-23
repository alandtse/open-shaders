#ifndef NATIVE_SHADOW_VISIBILITY_ABI_HLSLI
#define NATIVE_SHADOW_VISIBILITY_ABI_HLSLI
#ifdef __cplusplus
#	include <cstdint>
namespace DX12Native
{
	using uint = uint32_t;
#	define RT_CONST inline constexpr
#else
#	define RT_CONST static const
#endif

	RT_CONST uint kMaxLightVisibilitySlots = 2048u;
	RT_CONST uint kSurfaceVisibilityBits = 2u;
	RT_CONST uint kSurfaceLightsPerWord = 32u / kSurfaceVisibilityBits;
	RT_CONST uint kSurfaceOcclusionMax = (1u << kSurfaceVisibilityBits) - 1u;

#ifdef __cplusplus
}
#endif
#undef RT_CONST
#endif
