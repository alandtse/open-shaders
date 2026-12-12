#pragma once

#include "WeatherStormMath.h"

#include <RE/S/Sky.h>
#include <RE/T/TESWeather.h>

namespace Util::WeatherStorm
{
	/** @brief Storminess of a weather record; 0 without one. */
	[[nodiscard]] inline float Of(const RE::TESWeather* a_weather, const Weights& a_weights = {}) noexcept
	{
		if (!a_weather)
			return 0.0f;
		using Flag = RE::TESWeather::WeatherDataFlag;
		return Classify({
							.rainy = a_weather->data.flags.any(Flag::kRainy),
							.snowy = a_weather->data.flags.any(Flag::kSnow),
							.cloudy = a_weather->data.flags.any(Flag::kCloudy),
							.windSpeed = static_cast<float>(a_weather->data.windSpeed) / 255.0f,
						},
			a_weights);
	}

	/** @brief Storminess of the sky's weather, blended across a weather transition. */
	[[nodiscard]] inline float Of(const RE::Sky& a_sky, const Weights& a_weights = {}) noexcept
	{
		const float current = Of(a_sky.currentWeather, a_weights);
		return a_sky.lastWeather ?
		           Blend(Of(a_sky.lastWeather, a_weights), current, a_sky.currentWeatherPct) :
		           current;
	}
}
