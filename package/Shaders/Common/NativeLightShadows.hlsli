#ifndef NATIVE_LIGHT_SHADOWS_HLSLI
#define NATIVE_LIGHT_SHADOWS_HLSLI
#include "NativeLightShadowSlot.hlsli"
Texture2DArray<uint> NativeLightShadowWords : register(t57);
Texture2DArray<uint> PreviousNativeLightShadowWords : register(t58);

bool NativeDepthCompatible(uint2 pixel, float depth)
{
	float z = SharedData::DepthTexture.Load(int3(pixel, 0)).x;
	if (z <= 0.0 || z >= 1.0 || depth <= 0.0 || depth >= 1.0) return false;
	float a = SharedData::GetScreenDepth(z);
	float b = SharedData::GetScreenDepth(depth);
	return abs(a - b) <= max(2.0, abs(b) * 0.002);
}
bool ReadNativeLightShadow(Texture2DArray<uint> words, uint index, uint2 pixel, float depth, bool checker, uint phase, out float value)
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
		if (!NativeDepthCompatible(neighbor, depth)) {
			neighbor.x = pixel.x + 1;
			if (neighbor.x >= width * 2u || !NativeDepthCompatible(neighbor, depth)) return false;
		}
		pixel = neighbor;
	}
	if (!NativeDepthCompatible(pixel, depth)) return false;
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
	bool valid = ReadNativeLightShadow(NativeLightShadowWords, index, pixel, depth, checker, phase, now);
	bool history = checker && ReadNativeLightShadow(PreviousNativeLightShadowWords, LightShadowPrevious(packed), pixel, depth, true, phase ^ 1u, old);
	if (valid && history) value = (now + old) * 0.5;
	else if (valid) value = now;
	else if (history) value = old;
	return valid || history;
}
#endif
