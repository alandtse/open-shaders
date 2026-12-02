#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

namespace DX12Native::WorldClusters
{
	// Power-of-two world cells remain aligned across negative coordinates and
	// are independent of viewport, projection, receiver depth and geometry AS.
	inline constexpr uint32_t kMaxAxisCells = 32;
	inline constexpr float kMinCellExtent = 256.0f;
	inline constexpr float kMinMotionMargin = 64.0f;
	inline constexpr float kRelativeMotionMargin = 0.0625f;
	inline constexpr uint32_t kTargetSphereTests = 8u * 1024u * 1024u;
	inline constexpr uint32_t kMaxClustersPerStep = 16384u;
	inline constexpr uint32_t kThreadGroupSize = 64u;

	struct Sphere
	{
		std::array<float, 3> center{};
		float radius = 0;
	};
	static_assert(sizeof(Sphere) == 16);

	struct Grid
	{
		std::array<float, 3> origin{};
		std::array<float, 3> extent{};
		std::array<uint32_t, 3> size{};
		uint32_t Count() const { return size[0] * size[1] * size[2]; }
	};

	inline bool Valid(const Sphere& sphere)
	{
		return std::isfinite(sphere.radius) && sphere.radius > 0 &&
		       std::ranges::all_of(sphere.center, [](float p) { return std::isfinite(p); });
	}

	inline Sphere Envelope(Sphere sphere)
	{
		sphere.radius += std::max(kMinMotionMargin, sphere.radius * kRelativeMotionMargin);
		return sphere;
	}

	// A slot may be reused with different emitter metadata or camera matrices,
	// but only if its indexed influence remains inside the conservative sphere.
	inline bool Contains(const Sphere& envelope, const Sphere& current)
	{
		if (!Valid(envelope) || !Valid(current) || envelope.radius < current.radius)
			return false;
		const double margin = double(envelope.radius) - current.radius;
		double distanceSquared = 0;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const double delta = double(envelope.center[axis]) - current.center[axis];
			distanceSquared += delta * delta;
		}
		return distanceSquared <= margin * margin;
	}

	inline std::optional<Grid> MakeGrid(std::span<const Sphere> spheres)
	{
		if (spheres.empty() || !std::ranges::all_of(spheres, Valid))
			return std::nullopt;
		Grid grid;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			double lower = double(spheres.front().center[axis]) - spheres.front().radius;
			double upper = double(spheres.front().center[axis]) + spheres.front().radius;
			for (const auto& sphere : spheres) {
				lower = std::min(lower, double(sphere.center[axis]) - sphere.radius);
				upper = std::max(upper, double(sphere.center[axis]) + sphere.radius);
			}
			double step = kMinCellExtent;
			while (step * (kMaxAxisCells - 1) < upper - lower)
				step *= 2;
			for (;;) {
				const double origin = std::floor(lower / step) * step;
				// Round the upper boundary outwards, including a sphere tangent to it.
				const double count = std::floor((upper - origin) / step) + 1;
				if (count <= kMaxAxisCells) {
					grid.origin[axis] = float(origin);
					grid.extent[axis] = float(step);
					if (!std::isfinite(grid.origin[axis]) || !std::isfinite(grid.extent[axis]) ||
						double(grid.origin[axis]) > lower || double(grid.origin[axis]) + step * count <= upper)
						return std::nullopt;
					grid.size[axis] = uint32_t(count);
					break;
				}
				step *= 2;
			}
		}
		return grid;
	}

	inline uint32_t StepSize(uint32_t remaining, uint32_t lights)
	{
		const auto target = std::clamp(kTargetSphereTests / std::max(lights, 1u), kThreadGroupSize, kMaxClustersPerStep);
		return std::min(remaining, target / kThreadGroupSize * kThreadGroupSize);
	}
}
