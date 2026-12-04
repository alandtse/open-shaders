#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#ifdef __cplusplus
#	include "NativeShadowOffload.hlsli"
#else
#	include "Common/NativeShadowOffload.hlsli"
#endif

#ifdef __cplusplus
namespace DX12Native
{
#	define RT_CONST inline constexpr
#	define RT_FUNC inline constexpr
#else
#	define RT_CONST static const
#	define RT_FUNC
#endif

	RT_CONST uint kDefaultPrimaryReceiverDivisor = 3u;
	RT_CONST uint kMaxPrimaryReceiverDivisor = 6u;
	RT_FUNC uint SanitizePrimaryReceiverDivisor(uint divisor)
	{
		return divisor < 1u ? 1u : (divisor > kMaxPrimaryReceiverDivisor ? kMaxPrimaryReceiverDivisor : divisor);
	}
	RT_FUNC uint PrimaryReceiverExtent(uint extent, uint divisor)
	{
		divisor = SanitizePrimaryReceiverDivisor(divisor);
		return extent / divisor + (extent % divisor != 0u ? 1u : 0u);
	}
	RT_FUNC uint PrimaryReceiverCenter(uint chunk, uint extent, uint divisor)
	{
		divisor = SanitizePrimaryReceiverDivisor(divisor);
		const uint first = chunk * divisor;
		if (first >= extent)
			return extent == 0u ? 0u : extent - 1u;
		const uint span = extent - first < divisor ? extent - first : divisor;
		return first + span / 2u;
	}

	RT_CONST uint kShadowQualityRaw = 4u;
	RT_CONST uint kShadowQualityOffloading = 2u;
	RT_CONST float kRayTracedReach = 1.25f;
	RT_CONST float kRayTracedFade = 0.5f;
	RT_CONST float kNativeSurfaceShadowReach = 1.2f;
	RT_CONST float kNativeSurfaceShadowFalloffCurve = 1.0f;
	RT_CONST float kRayTracedBlend = 0.55f;
	RT_CONST uint kShadowVariantCount = 2u;
	RT_CONST uint kMaxLightVisibilitySlots = 2048u;
	RT_CONST uint kShadowTracePipelineCount = kShadowVariantCount + 1u;

	RT_FUNC uint SanitizeRTQuality(uint quality)
	{
#ifdef __cplusplus
		(void)quality;
#endif
		return kShadowQualityRaw;
	}
	RT_FUNC uint ShadowVariant(uint quality)
	{
		return quality == kShadowQualityOffloading ? 0u : 1u;
	}
	RT_FUNC uint ShadowTraceVariant(uint quality, bool captureSlices)
	{
		return ShadowVariant(quality) + (captureSlices && quality != kShadowQualityOffloading ? 1u : 0u);
	}
	RT_FUNC uint ShadowVisibilityCount(uint lightCount, bool captureSlices)
	{
		return !captureSlices ? 0u : (lightCount < kMaxLightVisibilitySlots ? lightCount : kMaxLightVisibilitySlots);
	}
	RT_FUNC uint ShadowVisibilityCapacity(uint count)
	{
		// One R32_UINT word stores 32 binary emitter-visibility values.
		const uint words = (count + 31u) / 32u;
		return words == 1u ? 2u : words;
	}
	RT_FUNC uint ShadowScale(uint quality)
	{
		return quality == kShadowQualityOffloading ? 2u : 1u;
	}
	RT_FUNC uint ShadowLogicalExtent(uint extent, uint quality)
	{
		return extent / ShadowScale(quality) + (extent % ShadowScale(quality) != 0u ? 1u : 0u);
	}
	RT_FUNC uint ShadowPhysicalWidth(uint logicalWidth, uint quality)
	{
#ifdef __cplusplus
		(void)quality;
#endif
		return logicalWidth;
	}
	RT_FUNC uint ShadowRenderCoordinate(uint logical, uint extent, uint quality)
	{
		const uint scale = ShadowScale(quality);
		const uint pixel = logical * scale + scale / 2u;
		return pixel < extent ? pixel : extent - 1u;
	}
	RT_FUNC uint ShadowTemporalFrames(uint quality)
	{
#ifdef __cplusplus
		(void)quality;
#endif
		return 1u;
	}
#ifdef __cplusplus
}
#endif
#undef RT_CONST
#undef RT_FUNC
#endif
