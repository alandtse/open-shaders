#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>

// Pure ISL radius/attenuation math, extracted so it can be unit-tested without
// the game/RE runtime. LightLimitFix's static methods delegate here.
namespace ISLMath
{
	/** @brief Distance window shared by gameplay particle-light consumers. */
	inline float ParticleFalloff(float distanceSquared, float radius)
	{
		const float window = std::clamp(1.0f - distanceSquared / (radius * radius), 0.0f, 1.0f);
		const float squared = window * window;
		return squared * squared;
	}

	inline constexpr float kLuminanceRed = 0.3f;
	inline constexpr float kLuminanceGreen = 0.59f;
	inline constexpr float kLuminanceBlue = 0.11f;

	inline constexpr float InverseSquareFadeScale = 4.0f;  // Rendered intensity of an inverse-square light per unit of fade
	inline constexpr float DefaultCutoff = 0.05f;
	inline constexpr float DefaultShadowCasterCutoff = 0.022f;

	inline constexpr float Scale = 0.8f;
	inline constexpr float MetresToUnits = 70.f;
	inline constexpr float MetresToUnitsSq = MetresToUnits * MetresToUnits;
	inline constexpr float ScaledUnitsSq = Scale * MetresToUnitsSq;
	inline constexpr float FadeZoneBase = 4.5f * Scale * MetresToUnits;

	// Radius at which the inverse-square falloff reaches `cutoff`. A cutoffOverride
	// of exactly 1.0 means "use the default"; anything else overrides it. Any
	// degenerate result clamps to 1.0 so a light never gets a bad radius: a
	// negative sqrt argument yields NaN, an exact-zero argument yields 0 (callers
	// divide by radius, so 0 would drive a 0/0 SmoothStep), and a zero
	// cutoffOverride yields +inf -- a finite-and-positive check guards all three.
	inline float CalculateRadius(float intensity, bool shadowCaster, float cutoffOverride, float size)
	{
		float cutoff = shadowCaster ? DefaultShadowCasterCutoff : DefaultCutoff;
		cutoff = cutoffOverride == 1.f ? cutoff : cutoffOverride;
		const float radius = std::sqrt(ScaledUnitsSq * ((2 * intensity - cutoff * size * size) / (2 * cutoff)));
		return std::isfinite(radius) && radius > 0.0f ? radius : 1.0f;
	}

	inline float GetAttenuation(float distance, float radius, float size)
	{
		const float attenuation = ScaledUnitsSq / (distance * distance + ScaledUnitsSq * size * size / 2);
		const float fadeZone = std::clamp(FadeZoneBase / radius, 0.0f, 1.0f);
		const float fade = Util::Smoothstep(0.0f, radius * fadeZone, radius - distance);
		return attenuation * fade;
	}
}
