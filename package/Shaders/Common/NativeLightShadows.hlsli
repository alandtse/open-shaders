#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
#include "Common/NativeShadowRT.hlsli"
#	define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#	define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2DArray<uint> NativeLightShadowWords : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
Texture2D<float> NativeLightReceiverDepth : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT));
#	undef NATIVE_LIGHT_REGISTER
#	undef NATIVE_LIGHT_REGISTER_IMPL

// Full-density, current-frame visibility. Validate the matching receiver
// once outside the light loop, then read one bit for each applicable light.
struct NativeVisibilityContext
{
	uint2 pixel;
	uint wordCount;
	bool valid;
};

NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float distance, bool enabled)
{
	NativeVisibilityContext context = (NativeVisibilityContext)0;
	[branch] if (enabled && isfinite(distance) && distance > 0.0) {
		uint3 extent;
		NativeLightShadowWords.GetDimensions(extent.x, extent.y, extent.z);
		uint2 depthExtent;
		NativeLightReceiverDepth.GetDimensions(depthExtent.x, depthExtent.y);
		if (all(pixel < extent.xy) && all(pixel < depthExtent) && extent.z != 0u) {
			float hit = abs(NativeLightReceiverDepth.Load(int3(pixel, 0)));
			context.valid = isfinite(hit) && hit > 0.0 &&
				abs(hit - distance) <= max(2.0, distance * 0.002);
			context.pixel = pixel;
			context.wordCount = extent.z;
		}
	}
	return context;
}

bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	const bool valid = context.valid && index != kNoLightShadow && index < kMaxLightVisibilitySlots && (index >> 5u) < context.wordCount;
	uint word = 0u;
	[branch] if (valid)
		word = NativeLightShadowWords.Load(int4(context.pixel, index >> 5u, 0));
	value = (word & (1u << (index & 31u))) == 0u ? 1.0 : 0.0;
	return valid;
}
// The per-light mask stores binary occlusion; apply the radius fade at consumption.
float NativeSurfaceShadowStrength(float distance, float radius)
{
	const float reach = radius * kNativeSurfaceShadowReach;
	// Curve 1.0: linear over the outer half of the shadow radius.
	return saturate((reach - distance) / max(reach * kRayTracedFade, 1e-4f));
}

#else
struct NativeVisibilityContext
{
	uint unused;
};
NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, float distance, bool enabled)
{
	return (NativeVisibilityContext)0;
}
bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	value = 1.0;
	return false;
}
#endif
#endif
