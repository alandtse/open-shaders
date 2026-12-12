#pragma once

#include "Features/ScreenSpacePhysicalParticles/Core/ViewSector.h"

#include <numbers>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Births per second requested by a cylindrical view-sector emitter at a uniform density. */
	[[nodiscard]] inline float SnowfallRate(float a_densityPerCubicMeterSecond, float a_radiusMeters,
		float a_heightMeters, float a_halfAngle, float a_innerFraction, float a_background) noexcept
	{
		const float radiusSquared = a_radiusMeters * a_radiusMeters;
		return a_densityPerCubicMeterSecond * std::numbers::pi_v<float> * radiusSquared * a_heightMeters *
		       Core::ViewSectorVolumeFraction(a_halfAngle, a_innerFraction, a_background);
	}
}
