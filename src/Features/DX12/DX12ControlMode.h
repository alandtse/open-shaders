#pragma once

#include <cstdint>

namespace DX12Native
{
	enum class ShadowMode : uint32_t
	{
		ShadowOffload = 0,
		RTShadowsOverdrive = 1
	};
	inline constexpr uint32_t kShadowPromotionThreshold = 4;
	constexpr ShadowMode SanitizeShadowMode(uint32_t value)
	{
		return value == 0 ? ShadowMode::ShadowOffload : ShadowMode::RTShadowsOverdrive;
	}
	// The low bit carries the mode; every actual transition changes the generation.
	constexpr bool IsOverdriveRevision(uint64_t revision) { return (revision & 1u) != 0; }
	constexpr uint64_t NextShadowModeRevision(uint64_t revision, ShadowMode mode)
	{
		return IsOverdriveRevision(revision) == (mode == ShadowMode::RTShadowsOverdrive) ? revision : revision + 1;
	}
	constexpr bool ShadowEligible(bool overdrive, bool authored, uint32_t distinctSources)
	{
		return authored || (overdrive && distinctSources >= kShadowPromotionThreshold);
	}
}
