#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace GPUParticlesRuntime
{
	/** @brief How many particles an instance spawns this frame, and the fraction it carries into the next. */
	struct SpawnStep
	{
		uint32_t count = 0;
		float carry = 0.0f;
	};

	/**
	 * @brief Turns a spawn rate into whole particles per frame, adds the queued burst and caps the sum at the instance's quota.
	 * @details Every input may be hostile (an INI value, an API override): a negative, infinite or NaN rate spawns nothing
	 * from the rate, the carried fraction stays in [0, 1), and no float reaches an integer conversion outside its range.
	 */
	inline SpawnStep NextSpawn(float a_rate, float a_rateScale, float a_dt, float a_carry, uint32_t a_maxPerFrame, uint32_t a_burst,
		uint32_t a_quota) noexcept
	{
		const double carry = std::isfinite(a_carry) ? std::clamp(static_cast<double>(a_carry), 0.0, 1.0) : 0.0;
		const auto positive = [](float a_value) { return std::isfinite(a_value) && a_value > 0.0f; };
		const double wanted = positive(a_rate) && positive(a_rateScale) && positive(a_dt) ? static_cast<double>(a_rate) * a_rateScale * a_dt : 0.0;
		const double total = std::isfinite(wanted) ? carry + wanted : carry;
		const double whole = std::floor(std::min(total, static_cast<double>(a_quota)));
		const uint32_t fromRate = std::min(static_cast<uint32_t>(whole), a_maxPerFrame);
		const uint32_t count = a_burst > a_quota - fromRate ? a_quota : fromRate + a_burst;
		return { count, whole >= a_quota ? 0.0f : std::min(static_cast<float>(total - whole), std::nextafter(1.0f, 0.0f)) };
	}
}
