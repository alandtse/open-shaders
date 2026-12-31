#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#if defined(__cplusplus) || defined(RTI_PIPELINE)
#	include "Common/NativeReceiverGrid.hlsli"
#endif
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
#if defined(__cplusplus) || defined(RTI_PIPELINE)
	NATIVE_POLICY_CONST uint kShareReceiver = 1u;
	NATIVE_POLICY_CONST uint kShareMaterial = 1u << 4;
	NATIVE_POLICY_CONST uint kQuarterShadow = 1u << 1;
	NATIVE_POLICY_CONST uint kCheckerShadow = 1u << 2;
	NATIVE_POLICY_CONST uint kStochasticShadow = 1u << 3;
	NATIVE_POLICY_CONST uint kShadowTileAxis = 8u;

	// Plane zero owns the shadow rays. Other planes supply full-rate camera guides without splitting the shadow waves.
	NATIVE_POLICY_FUNC uint ShadowPixelX(uint x, uint y, uint plane, uint frame, uint flags, uint width)
	{
		const bool checker = (flags & kCheckerShadow) != 0u;
		const uint column = checker ? x * kCheckerPhases + (y + frame + plane) % kCheckerPhases : x;
		const uint offset = checker ? plane / kCheckerPhases : plane;
		const uint rotation = QuarterCoordinate(column, QuarterLane(frame, checker, kShadowLane) % kIlluminationScale, width);
		return (flags & kQuarterShadow) ? rotation ^ (offset % kIlluminationScale) : column;
	}

	NATIVE_POLICY_FUNC uint ShadowPixelY(uint y, uint plane, uint frame, uint flags, uint height)
	{
		const bool checker = (flags & kCheckerShadow) != 0u;
		const uint offset = checker ? plane / kCheckerPhases : plane;
		const uint rotation = QuarterCoordinate(y, QuarterLane(frame, checker, kShadowLane) / kIlluminationScale, height);
		return (flags & kQuarterShadow) ? rotation ^ (offset / kIlluminationScale) : y;
	}
#endif

	NATIVE_POLICY_FUNC uint ShadowVisibilityCount(uint lightCount)
	{
		return lightCount < kMaxLightVisibilitySlots ? lightCount : kMaxLightVisibilitySlots;
	}

	NATIVE_POLICY_CONST uint kMinVisibilityWords = 2u;

	NATIVE_POLICY_FUNC uint ShadowVisibilityWords(uint count)
	{
		return (count + kSurfaceLightsPerWord - 1u) / kSurfaceLightsPerWord;
	}

	NATIVE_POLICY_FUNC uint ShadowVisibilityCapacity(uint count)
	{
		const uint words = ShadowVisibilityWords(count);
		return words == 1u ? kMinVisibilityWords : words;
	}
#ifdef __cplusplus
}
#endif
#undef NATIVE_POLICY_CONST
#undef NATIVE_POLICY_FUNC
#endif
