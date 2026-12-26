#pragma once

#include <array>
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	// Half-open dirty rectangles in destination texels; mirrored by OrthographicHeightUpdate.hlsl.
	struct alignas(16) OrthographicHeightUpdate
	{
		std::array<std::int32_t, 2> shift{};
		std::uint32_t dimension{};
		std::uint32_t regionCount{};
		std::array<std::array<std::int32_t, 4>, 2> rectangles{};  // min XY, max XY
		std::uint32_t preserve{};
		std::array<std::uint32_t, 3> padding{};

		static OrthographicHeightUpdate Build(std::uint32_t size,
			std::array<std::int32_t, 2> delta, bool reuse)
		{
			OrthographicHeightUpdate result{};
			result.shift = delta;
			result.dimension = size;
			const auto n = static_cast<std::int32_t>(size);
			for (auto distance : delta)
				reuse &= distance > -n && distance < n;
			result.preserve = reuse ? 1U : 0U;
			if (!reuse) {
				result.rectangles[0] = { 0, 0, n, n };
				result.regionCount = 1;
				return result;
			}
			std::array<std::int32_t, 4> retained{ 0, 0, n, n };
			for (std::size_t axis = 0; axis < 2; ++axis) {
				auto exposed = retained;
				if (delta[axis] > 0) {
					exposed[axis] = n - delta[axis];
					retained[axis + 2] = exposed[axis];
				} else if (delta[axis] < 0) {
					exposed[axis + 2] = -delta[axis];
					retained[axis] = exposed[axis + 2];
				} else {
					continue;
				}
				result.rectangles[result.regionCount++] = exposed;
			}
			return result;
		}

		/** @brief True when a square of half-width @p a_radius around a destination texel position reaches a dirty rectangle. */
		[[nodiscard]] bool Touches(float a_x, float a_y, float a_radius) const noexcept
		{
			for (std::uint32_t i = 0; i < regionCount; ++i) {
				const auto& rectangle = rectangles[i];
				if (a_x + a_radius >= static_cast<float>(rectangle[0]) && a_x - a_radius <= static_cast<float>(rectangle[2]) &&
					a_y + a_radius >= static_cast<float>(rectangle[1]) && a_y - a_radius <= static_cast<float>(rectangle[3]))
					return true;
			}
			return false;
		}

		[[nodiscard]] std::uint32_t DirtyCount() const noexcept
		{
			std::uint32_t count = 0;
			for (std::uint32_t i = 0; i < regionCount; ++i) {
				const auto& rectangle = rectangles[i];
				count += (rectangle[2] - rectangle[0]) * (rectangle[3] - rectangle[1]);
			}
			return count;
		}
	};
	static_assert(sizeof(OrthographicHeightUpdate) == 64);
}
