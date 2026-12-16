#pragma once

#include <algorithm>

namespace InteriorSunDepth
{
	/** Largest depth range growth; caps shadow depth precision loss at one bit. */
	inline constexpr float kMaxRangeScale = 2.0f;

	/**
	 * @brief How far an orthographic shadow camera's depth range must grow to cover the receiver and the shell.
	 * @param depthRow Row 2 of the camera's world-to-camera matrix: depth axis in xyz, offset in w.
	 * @param player World position of the receiver.
	 * @param shellMin Lower corner of the interior shell bounds.
	 * @param shellMax Upper corner of the interior shell bounds.
	 * @param receiverReach Extra receiver distance, as a fraction of the current depth range.
	 * @return The growth factor, or 1 when the range need not grow.
	 */
	template <class Point, class Bounds>
	float Extent(const float (&depthRow)[4], const Point& player, const Bounds& shellMin, const Bounds& shellMax, float receiverReach)
	{
		const float receiver = depthRow[0] * player.x + depthRow[1] * player.y + depthRow[2] * player.z + depthRow[3] + receiverReach;
		const float farthest = std::max(depthRow[0] * shellMin.x, depthRow[0] * shellMax.x) +
		                       std::max(depthRow[1] * shellMin.y, depthRow[1] * shellMax.y) +
		                       std::max(depthRow[2] * shellMin.z, depthRow[2] * shellMax.z);
		const float shell = farthest + depthRow[3];
		const float extent = std::min({ receiver, shell, kMaxRangeScale });
		return extent > 1.0f ? extent : 1.0f;
	}

	/** @brief Grows the far plane by @p extent and rescales the depth row so depth stays in [0, 1]. */
	template <class Frustum>
	void Extend(Frustum& frustum, float (&depthRow)[4], float extent)
	{
		frustum.fFar = frustum.fNear + (frustum.fFar - frustum.fNear) * extent;
		for (auto& value : depthRow)
			value /= extent;
	}
}
