#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"

#ifdef NATIVE_LLF
#include "Common/NativeShadowOutput.hlsli"
#define NATIVE_LIGHT_REGISTER_IMPL(slot) t##slot
#define NATIVE_LIGHT_REGISTER(slot) NATIVE_LIGHT_REGISTER_IMPL(slot)
Texture2DArray<float2> NativeCombinedShadow : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_VISIBILITY_SLOT));
Texture2DArray<float> NativeReceiverDistance : register(NATIVE_LIGHT_REGISTER(NATIVE_LIGHT_RECEIVER_DEPTH_SLOT));
#undef NATIVE_LIGHT_REGISTER
#undef NATIVE_LIGHT_REGISTER_IMPL

float ReadNativeShadowMask(uint2 pixel, float distance, bool enabled, bool firstPerson, out bool valid)
{
	valid = false;
	if (!enabled || distance <= 0.0f || !isfinite(distance))
		return 1.0f;
	uint3 extent, receiverExtent;
	NativeCombinedShadow.GetDimensions(extent.x, extent.y, extent.z);
	NativeReceiverDistance.GetDimensions(receiverExtent.x, receiverExtent.y, receiverExtent.z);
	uint3 coord = uint3(pixel, firstPerson ? 1u : 0u);
	if (any(coord >= extent) || any(coord >= receiverExtent))
		return 1.0f;
	float hit = NativeReceiverDistance.Load(int4(coord, 0));
	float2 value = NativeCombinedShadow.Load(int4(coord, 0));
	uint state = uint(value.y);
	valid = isfinite(hit) && hit > 0.0f && abs(hit - distance) <= max(2.0f, distance * 0.002f) &&
		isfinite(value.x) && (state == kSampledShadowValid || state == kSampledShadowNoLight);
	return valid ? saturate(value.x) : 1.0f;
}
#endif
#endif
