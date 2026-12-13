#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace Util
{
	/** @brief How a box-to-capsule fit derives its radius from the two half sides across the longest axis. */
	enum class BoxCapsuleRadius : unsigned char
	{
		kMeanOfOtherHalves,       ///< Mean of the other two half sides; the reach shrinks by the radius.
		kHypotenuseOfOtherHalves  ///< Hypotenuse of the other two half sides; the reach is the full half length.
	};

	/** @brief A capsule fitted along the longest side of an axis-aligned box in the box's own frame. */
	struct BoxCapsuleFit
	{
		std::size_t axis{};  ///< Index of the longest side, 0-2.
		float radius{};      ///< Fitted radius in the input's units.
		float reach{};       ///< Half the fitted capsule's axis length in the input's units.
	};

	/**
	 * @brief Fits a capsule along the longest side of a box given its half extents.
	 * @param a_half The box's half extents on X, Y and Z.
	 * @param a_radiusRule Radius rule selecting the mean or hypotenuse of the other two half sides.
	 */
	[[nodiscard]] inline BoxCapsuleFit FitBoxCapsule(const float a_half[3], BoxCapsuleRadius a_radiusRule) noexcept
	{
		const std::size_t longest = a_half[0] >= a_half[1] && a_half[0] >= a_half[2] ? 0 : (a_half[1] >= a_half[2] ? 1 : 2);
		const float otherA = a_half[(longest + 1) % 3];
		const float otherB = a_half[(longest + 2) % 3];
		if (a_radiusRule == BoxCapsuleRadius::kHypotenuseOfOtherHalves)
			return { longest, std::hypot(otherA, otherB), a_half[longest] };
		const float radius = 0.5F * (otherA + otherB);
		return { longest, radius, std::max(a_half[longest] - radius, 0.0F) };
	}
}
