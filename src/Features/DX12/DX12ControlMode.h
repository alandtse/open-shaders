#pragma once

#include <cmath>

namespace DX12Native
{
	inline constexpr float kOverdriveStaticShadowReach = 2.0f;

	constexpr float StaticShadowReach(bool overdrive)
	{
		return overdrive ? kOverdriveStaticShadowReach : 1.0f;
	}

	// Consolidation alone never promotes a Normal-mode shadowcaster.
	constexpr bool ShadowEligible(bool authored, bool hasParticles, bool overdrive)
	{
		return authored || (hasParticles && overdrive);
	}

	// Enter at 110% of the stabilized light radius; preserve 10% relative exit hysteresis.
	inline bool ProximityShadowEligible(double distanceSquared, double radius, bool previouslyInside)
	{
		if (!std::isfinite(distanceSquared) || distanceSquared < 0.0 || !std::isfinite(radius) || radius <= 0.0)
			return false;
		constexpr double activationScale = 1.10;
		constexpr double exitHysteresis = 1.10;
		const double boundary = radius * activationScale * (previouslyInside ? exitHysteresis : 1.0);
		return distanceSquared <= boundary * boundary;
	}

	static_assert(!ShadowEligible(false, false, false));
	static_assert(!ShadowEligible(false, true, false));
	static_assert(ShadowEligible(false, true, true));
	static_assert(ShadowEligible(true, false, false));
	static_assert(StaticShadowReach(false) == 1.0f);
	static_assert(StaticShadowReach(true) == 2.0f);
}
