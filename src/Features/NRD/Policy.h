#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace NRDPolicy
{
	inline constexpr uint32_t kRetryFrames = 120;
	inline constexpr uint32_t kExtentAlignment = 16;
	inline constexpr uint32_t kThreadGroupSize = 8;
	inline constexpr float kReferenceFrameRate = 60.0f;
	inline constexpr float kMinFrameRate = 30.0f;
	inline constexpr float kMaxFrameRate = 240.0f;
	inline constexpr float kFpsSmoothing = 0.1f;
	inline constexpr float kMaxFrameInterval = 0.25f;
	inline constexpr float kDenoisingRange = 1e6f;
	inline constexpr uint32_t kEyeConstantSlot = 3;

	/** @brief SDK resource dimensions are uint16_t. */
	constexpr bool ValidExtent(uint32_t width, uint32_t height)
	{
		return width && height && width <= std::numeric_limits<uint16_t>::max() && height <= std::numeric_limits<uint16_t>::max();
	}

	/** @brief Grow the guide allocation without shrinking on normal dynamic resolution changes. */
	constexpr uint32_t GuideExtent(uint32_t full, uint32_t active, uint32_t previous, bool policyChanged)
	{
		if (!full || !active || active > full)
			return 0;
		const auto aligned = active + (kExtentAlignment - active % kExtentAlignment) % kExtentAlignment;
		return std::min(full, std::max(aligned, policyChanged ? 0u : previous));
	}

	/** @brief Preserve history only for consecutive frames with stable resource allocation. */
	constexpr bool RestartHistory(bool hasHistory, uint32_t frame, uint32_t previousFrame, bool resourceChanged, bool resetRequested)
	{
		return !hasHistory || frame != previousFrame + 1u || resourceChanged || resetRequested;
	}

	/** @brief Bounds check without overflowing offset + width. */
	constexpr bool ValidCrop(uint32_t width, uint32_t height, uint32_t offset, uint32_t sourceWidth, uint32_t sourceHeight)
	{
		return width && height && offset <= sourceWidth && width <= sourceWidth - offset && height <= sourceHeight;
	}

	/** @brief Dispatch count for the guide and depth-crop compute shaders. */
	constexpr uint32_t DispatchGroups(uint32_t size)
	{
		return size / kThreadGroupSize + (size % kThreadGroupSize != 0);
	}
}
