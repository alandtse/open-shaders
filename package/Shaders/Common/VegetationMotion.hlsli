#ifndef CS_VEGETATION_MOTION_INCLUDED
#define CS_VEGETATION_MOTION_INCLUDED

#include "Common/IlluminationMaterialFlags.hlsli"
#include "Common/MotionBlur.hlsli"

namespace VegetationMotion
{
	static const float Range = 2048.0;
	static const float Marker = 2.0;

	bool IsVegetation(float3 masks)
	{
		// Other materials use a 0/1 SSS profile; HDR effects write x==y.
		const bool physical = masks.y >= (float)kIlluminationVegetationMask && masks.y <= (float)kIlluminationVegetationMask + 1.0;
		return masks.x == 0.0 && (masks.y == Marker || physical);
	}

	bool InMarkerRange(float3 position)
	{
		return dot(position, position) < Range * Range;
	}

	float3 PredictDelta(float3 position, float clipW, float2 motion)
	{
		float4 current = float4(position - FrameBuffer::CameraPosAdjust[0].xyz, 1);
		float4 previousStatic = float4(position - FrameBuffer::CameraPreviousPosAdjust[0].xyz, 1);
		float2 staticMotion = MotionBlur::GetSSMotionVector(current, previousStatic);
		float2 uvDelta = staticMotion - motion;
		// View-plane motion misses motion along the viewing ray, so callers recheck support against current depth.
		float3 delta = mul(FrameBuffer::CameraViewProjInverse[0],
						   float4(uvDelta * float2(2, -2), 0, 0))
		                   .xyz *
		               clipW;
		return clamp(delta, -8.0, 8.0);
	}
}
#endif
