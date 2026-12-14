#pragma once

#include "Utils/MathUtils.h"
#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles::Native
{
	inline constexpr float kMinimumLifetimeMultiplier = 0.1F;
	inline constexpr float kMaximumLifetimeMultiplier = 10.0F;

	inline float ClampLifetimeMultiplier(float value)
	{
		return Util::ClampFinite(value, kMinimumLifetimeMultiplier, kMaximumLifetimeMultiplier, 1.0F);
	}

	struct LifetimeState
	{
		float age, lifespan, angleAtBirth;
	};

	inline LifetimeState ScaleLifetime(float age, float lifespan, float angle, float spin, float multiplier)
	{
		const float scaledAge = age * multiplier;
		return { scaledAge, lifespan * multiplier, angle - spin * scaledAge };
	}
}
