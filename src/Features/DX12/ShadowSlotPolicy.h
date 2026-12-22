#pragma once
#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"

#include <cstdint>

namespace DX12Native
{
	/** @brief Returns the capacity for a new visibility array, with room for half a word of new lights. */
	constexpr uint32_t ShadowVisibilityTarget(uint32_t count)
	{
		return ShadowVisibilityCapacity(ShadowVisibilityCount(count + kSurfaceLightsPerWord / 2u));
	}

	/** @brief Reports whether a visibility array has room for new lights without wasting more than about half of its memory. */
	constexpr bool ShadowVisibilitySuits(uint32_t capacity, uint32_t count)
	{
		return capacity >= ShadowVisibilityTarget(count) && capacity <= 2u * ShadowVisibilityCapacity(count) + 1u;
	}
}
