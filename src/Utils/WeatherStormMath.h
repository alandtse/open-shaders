#pragma once

#include "MathUtils.h"

#include <algorithm>
#include <cmath>

/** @brief How stormy a weather is, from 0 (calm) to 1 (storm). Pure math, shared with tests. */
namespace Util::WeatherStorm
{
	/** @brief Smallest wind speed range the storm ramp divides by. */
	inline constexpr float kMinimumWindRange = 0.01f;

	/** @brief Storminess of each weather type, and the weather wind speeds (0-1) that add none and full storminess. */
	struct Weights
	{
		float rainy = 1.0f;
		float snow = 0.85f;
		float cloudy = 0.35f;
		float calmWindSpeed = 0.15f;
		float stormWindSpeed = 0.6f;
	};

	struct Traits
	{
		bool rainy = false;
		bool snowy = false;
		bool cloudy = false;
		float windSpeed = 0.0f;
	};

	/** @brief The larger of the weather type's storminess and its wind speed's. */
	[[nodiscard]] inline float Classify(const Traits& a_weather, const Weights& a_weights = {}) noexcept
	{
		const float type = a_weather.rainy  ? a_weights.rainy :
		                   a_weather.snowy  ? a_weights.snow :
		                   a_weather.cloudy ? a_weights.cloudy :
		                                      0.0f;
		const float range = std::max(a_weights.stormWindSpeed - a_weights.calmWindSpeed, kMinimumWindRange);
		const float wind = std::clamp((a_weather.windSpeed - a_weights.calmWindSpeed) / range, 0.0f, 1.0f);
		return std::clamp(std::max(type, wind), 0.0f, 1.0f);
	}

	/** @brief Storminess part way through a weather transition; a_currentPercent is Sky::currentWeatherPct. */
	[[nodiscard]] inline float Blend(float a_last, float a_current, float a_currentPercent) noexcept
	{
		return std::lerp(a_last, a_current, Util::ClampFinite(a_currentPercent, 0.0f, 1.0f, 1.0f));
	}
}
