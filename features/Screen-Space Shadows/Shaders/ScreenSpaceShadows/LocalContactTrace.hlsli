// Short screen-space ray toward a local light, shared by LocalContactCS.hlsl and the water shader.
// The includer defines CONTACT_DEPTH(pixel), the scene depth at a packed pixel.

#ifndef __LOCAL_CONTACT_TRACE_HLSLI__
#define __LOCAL_CONTACT_TRACE_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"

namespace LocalContact
{
	static const float MAX_DISTANCE = 1024.0;  // View depth beyond which the shadows are too small to see. Mirrors ScreenSpaceShadows::CONTACT_MAX_DISTANCE
	static const float FADE_START = 768.0;
	static const float RANGE = 0.5;  // Fraction of a light's radius its contact shadows reach. Mirrors ScreenSpaceShadows::CONTACT_RANGE
	static const uint STEPS = 6;
	// Nearer depth belongs to the first-person model, whose depth range is not the world's, or to a headset's hidden area.
#if defined(VR)
	static const float MIN_SURFACE_DEPTH = VR_FP_Z;
#else
	static const float MIN_SURFACE_DEPTH = 16.5;
#endif

	/** @brief Trace length for a light: a third of a metre for a candle, twice that for a forge or larger. Longer rays cast furniture across the room. */
	float GetReach(float lightRadius)
	{
		return clamp(lightRadius * (24.0 / 256.0), 24.0, 48.0);
	}

	/** @brief Fades the shadows out with view depth. */
	float GetDistanceFade(float viewZ)
	{
		return saturate((MAX_DISTANCE - viewZ) / (MAX_DISTANCE - FADE_START));
	}

	/** @brief Distance a ray starts off the surface, scaled with depth error. */
	float GetOriginOffset(float viewZ)
	{
		return max(1.0, 0.004 * viewZ);
	}

	float2 PackedRenderSize()
	{
		return SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
	}

	// Render size of one eye.
	float2 RenderSize()
	{
		float2 size = PackedRenderSize();
#if defined(VR)
		size.x *= 0.5;
#endif
		return size;
	}

	uint EyeFromPixel(int2 pixel)
	{
		return Stereo::GetEyeIndexFromPixel(uint2(pixel), uint2(PackedRenderSize() + 0.5));
	}

	// First packed pixel of an eye.
	int2 EyeOrigin(uint eye)
	{
		return int2(eye * (uint(PackedRenderSize().x + 0.5) >> 1), 0);
	}

	// Packed pixel at an eye-local UV.
	int2 EyePixel(float2 uv, uint eye)
	{
		return int2(min(uv * RenderSize(), RenderSize() - 1.0)) + EyeOrigin(eye);
	}

	float2 ClipToUV(float4 clip)
	{
		return float2(clip.x, -clip.y) / clip.w * 0.5 + 0.5;
	}

	// Turns a position relative to an eye into one relative to the first eye, as the lights are.
	float3 EyeOffset(uint eye)
	{
#if defined(VR)
		return FrameBuffer::CameraPosAdjust[eye].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#else
		return 0.0;
#endif
	}

	// How much of the light is blocked near origin, which lies just off the surface. Positions are relative to the first eye.
	float Trace(float3 origin, float3 lightPosition, float reach, float stepOffset, uint eye)
	{
		float3 toLight = lightPosition - origin;
		float distanceToLight = length(toLight);
		// Rays stop short of the light, whose own candlestick, logs or lantern would block them.
		float rayLength = min(distanceToLight - reach * (2.0 / 3.0), reach);
		if (rayLength <= 0.0)
			return 0.0;

		// Clip space is linear in position, so the ray is projected once and samples are interpolated.
		const float4 ray = float4(toLight * (rayLength / distanceToLight), 0.0);
		float4 clipStart = mul(FrameBuffer::CameraViewProj[eye], float4(origin - EyeOffset(eye), 1.0));
		float4 clipStep = mul(FrameBuffer::CameraViewProj[eye], ray);
#if defined(VR)
		const uint otherEye = 1 - eye;
		float4 otherClipStart = mul(FrameBuffer::CameraViewProj[otherEye], float4(origin - EyeOffset(otherEye), 1.0));
		float4 otherClipStep = mul(FrameBuffer::CameraViewProj[otherEye], ray);
#endif
		float maxThickness = 1.4 * reach;  // Assumed depth of objects
		float occlusion = 0.0;
		[loop] for (uint i = 1; i <= STEPS; i++)
		{
			float t = (float(i) - stepOffset) / STEPS;
			t *= 0.5 + 0.5 * t;  // packed toward the surface, where contact detail is
			float4 clip = clipStart + clipStep * t;
			float2 uv = ClipToUV(clip);
			uint sampleEye = eye;
#if defined(VR)
			if (any(uv != saturate(uv))) {
				clip = otherClipStart + otherClipStep * t;
				uv = ClipToUV(clip);
				sampleEye = otherEye;
			}
#endif
			if (occlusion >= 1.0 || clip.w <= 0.0 || any(uv != saturate(uv)))
				break;
			float sceneZ = SharedData::GetScreenDepth(CONTACT_DEPTH(EyePixel(uv, sampleEye)));
			if (sceneZ < MIN_SURFACE_DEPTH)
				continue;
			float gap = clip.w - sceneZ;
			// Behind the visible surface, but not so deep that the ray passes behind a separate object in front of it.
			// Both ends are gradual, as is the end of the ray, so shadows have soft edges without extra rays.
			float minGap = max(0.5, 0.002 * clip.w);
			occlusion = max(occlusion, saturate(gap / minGap - 1.0) * saturate(2.0 - 2.0 * gap / maxThickness) * saturate(2.0 - 2.0 * t));
		}
		return occlusion;
	}
}

#endif
