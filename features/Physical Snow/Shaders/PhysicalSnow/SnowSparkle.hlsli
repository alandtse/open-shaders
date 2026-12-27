#ifndef PHYSICAL_SNOW_SPARKLE_INCLUDED
#define PHYSICAL_SNOW_SPARKLE_INCLUDED

#include "Common/BRDF.hlsli"
#include "Common/Math.hlsli"
#include "Common/PhaseFunctions.hlsli"

namespace SnowSparkle
{
	static const float ForwardAnisotropy = 0.6f;
	static const float ForwardWeight = 0.25f;
	// Narrower lobes flash for less than a few frames at these tumble rates, which temporal upscaling rejects.
	static const float FacetRoughness = 0.32f;
	static const float FacetPeak = 8.0f;
	static const float2 TumbleRevolutionsPerSecond = float2(0.2f, 0.7f);
	static const float AzimuthRateScale = 0.13f;
	static const float RateSeed = 53.17f;
	static const float PhaseSeed = 97.31f;
	static const float AzimuthSeed = 71.93f;

	/** @brief World-space normal of a flake's crystal facet as it tumbles, stable per seed. */
	float3 FacetNormal(float seed, float age)
	{
		float rate = lerp(TumbleRevolutionsPerSecond.x, TumbleRevolutionsPerSecond.y, frac(seed * RateSeed));
		float2 turns = float2(frac(seed * PhaseSeed) + age * rate, frac(seed * AzimuthSeed) + age * rate * AzimuthRateScale);
		float2 sines, cosines;
		sincos(turns * Math::TAU, sines, cosines);
		return float3(sines.x * cosines.y, sines.x * sines.y, cosines.x);
	}

	/** @brief Sunlight multiplier for scattering through a flake; averages 1 over all view directions. */
	float ForwardScatter(float3 viewRay, float3 lightDirection, float strength)
	{
		float phase = 4.0f * Math::PI * PhaseFunctions::HenyeyGreenstein(dot(viewRay, lightDirection), ForwardAnisotropy);
		return lerp(1.0f, phase, saturate(ForwardWeight * strength));
	}

	/** @brief Mirror flash of a two-sided facet, peaking at FacetPeak times strength when it reflects the light to the viewer. */
	float FacetGlint(float3 facet, float3 viewRay, float3 lightDirection, float strength)
	{
		float3 halfVector = lightDirection - viewRay;
		float cosineSquared = dot(facet, halfVector);
		cosineSquared *= cosineSquared / max(dot(halfVector, halfVector), EPSILON_LENGTH_SQ_DEGENERATE);
		return strength * FacetPeak * BRDF::D_GGX(FacetRoughness, sqrt(saturate(cosineSquared))) / BRDF::D_GGX(FacetRoughness, 1.0f);
	}
}

#endif
