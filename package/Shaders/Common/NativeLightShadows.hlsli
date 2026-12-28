#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI

#ifdef NATIVE_LLF
#	include "Common/NativeLightShadowSlot.hlsli"
#	include "Common/NativeShadowRT.hlsli"
#	define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#	define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2DArray<uint> NativeLightShadowWords : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
#	undef NATIVE_LIGHT_REGISTER
#	undef NATIVE_LIGHT_REGISTER_IMPL

#	if defined(RAYTRACED_ILLUMINATION)
#		include "Common/NativeShadowSignal.hlsli"

uint ReadShadowSignal(uint2 pixel, uint3 extent)
{
	if (!extent.z || any(pixel >= extent.xy))
		return 0;
	return NativeLightShadowWords.Load(int4(pixel, extent.z - 1u, 0));
}

bool NativeDirectionalShadow(uint2 pixel, out float value)
{
	uint3 extent;
	NativeLightShadowWords.GetDimensions(extent.x, extent.y, extent.z);
	const uint signal = ReadShadowSignal(pixel, extent);
	value = VisibilityChannel(signal, 16u);
	return (signal & kSunAvailable) != 0;
}
#	endif

// Overdrive's current-frame DXR mask is the sole local shadow authority, so raster depth, displaced material
// surfaces and receiver normals must not reject its visibility.
struct NativeVisibilityContext
{
	uint2 pixel;
	uint wordCount;
	bool valid;
#	if defined(RAYTRACED_ILLUMINATION)
	float2 visibilityRange;
#	endif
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
#	if defined(RAYTRACED_ILLUMINATION)
		const uint signal = ReadShadowSignal(pixel, extent);
		context.valid = (signal & kShadowAvailable) != 0;
		context.wordCount = extent.z ? extent.z - 1u : 0u;
		context.pixel = uint2(int2(pixel) + ShadowSourceOffset(signal));
		const float raw = VisibilityChannel(signal, 0u);
		const float filtered = VisibilityChannel(signal, 8u);
		const float quantum = 1.0f / kVisibilityByte;
		context.visibilityRange = float2(saturate((filtered - raw) / max(quantum, 1 - raw)),
		                                1 - saturate((raw - filtered) / max(quantum, raw)));
#	endif
	}
	return context;
}

// Never substitute a screen-space ray, raster shadow map or another light's visibility
// for a missing or ineligible slot.
bool NativeLightVisibility(uint index, NativeVisibilityContext context, out float value)
{
	const bool valid = context.valid && index != kNoLightShadow && index < kMaxLightVisibilitySlots && (index / kSurfaceLightsPerWord) < context.wordCount;
	value = 1.0f;
	[branch] if (valid)
	{
		const uint word = NativeLightShadowWords.Load(int4(context.pixel, index / kSurfaceLightsPerWord, 0));
		const uint occlusion = (word >> ((index % kSurfaceLightsPerWord) * kSurfaceVisibilityBits)) & kSurfaceOcclusionMax;
		value = 1.0f - float(occlusion) / float(kSurfaceOcclusionMax);
#	if defined(RAYTRACED_ILLUMINATION)
		value = lerp(context.visibilityRange.x, context.visibilityRange.y, value);
#	endif
	}
	return valid;
}

float NativeSurfaceShadowStrength(float distance, float radius)
{
	const float reach = radius * kNativeSurfaceShadowReach;
	return saturate((reach - distance) / max(reach * kRayTracedFade, 1e-4f));
}
#endif
#endif
