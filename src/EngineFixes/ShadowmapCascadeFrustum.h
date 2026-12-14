#pragma once

#include <algorithm>

namespace ShadowmapCascadeFrustum
{
	/** @brief Widens each axis to its larger opposing edge; the sun cascade fit mirrors only right and top. */
	template <class Frustum>
	Frustum Symmetrize(Frustum frustum)
	{
		frustum.fRight = std::max(frustum.fRight, -frustum.fLeft);
		frustum.fLeft = -frustum.fRight;
		frustum.fTop = std::max(frustum.fTop, -frustum.fBottom);
		frustum.fBottom = -frustum.fTop;
		return frustum;
	}
}
