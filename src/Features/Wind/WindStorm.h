#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>

/** @brief How storminess shapes the gust field. Pure math, shared with tests. */
namespace WindStorm
{
	// Full-storm gains on the gust coverage and amplitude settings; multiplicative so a zeroed setting stays off.
	inline constexpr float kStormCoverageGain = 0.5f;
	inline constexpr float kStormAmplitudeGain = 0.75f;

	// Time constant that keeps an instantly forced weather from popping.
	inline constexpr float kBlendSeconds = 4.0f;

	struct GustShape
	{
		float coverage;
		float amplitude;
	};

	/** @brief Moves the published storminess toward the weather's over about kBlendSeconds of game time. */
	[[nodiscard]] inline float Approach(float a_value, float a_target, float a_frameTime) noexcept
	{
		const float step = std::isfinite(a_frameTime) ? std::max(a_frameTime, 0.0f) : 0.0f;
		return a_value + (a_target - a_value) * Util::ExpBlend(step, kBlendSeconds);
	}

	/** @brief Storms raise how much of the field gusts (more and longer gusts) and how hard they hit. */
	[[nodiscard]] inline GustShape ShapeGusts(const GustShape& a_calm, float a_storminess) noexcept
	{
		const float storm = std::clamp(a_storminess, 0.0f, 1.0f);
		return {
			std::min(a_calm.coverage * (1.0f + kStormCoverageGain * storm), 1.0f),
			a_calm.amplitude * (1.0f + kStormAmplitudeGain * storm)
		};
	}

	/** @brief Share of the grass ripple left between gusts: 1 in calm weather, a_stormRipple in a full storm. */
	[[nodiscard]] inline float RippleScale(float a_storminess, float a_stormRipple) noexcept
	{
		return std::lerp(1.0f, std::clamp(a_stormRipple, 0.0f, 1.0f), std::clamp(a_storminess, 0.0f, 1.0f));
	}
}
