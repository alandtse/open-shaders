#ifndef PHYSICAL_SKY_CLOUD_EYE_HLSLI
#define PHYSICAL_SKY_CLOUD_EYE_HLSLI

#include "Common/VR.hlsli"

/** @brief Min (xy) and max (zw) index of one eye in a `frameDim` buffer sampled every `stride` at `phase`. */
int4 CloudEyeBounds(uint eyeIndex, uint2 frameDim, uint stride = 1u, uint phase = 0u)
{
#ifdef VR
	const uint halfWidth = frameDim.x >> 1;
	const bool rightEye = eyeIndex != 0u;
	const uint first = rightEye ? halfWidth : 0u;
	const uint last = rightEye ? frameDim.x - 1u : halfWidth - 1u;
	const uint minimum = rightEye ? (first + stride - 1u - phase) / stride : 0u;
	const uint maximum = last >= phase ? (last - phase) / stride : 0u;
	return int4(int(minimum), 0, int(maximum), int(frameDim.y) - 1);
#else
	return int4(0, 0, int(frameDim.x) - 1, int(frameDim.y) - 1);
#endif
}

/** @brief CloudEyeBounds of the eye owning `pixel`, which must index the `frameDim` frame. */
int4 CloudEyeTexelBounds(uint2 pixel, uint2 frameDim, uint stride = 1u, uint phase = 0u)
{
	return CloudEyeBounds(Stereo::GetEyeIndexFromPixel(pixel, frameDim), frameDim, stride, phase);
}

/** @brief Width, in pixels, of one eye of a packed side-by-side frame. */
float CloudEyeWidth(float frameWidth)
{
#ifdef VR
	return frameWidth * 0.5;
#else
	return frameWidth;
#endif
}

#endif
