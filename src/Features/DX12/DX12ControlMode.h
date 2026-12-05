#pragma once

#include <cstdint>
#include <cmath>

namespace DX12Native
{
	inline constexpr uint32_t kShadowPromotionThreshold = 4;
	constexpr bool ShadowEligible(bool authored, uint32_t distinctSources)
	{
		return authored || distinctSources >= kShadowPromotionThreshold;
	}
	// Particle provenance cannot promote a light when Overdrive is disabled.
	constexpr bool ShadowEligible(bool authored, uint32_t nonParticleSources, bool hasParticles, bool overdrive)
	{
		return ShadowEligible(authored, nonParticleSources) || (hasParticles && overdrive);
	}
	// Admission follows the emitter's own illumination volume, not camera reach.
	inline bool ProximityShadowEligible(double distanceSquared, double radius, bool previouslyInside)
	{
		if (!std::isfinite(distanceSquared) || distanceSquared < 0.0 || !std::isfinite(radius) || radius <= 0.0)
			return false;
		const double boundary = radius * (previouslyInside ? 1.1 : 1.0);
		return distanceSquared <= boundary * boundary;
	}
	static_assert(!ShadowEligible(false, 0, true, false));
	static_assert(ShadowEligible(false, 0, true, true));
	static_assert(ShadowEligible(true, 0, true, false));
	static_assert(ShadowEligible(false, 4, true, false));
	static_assert(!ShadowEligible(false, 3, true, false));
}
