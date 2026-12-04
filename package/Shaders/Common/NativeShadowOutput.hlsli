#ifndef NATIVE_SHADOW_OUTPUT_HLSLI
#define NATIVE_SHADOW_OUTPUT_HLSLI
#ifdef __cplusplus
#include <cstdint>
namespace DX12Native::SampledShadow
{
#define NATIVE_SHADOW_CONST inline constexpr uint32_t
#else
#define NATIVE_SHADOW_CONST static const uint
#endif
	// Exactly representable in RG16_FLOAT. Invalid and unlit are distinct.
	NATIVE_SHADOW_CONST kSampledShadowInvalid = 0u;
	NATIVE_SHADOW_CONST kSampledShadowValid = 1u;
	NATIVE_SHADOW_CONST kSampledShadowNoLight = 2u;
	NATIVE_SHADOW_CONST kSampledShadowInsufficient = 3u;
	NATIVE_SHADOW_CONST kSampledShadowDefaultSamples = 8u;
	NATIVE_SHADOW_CONST kSampledShadowMaxSamples = 16u;
#undef NATIVE_SHADOW_CONST
#ifdef __cplusplus
}
#endif
#endif
