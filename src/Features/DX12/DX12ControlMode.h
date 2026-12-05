#pragma once

#include <cstdint>

namespace DX12Native
{
	inline constexpr uint32_t kShadowPromotionThreshold = 4;
	constexpr bool ShadowEligible(bool authored, uint32_t distinctSources)
	{
		return authored || distinctSources >= kShadowPromotionThreshold;
	}
}
