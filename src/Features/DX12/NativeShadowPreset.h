#pragma once
#include <cstdint>

namespace DX12Native
{
	enum class ShadowPreset : uint32_t { Raw, Quality, Balance, Performance };
	inline constexpr uint32_t kNativeShadowPresetCount = 4;
	constexpr ShadowPreset SanitizeShadowPreset(uint32_t value)
	{
		return value < kNativeShadowPresetCount ? static_cast<ShadowPreset>(value) : ShadowPreset::Raw;
	}
	constexpr uint32_t ShadowPhaseCount(ShadowPreset preset)
	{
		switch (preset) {
		case ShadowPreset::Quality: return 2;
		case ShadowPreset::Balance: return 4;
		case ShadowPreset::Performance: return 3;
		default: return 1;
		}
	}
	// These are pixel-density patterns, not render-dimension divisors.
	constexpr bool ShadowSample(ShadowPreset preset, uint32_t x, uint32_t y, uint32_t frame)
	{
		const auto phase = frame % ShadowPhaseCount(preset);
		switch (preset) {
		case ShadowPreset::Quality: return ((x + y) & 1u) == phase;
		case ShadowPreset::Balance: return ((x & 1u) | ((y & 1u) << 1u)) == phase;
		case ShadowPreset::Performance: return (y & 1u) == ((x / 3u) & 1u) && x % 3u == (phase + y / 2u) % 3u;
		default: return true;
		}
	}
}
