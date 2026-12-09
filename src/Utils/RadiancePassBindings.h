#pragma once

#include <array>
#include <cstdint>

namespace RadiancePassBindings
{
	inline constexpr std::array<std::uint32_t, 6> WaterSlots{ 12, 13, 23, 24, 27, 28 };

	constexpr bool FarCoverageActive(bool farActive, bool zenith, bool coverage)
	{
		return farActive && zenith && coverage;
	}

	template <class T>
	constexpr std::array<T*, 7> FarGenerationViews(T* probes, T* shadows, T* albedo, T* terrain, T* zenith, T* coverage, bool enabled)
	{
		return { probes, shadows, albedo, terrain, nullptr, enabled ? zenith : nullptr, enabled ? coverage : nullptr };
	}

	constexpr bool OwnsBinding(const void* current, const void* owned)
	{
		return owned && current == owned;
	}

	constexpr bool CaptureReady(const void* world, const void* captureWorld, bool enabled, bool reset, bool resources, double now, double captured)
	{
		return world && world == captureWorld && enabled && !reset && resources && now >= captured && now - captured < 30.0;
	}
}
