#ifndef SSPP_SMOKE_VOLUME_MATH_INCLUDED
#define SSPP_SMOKE_VOLUME_MATH_INCLUDED

#include "Common/Math.hlsli"

namespace SmokeVolume
{
	// Integral of (1 - r^2)^2 across a unit sphere's diameter.
	static const float kPuffChord = 16.0f / 15.0f;
	static const float kMaximumPuffOpacity = 0.98f;

	/// Extinction at a puff's centre that makes the puff as opaque, seen through its middle, as the sprite it replaces.
	float PuffExtinction(float opacity, float radius)
	{
		return -log(1.0f - clamp(opacity, 0.0f, kMaximumPuffOpacity)) / max(kPuffChord * radius, EPSILON_DIVISION_COARSE);
	}

	/// Thins smoke next to the eye so that standing in it does not veil the whole view; a zero fade distance turns it off.
	float NearFade(float eyeDistance, float fadeDistance)
	{
		return saturate(eyeDistance / max(fadeDistance, EPSILON_DIVISION));
	}

	/// Nearest and farthest distance along a ray inside a box; empty when x >= y.
	float2 BoxInterval(float3 origin, float3 direction, float3 boxMin, float3 boxMax)
	{
		// A zero component never crosses its pair of planes, so it is replaced by a tiny one.
		float3 safe = lerp(direction, EPSILON_DIVISION, step(abs(direction), EPSILON_DIVISION));
		float3 a = (boxMin - origin) / safe;
		float3 b = (boxMax - origin) / safe;
		float3 nearest = min(a, b);
		float3 farthest = max(a, b);
		return float2(max(max(nearest.x, nearest.y), max(nearest.z, 0.0f)), min(farthest.x, min(farthest.y, farthest.z)));
	}
}

#endif
