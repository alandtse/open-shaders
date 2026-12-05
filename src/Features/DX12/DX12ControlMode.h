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
		// Enter at 150% of the stabilized light radius; preserve 10% relative exit hysteresis.
		constexpr double activationScale = 1.50;
		constexpr double exitHysteresis = 1.10;
		const double boundary = radius * activationScale * (previouslyInside ? exitHysteresis : 1.0);
		return distanceSquared <= boundary * boundary;
	}
	// Reserve a surface visibility slot before admission to the tracing radius.
	inline bool ProximityPrewarmEligible(double distanceSquared, double radius)
	{
		return std::isfinite(distanceSquared) && distanceSquared >= 0.0 &&
			std::isfinite(radius) && radius > 0.0 && distanceSquared <= 4.0 * radius * radius;
	}
	// Scale only the surface shadow reach, never the light's illumination.
	inline constexpr uint32_t kProximityReachFrames = 30;
	constexpr float ProximityReachScale(uint32_t elapsedFrames)
	{
		const float t = elapsedFrames >= kProximityReachFrames ? 1.0f :
			float(elapsedFrames) / float(kProximityReachFrames);
		return t * t * (3.0f - 2.0f * t);
	}
	static_assert(ProximityReachScale(0) == 0.0f);
	static_assert(ProximityReachScale(kProximityReachFrames / 2) == 0.5f);
	static_assert(ProximityReachScale(kProximityReachFrames) == 1.0f);
	static_assert(!ShadowEligible(false, 0, true, false));
	static_assert(ShadowEligible(false, 0, true, true));
	static_assert(ShadowEligible(true, 0, true, false));
	static_assert(ShadowEligible(false, 4, true, false));
	static_assert(!ShadowEligible(false, 3, true, false));
}
