#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Smallest coating surface allocation; later allocations double from it. */
	inline constexpr std::uint32_t kCoatingSurfaceStep = 64;

	/** @brief Surfaces to allocate so `a_demand` fits, never above `a_maximum`. */
	[[nodiscard]] constexpr std::uint32_t CoatingSurfaceCapacity(std::uint32_t a_current, std::uint32_t a_demand, std::uint32_t a_maximum) noexcept
	{
		const auto wanted = std::bit_ceil(std::max(a_demand, kCoatingSurfaceStep));
		return std::min(std::max(a_current, wanted), a_maximum);
	}
}
