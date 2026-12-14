#pragma once

#include <algorithm>
#include <numbers>

namespace ScreenSpacePhysicalParticles::Core
{
	/** @brief Expected kViewSector births relative to a cylinder filled at the sector's density. */
	[[nodiscard]] inline float ViewSectorVolumeFraction(float a_halfAngle, float a_innerFraction, float a_background) noexcept
	{
		constexpr float kPi = std::numbers::pi_v<float>;
		const float sectorShare = std::clamp(a_halfAngle, 0.0F, kPi) / kPi;
		const float inner = std::clamp(a_innerFraction, 0.0F, 1.0F);
		const float outer = 1.0F - inner * inner;
		return inner * inner + outer * (sectorShare + (1.0F - sectorShare) * std::clamp(a_background, 0.0F, 1.0F));
	}
}
