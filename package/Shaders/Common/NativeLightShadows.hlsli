#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
#	include "Common/NativeShadowVisibilityABI.hlsli"
#	define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#	define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2DArray<uint> NativeLightShadowWords : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
#	undef NATIVE_LIGHT_REGISTER
#	undef NATIVE_LIGHT_REGISTER_IMPL

// Overdrive's current-frame DXR mask is the sole local shadow authority.
// Raster depth, displaced material surfaces and receiver normals must not
// reject its visibility. The CPU binds only the matching world-view frame.
struct NativeVisibilityContext
{
	uint2 pixel;
	uint wordCount;
	bool valid;
};

NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, bool enabled)
{
	NativeVisibilityContext context = (NativeVisibilityContext)0;
	[branch] if (enabled)
	{
		uint3 extent;
		NativeLightShadowWords.GetDimensions(extent.x, extent.y, extent.z);
		context.pixel = pixel;
		context.wordCount = extent.z;
		context.valid = all(pixel < extent.xy) && extent.z != 0u;
	}
	return context;
}

// A missing or ineligible slot contributes no shadow. Never substitute
// a screen-space ray, raster shadow map or another light's visibility.
bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	const bool valid = context.valid && index != kNoLightShadow && index < kMaxLightVisibilitySlots && (index / kSurfaceLightsPerWord) < context.wordCount;
	value = 1.0f;
	[branch] if (valid)
	{
		const uint word = NativeLightShadowWords.Load(int4(context.pixel, index / kSurfaceLightsPerWord, 0));
		const uint occlusion = (word >> ((index % kSurfaceLightsPerWord) * kSurfaceVisibilityBits)) & kSurfaceOcclusionMax;
		value = 1.0f - float(occlusion) / float(kSurfaceOcclusionMax);
	}
	return valid;
}

// The per-light mask stores quantized occlusion; preserve the existing radius fade.
float NativeSurfaceShadowStrength(float distance, float radius)
{
	const float reach = radius * SharedData::lightLimitFixSettings.NativeShadowReach;
	return saturate((reach - distance) / max(reach * SharedData::lightLimitFixSettings.NativeShadowFade, 1e-4f));
}
#else
struct NativeVisibilityContext
{
	uint unused;
};
NativeVisibilityContext PrepareNativeLightVisibility(uint2 pixel, bool enabled)
{
	return (NativeVisibilityContext)0;
}
bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	value = 1.0f;
	return false;
}
#endif
#endif
