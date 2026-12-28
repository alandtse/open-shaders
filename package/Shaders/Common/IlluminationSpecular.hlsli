#ifndef ILLUMINATION_SPECULAR_HLSLI
#define ILLUMINATION_SPECULAR_HLSLI
#include "Common/RaytracedIllumination.hlsli"

namespace RaytracedIllumination
{
	// Keep the receiver class beside gloss in the existing FP16 channel. Negative values have no specular response.
	static const float kIndirectTag = 2.0f;
	static const float kMovingTag = 4.0f;

	bool MovingSurface(float packedGloss)
	{
		return packedGloss >= kMovingTag;
	}

	bool IsSpecularGI(float packedGloss)
	{
		return packedGloss - (MovingSurface(packedGloss) ? kMovingTag : 0) >= kIndirectTag;
	}

	float SurfaceGloss(float packedGloss)
	{
		return packedGloss - (MovingSurface(packedGloss) ? kMovingTag : 0) - (IsSpecularGI(packedGloss) ? kIndirectTag : 0);
	}

	float EncodeSurfaceGloss(float authored, float3 reflectance, bool moving, float polish)
	{
		const float peak = max(reflectance.r, max(reflectance.g, reflectance.b));
		if (!(peak > 0))
			return -1;
		// The raster target stores specular lobe weights. Use their peak for metals and preserve broader highlights on moving equipment.
		static const float kStrongReflectance = 0.16f;
		static const float kGlossy = 0.70f;
		static const float kMovingGlossy = 0.45f;
		const bool native = peak >= kStrongReflectance || authored >= (moving ? kMovingGlossy : kGlossy);
		return (moving ? kMovingTag : 0) + (native ? ReflectionGloss(authored, polish) : kIndirectTag + authored);
	}
}
#endif
