#pragma once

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
		return !(maxDistance > 0.0f && distanceSquared > maxDistance * maxDistance);
	}
}
