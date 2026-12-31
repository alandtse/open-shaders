#pragma once
#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"

#include <cstdint>

namespace DX12Native
{
	/** @brief Split camera-only pixels from the active shadow grid in one DispatchRays. */
	struct ShadowTraceLayout
	{
		uint32_t columns, rows, planes;

		constexpr ShadowTraceLayout(uint32_t width, uint32_t height, bool quarter, bool checker) :
			columns(quarter ? ReceiverExtent(width) : width),
			rows(quarter ? ReceiverExtent(height) : height),
			planes(quarter ? kQuarterPhases : 1u)
		{
			if (checker) {
				columns = (columns + kCheckerPhases - 1u) / kCheckerPhases;
				planes *= kCheckerPhases;
			}
		}
	};

	/** @brief A camera-only slot has a receiver and no legacy visibility UAVs. */
	constexpr bool ShadowVisibilityFits(uint32_t capacity, uint32_t count)
	{
		return count ? capacity >= ShadowVisibilityCapacity(count) : capacity == 0;
	}

	/** @brief Returns the capacity for a new visibility array, with room for half a word of new lights. */
	constexpr uint32_t ShadowVisibilityTarget(uint32_t count)
	{
		return count ? ShadowVisibilityCapacity(ShadowVisibilityCount(count + kSurfaceLightsPerWord / 2u)) : 0u;
	}

	/** @brief Consecutive checks, up to three a frame, that must find an array too large before a smaller one replaces it, so a brief drop in lights keeps it. */
	inline constexpr uint32_t kOversizedSlotChecks = 600;

	/** @brief Reports whether more than about half of a visibility array is unused. */
	constexpr bool ShadowVisibilityOversized(uint32_t capacity, uint32_t count)
	{
		return capacity > 2u * ShadowVisibilityCapacity(count) + 1u;
	}

	/** @brief Reports whether a visibility array has room for new lights, and unless keepOversized is set, wastes no more than about half of its memory. */
	constexpr bool ShadowVisibilitySuits(uint32_t capacity, uint32_t count, bool keepOversized = false)
	{
		if (!count)
			return capacity == 0;
		return capacity >= ShadowVisibilityTarget(count) && (keepOversized || !ShadowVisibilityOversized(capacity, count));
	}
}
