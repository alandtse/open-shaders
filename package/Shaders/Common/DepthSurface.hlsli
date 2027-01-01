// The surface under a pixel of the scene depth, for whatever traces shadows from there.
// The includer defines CONTACT_DEPTH(pixel), the scene depth at a packed pixel.

#ifndef __DEPTH_SURFACE_HLSLI__
#define __DEPTH_SURFACE_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"

namespace LocalContact
{
	// Nearer depth belongs to the first-person model, whose depth range is not the world's, or to a headset's hidden area.
#if defined(VR)
	static const float MIN_SURFACE_DEPTH = VR_FP_Z;
#else
	static const float MIN_SURFACE_DEPTH = 16.5;
#endif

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

	// Turns a position relative to an eye into one relative to the first eye, as the lights are.
	float3 EyeOffset(uint eye)
	{
#if defined(VR)
		return FrameBuffer::CameraPosAdjust[eye].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#else
		return 0.0;
#endif
	}

	// Eye-relative position and normal. Neighbours differ from the centre only in NDC x/y and depth, so their
	// homogeneous positions are the centre's plus columns of the inverse view-projection.
	float3 ReconstructPosition(int2 pixel, uint eye, float depth, out float4 center)
	{
		float2 uv = (float2(pixel - EyeOrigin(eye)) + 0.5) / RenderSize();
		center = mul(FrameBuffer::CameraViewProjInverse[eye], float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
		return center.xyz / center.w;
	}

	float3 ReconstructNormal(int2 pixel, uint eye, float depth, float4 center, float3 position)
	{
		const float4x4 m = FrameBuffer::CameraViewProjInverse[eye];
		float4 columnX = float4(m[0][0], m[1][0], m[2][0], m[3][0]) * (2.0 / RenderSize().x);
		float4 columnY = float4(m[0][1], m[1][1], m[2][1], m[3][1]) * (-2.0 / RenderSize().y);
		float4 columnZ = float4(m[0][2], m[1][2], m[2][2], m[3][2]);
		// Per axis, the neighbour closer in depth lies on the same surface.
		float4 delta = float4(CONTACT_DEPTH(pixel + int2(1, 0)), CONTACT_DEPTH(pixel - int2(1, 0)),
						   CONTACT_DEPTH(pixel + int2(0, 1)), CONTACT_DEPTH(pixel - int2(0, 1))) -
		               depth;
		float2 side = float2(abs(delta.x) < abs(delta.y) ? 1.0 : -1.0, abs(delta.z) < abs(delta.w) ? 1.0 : -1.0);
		// A neighbour outside the eye's image is unrendered or the other eye's.
		const int2 eyePixel = pixel - EyeOrigin(eye);
		side = eyePixel < 1 ? 1.0 : (eyePixel + 1 >= int2(RenderSize()) ? -1.0 : side);
		float4 h = center + columnX * side.x + columnZ * (side.x > 0.0 ? delta.x : delta.y);
		float4 v = center + columnY * side.y + columnZ * (side.y > 0.0 ? delta.z : delta.w);
		float3 normal = normalize(cross((h.xyz / h.w - position) * side.x, (v.xyz / v.w - position) * side.y));
		return dot(normal, position) > 0.0 ? -normal : normal;  // face the camera
	}
}

#endif
