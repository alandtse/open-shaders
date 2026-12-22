#pragma once

namespace Util::ProjectionMath
{
	/** @brief Affine map from eye-local screen position (0..1, y down) to view-space xy per unit view depth: view.xy = (mul * screen + add) * depth. */
	struct ScreenToViewTransform
	{
		float mulX;
		float mulY;
		float addX;
		float addY;
	};

	/**
	 * @brief Builds the screen-to-view transform for a perspective projection, including off-axis frustum offsets.
	 *
	 * VR headsets have asymmetric per-eye frusta, so the projection's third-column terms shift the principal point
	 * and must not be dropped. Pass zero offsets for a symmetric projection.
	 *
	 * @param proj00 Projection x scale (row 0, column 0).
	 * @param proj11 Projection y scale (row 1, column 1).
	 * @param proj02 Projection x offset (row 0, column 2).
	 * @param proj12 Projection y offset (row 1, column 2).
	 * @param sideBySide True when positions are rebuilt from side-by-side screen x, which doubles the x scale.
	 */
	inline ScreenToViewTransform MakeScreenToView(float proj00, float proj11, float proj02, float proj12, bool sideBySide)
	{
		ScreenToViewTransform transform{
			2.0f / proj00,
			-2.0f / proj11,
			-(1.0f + proj02) / proj00,
			(1.0f - proj12) / proj11,
		};
		if (sideBySide)
			transform.mulX *= 2.0f;
		return transform;
	}
}
