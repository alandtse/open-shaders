#ifndef __WATER_REFRACTION_HLSLI__
#define __WATER_REFRACTION_HLSLI__

#include "Common/FloatBits.hlsli"
#include "Common/VR.hlsli"

namespace WaterRefraction
{

	/** Finds UV bounds whose depth and colour footprints stay in the selected eye. */
	bool TryGetUVBounds(float2 refractionRenderSize, float2 depthRenderSize, uint eyeIndex, out float2 minUV, out float2 maxUV)
	{
		minUV = maxUV = 0.0;
#ifdef VR
		const float2 minimumSize = float2(2, 1);
#else
		const float2 minimumSize = float2(1, 1);
#endif
		if (!all(FloatBits::IsFinite(refractionRenderSize)) || !all(FloatBits::IsFinite(depthRenderSize)) ||
			any(refractionRenderSize < minimumSize) || any(depthRenderSize < minimumSize))
			return false;

		float2 eyeMinUV = Stereo::ConvertToStereoUV(float2(0, 0), eyeIndex);
		float2 eyeMaxUV = Stereo::ConvertToStereoUV(float2(1, 1), eyeIndex);
		// Fractional eye edges can lie beyond a texel centre, which belongs to the other eye.
		minUV = max(
			(ceil(eyeMinUV * refractionRenderSize - 0.5) + 0.5) / refractionRenderSize,
			(ceil(eyeMinUV * depthRenderSize - 0.5) + 0.5) / depthRenderSize);
		maxUV = min(
			(floor(eyeMaxUV * refractionRenderSize) - 0.5) / refractionRenderSize,
			(floor(eyeMaxUV * depthRenderSize) - 0.5) / depthRenderSize);
		// Division can round a boundary outside its footprint; move inward by one float step.
		bool2 hasInterior = minUV < maxUV;
		minUV = asfloat(asuint(minUV) + uint2(hasInterior));
		maxUV = asfloat(asuint(maxUV) - uint2(hasInterior));
		return all(minUV <= maxUV);
	}

	/** Evaluates the water column along the sampled ray, rejecting hits in front of the water. */
	bool TryGetColumn(float4 hit, float4 plane, float fogDepth, float muddiness, out float3 position, out float4 distanceMul)
	{
		position = 0.0;
		distanceMul = 0.0;
		if (hit.w <= 0.0 || fogDepth <= 0.0)
			return false;
		position = hit.xyz / hit.w;
		float projectedDepth = -dot(position, plane.xyz);
		if (projectedDepth == 0.0)
			return false;
		float fraction = 1.0 - plane.w / projectedDepth;
		float2 thickness = float2(length(position), abs(projectedDepth)) * fraction;
		float4 distances = float4(1.0, muddiness, 1.0, 1.0) * thickness.xxyy / fogDepth;
		distanceMul = saturate(distances);
		return fraction >= 0.0 && all(FloatBits::IsFinite(position)) && all(FloatBits::IsFinite(distances));
	}

	/** Keep the surface visible through clear water without extending it past either shoreline. */
	float ReflectionFade(float opacity, float surfaceDepth, float sampledDepth)
	{
		return max(opacity, min(surfaceDepth, sampledDepth));
	}

	/** Uses the undistorted position when projection fails, then bounds the sample footprint. */
	float2 ClampUV(float2 uv, float2 fallbackUV, float2 minUV, float2 maxUV)
	{
		if (!all(FloatBits::IsFinite(uv)))
			uv = all(FloatBits::IsFinite(fallbackUV)) ? fallbackUV : (minUV + maxUV) * 0.5;
		return clamp(uv, minUV, maxUV);
	}
}

#endif
