#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "Common/NativeLightShadowSlot.hlsli"
Texture2DArray<uint> NativeLightShadowWords : register(t57);
Texture2DArray<uint> PreviousNativeLightShadowWords : register(t58);
Texture2D<float> NativeLightReceiverDepth : register(t59);
// t60: Terrain Shadows; t61: LOD Shadows ray bounds.
Texture2D<float> PreviousNativeLightReceiverDepth : register(t62);

bool NativeDepthCompatible(Texture2D<float> receiverDepth, uint2 pixel, float depth)
{
	uint width, height;
	receiverDepth.GetDimensions(width, height);
	if (pixel.x >= width || pixel.y >= height) return false;
	float z = receiverDepth.Load(int3(pixel, 0));
	if (z <= 0.0 || z >= 1.0 || depth <= 0.0 || depth >= 1.0) return false;
	float a = SharedData::GetScreenDepth(z);
	float b = SharedData::GetScreenDepth(depth);
	return abs(a - b) <= max(2.0, abs(b) * 0.002);
}
bool ReadNativeLightShadow(Texture2DArray<uint> words, Texture2D<float> receiverDepth, uint index, uint2 pixel, float depth, bool checker, uint phase, out float value)
{
	value = 1.0;
	if (index == kNoLightShadowIndex) return false;
	uint width, height, layers;
	words.GetDimensions(width, height, layers);
	if (pixel.y >= height || index / 32u >= layers || pixel.x >= width * (checker ? 2u : 1u)) return false;
	if (checker && ((pixel.x ^ pixel.y ^ phase) & 1u)) {
		uint2 neighbor = pixel;
		if (pixel.x > 0) neighbor.x--;
		else neighbor.x++;
		if (!NativeDepthCompatible(receiverDepth, neighbor, depth)) {
			neighbor.x = pixel.x + 1;
			if (neighbor.x >= width * 2u || !NativeDepthCompatible(receiverDepth, neighbor, depth)) return false;
		}
		pixel = neighbor;
	}
	if (!NativeDepthCompatible(receiverDepth, pixel, depth)) return false;
	if (checker) pixel.x /= 2u;
	uint bits = words.Load(int4(pixel, index / 32u, 0));
	value = (bits & (1u << (index & 31u))) ? 0.0 : 1.0;
	return true;
}
bool NativeLightVisibility(uint packed, uint2 pixel, float depth, out float value)
{
	value = 1.0;
	uint index = LightShadowCurrent(packed);
	if (index == kNoLightShadowIndex) return false;
	bool checker = (packed & kLightShadowCheckerboard) != 0u;
	uint phase = (packed & kLightShadowPhase) != 0u ? 1u : 0u;
	float now, old;
	bool valid = ReadNativeLightShadow(NativeLightShadowWords, NativeLightReceiverDepth, index, pixel, depth, checker, phase, now);
	bool history = checker && ReadNativeLightShadow(PreviousNativeLightShadowWords, PreviousNativeLightReceiverDepth, LightShadowPrevious(packed), pixel, depth, true, phase ^ 1u, old);
	if (valid && history) value = (now + old) * 0.5;
	else if (valid) value = now;
	else if (history) value = old;
	return valid || history;
}
#endif
