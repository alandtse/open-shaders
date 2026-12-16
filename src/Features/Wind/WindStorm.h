#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>
#include <numbers>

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

	/** @brief Share of the grass ambient flutter left: 1 in calm weather, a_stormRipple in a full storm. */
	[[nodiscard]] inline float RippleScale(float a_storminess, float a_stormRipple) noexcept
	{
		return std::lerp(1.0f, std::clamp(a_stormRipple, 0.0f, 1.0f), std::clamp(a_storminess, 0.0f, 1.0f));
	}

	// Every sine in GrassWind::CalculateStormFlutterWave repeats every 200 pi of its phase, so wrapping there is seamless.
	inline constexpr double kStormTimerWrap = 200.0 * std::numbers::pi;
	// Grass flutter wave phase per world unit of gust travel at flutter frequency 1; matches GrassWindSpring::FlutterWorldPhaseScale.
	inline constexpr double kGrassFlutterPhasePerUnit = 0.0078125;
	// The longest step the storm wave time takes in one update; only pauses and loads reach it.
	inline constexpr double kMaxStormTimeStep = 2.0;

	/** @brief Wraps a storm wave phase into [-kStormTimerWrap / 2, kStormTimerWrap / 2), where D3D guarantees sin and cos precision. */
	[[nodiscard]] inline double WrapStormTimer(double a_phase) noexcept
	{
		double wrapped = std::fmod(a_phase, kStormTimerWrap);
		if (wrapped < 0.0)
			wrapped += kStormTimerWrap;
		if (wrapped >= 0.5 * kStormTimerWrap)
			wrapped -= kStormTimerWrap;
		return wrapped;
	}

	/** @brief Extra storm wave time one wave step adds: the step, times the speed gain (0-2), times the storm response (0-1). */
	[[nodiscard]] inline double StormTimeStep(double a_step, float a_speedGain, float a_stormResponse) noexcept
	{
		const double step = std::isfinite(a_step) ? std::clamp(a_step, 0.0, kMaxStormTimeStep) : 0.0;
		return step * std::clamp(a_speedGain, 0.0f, 2.0f) * std::clamp(a_stormResponse, 0.0f, 1.0f);
	}
}
