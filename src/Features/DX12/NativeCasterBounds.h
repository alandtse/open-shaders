#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace DX12Native
{
	/** @brief Conservative bounds for all triangles represented by a dynamic TLAS. */
	struct CasterBounds
	{
		/** @brief Sentinel extent for an empty bounds box. */
		static constexpr double infinity = std::numeric_limits<double>::infinity();
		std::array<double, 3> lower{ infinity, infinity, infinity };
		std::array<double, 3> upper{ -infinity, -infinity, -infinity };
		bool reliable = true;

		/** @brief Reports whether the bounds are reliable and well-formed. */
		bool Valid() const
		{
			if (!reliable)
				return false;
			for (size_t axis = 0; axis < 3; ++axis)
				if (!std::isfinite(lower[axis]) || !std::isfinite(upper[axis]) || lower[axis] > upper[axis])
					return false;
			return true;
		}

		/** @brief Grows the bounds to include one point. */
		void IncludePoint(const std::array<float, 3>& point)
		{
			for (size_t axis = 0; axis < 3; ++axis) {
				if (!std::isfinite(point[axis])) {
					reliable = false;
					return;
				}
				lower[axis] = std::min(lower[axis], double(point[axis]));
				upper[axis] = std::max(upper[axis], double(point[axis]));
			}
		}

		/** @brief Grows the bounds to include another bounds box. */
		void Include(const CasterBounds& bounds)
		{
			if (!bounds.Valid()) {
				reliable = false;
				return;
			}
			for (size_t axis = 0; axis < 3; ++axis) {
				lower[axis] = std::min(lower[axis], bounds.lower[axis]);
				upper[axis] = std::max(upper[axis], bounds.upper[axis]);
			}
		}

		/** @brief Transforms bounds by a row-major affine transform and pads for GPU arithmetic. */
		static CasterBounds Transform(const CasterBounds& source, const std::array<float, 12>& rows)
		{
			CasterBounds result;
			if (!source.Valid()) {
				result.reliable = false;
				return result;
			}
			for (size_t row = 0; row < 3; ++row) {
				double lo = rows[row * 4 + 3], hi = lo, magnitude = std::abs(lo);
				for (size_t col = 0; col < 3; ++col) {
					const double a = double(rows[row * 4 + col]) * source.lower[col];
					const double b = double(rows[row * 4 + col]) * source.upper[col];
					lo += std::min(a, b);
					hi += std::max(a, b);
					magnitude += std::max(std::abs(a), std::abs(b));
				}
				// Pad outwards for GPU float arithmetic and normalized skin weights.
				const double margin = 2.0 + 128.0 * std::numeric_limits<float>::epsilon() * std::max(1.0, magnitude);
				result.lower[row] = lo - margin;
				result.upper[row] = hi + margin;
			}
			result.reliable = result.Valid();
			return result;
		}

		/** @brief Float bounds packed for the GPU ABI. */
		struct Packed
		{
			std::array<float, 4> lower{}, upper{};
		};

		/** @brief Packs the bounds outward to floats, or returns zero when unreliable. */
		Packed Pack() const
		{
			Packed result;
			if (!Valid())
				return result;
			for (size_t axis = 0; axis < 3; ++axis) {
				if (lower[axis] <= -std::numeric_limits<float>::max() || upper[axis] >= std::numeric_limits<float>::max())
					return {};
				result.lower[axis] = std::nextafter(float(lower[axis]), -std::numeric_limits<float>::infinity());
				result.upper[axis] = std::nextafter(float(upper[axis]), std::numeric_limits<float>::infinity());
				if (!std::isfinite(result.lower[axis]) || !std::isfinite(result.upper[axis]))
					return {};
			}
			result.lower[3] = 1.0f;
			return result;
		}
	};
}
