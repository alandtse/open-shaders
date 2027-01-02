#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace SnowCoverMath
{
	constexpr float MonthsPerYear = 12.0f;
	constexpr float MaxWeatherAccumulation = 2.0f;
	/// Share of snowy weather from which a region counts as snowed in.
	constexpr float SnowedInWeatherShare = 0.4f;

	/** @brief Interpolates the cyclic snow line between the summer and winter peaks. */
	inline float SeasonalAltitude(float month, unsigned summerMonth, unsigned winterMonth, float summerHeight, float winterHeight)
	{
		if (summerMonth == winterMonth)
			return -0.5f * (summerHeight + winterHeight);
		const float phase = std::fmod(month - static_cast<float>(summerMonth) + MonthsPerYear, MonthsPerYear);
		const float winterPhase = std::fmod(static_cast<float>(winterMonth) - static_cast<float>(summerMonth) + MonthsPerYear, MonthsPerYear);
		const float weight = phase <= winterPhase ? phase / winterPhase : (MonthsPerYear - phase) / (MonthsPerYear - winterPhase);
		return -std::lerp(summerHeight, winterHeight, weight);
	}

	/** @brief Advances weather snow by elapsed game hours, with rain melting twice as quickly. */
	inline float Accumulate(float snow, float hours, bool snowing, bool raining, float snowSpeed, float meltSpeed)
	{
		if (snowing)
			snow += hours * snowSpeed;
		else if (raining)
			snow -= 2.0f * hours * meltSpeed;
		else if (snow > 0.0f)
			snow = std::max(snow - hours * meltSpeed, 0.0f);
		else
			snow = std::min(snow + hours * meltSpeed, 0.0f);
		return std::clamp(snow, -MaxWeatherAccumulation, MaxWeatherAccumulation);
	}

	/** @brief How well falling snow holds, from 1 near the seasonal snow line to 0 at reach units below it (FreshSnow::Hold). */
	inline float FreshSnowHold(float altitudeSnow, float reach, float blendSmoothness)
	{
		return std::clamp(altitudeSnow + reach / blendSmoothness, 0.0f, 1.0f);
	}

	/** @brief Weather snow of one worldspace; hours in which it was not advanced count with the weather met on return. */
	struct WeatherSnow
	{
		float amount = 0.0f;
		float lastHours = -1.0f;
		uint32_t worldspace = 0;
		bool settled = false;

		void Advance(uint32_t currentWorldspace, float hours, bool snowing, bool raining, float snowSpeed, float meltSpeed)
		{
			if (worldspace != currentWorldspace)
				*this = { .worldspace = currentWorldspace };
			const float elapsed = lastHours >= 0.0f ? std::max(0.0f, hours - lastHours) : 0.0f;
			lastHours = hours;
			amount = Accumulate(amount, elapsed, snowing, raining, snowSpeed, meltSpeed);
		}

		/** @brief Starts a place with the snow its usual weather would have left: a full cover where snow is common, none where it never falls. */
		void Settle(float snowyWeatherShare)
		{
			amount = std::max(amount, std::cbrt(std::clamp(snowyWeatherShare / SnowedInWeatherShare, 0.0f, 1.0f)));
			settled = true;
		}
	};
}
