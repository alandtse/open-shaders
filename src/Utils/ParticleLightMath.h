#pragma once

#include <cmath>

namespace ParticleLighting
{
	inline constexpr float ParticleLod(float distance, float start, float end)
	{
		if (distance < start || end == 0.0f || end <= start)
			return 1.0f;
		return distance <= end ? 1.0f - (distance - start) / (end - start) : 0.0f;
	}

	inline constexpr bool SplitParticleGroup(float radiusDifference, float positionDifference, float threshold, bool optimize)
	{
		return radiusDifference + positionDifference > threshold || !optimize;
	}

	inline constexpr bool WithinParticleDistance(float distanceSquared, float maxDistance)
	{
		return std::isfinite(distanceSquared) && distanceSquared >= 0.0f &&
		       !(maxDistance > 0.0f && distanceSquared > maxDistance * maxDistance);
	}

	inline bool FinalizeParticleFade(float distanceSquared, float radius, float maxDistance,
		float fadeStart, float fadeEnd, float r, float g, float b, float& fade)
	{
		if (!std::isfinite(radius) || radius <= 1e-4f || !WithinParticleDistance(distanceSquared, maxDistance) ||
			!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(fade))
			return false;
		const float distance = distanceSquared - radius * radius;
		if (!std::isfinite(distance))
			return false;
		fade *= ParticleLod(distance, fadeStart, fadeEnd);
		const float emission = (r + g + b) * fade;
		return std::isfinite(fade) && std::isfinite(emission) && emission > 1e-4f;
	}
}
