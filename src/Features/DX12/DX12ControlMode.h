#pragma once

#include <cstdint>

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
}
