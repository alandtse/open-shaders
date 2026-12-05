#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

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

	// Retain conservative envelopes at unchanged ordered indices. An emitter
	// can move inside its envelope without invalidating the cluster publication.
	inline bool UpdateEnvelopes(std::span<const Sphere> observed, std::span<const Sphere> previous,
		std::vector<Sphere>& output)
	{
		output.clear();
		output.reserve(observed.size());
		for (size_t i = 0; i < observed.size(); ++i) {
			if (!Valid(observed[i])) {
				output.clear();
				return false;
			}
			const auto sphere = i < previous.size() && Contains(previous[i], observed[i]) ?
				previous[i] : Envelope(observed[i]);
			if (!Valid(sphere)) {
				output.clear();
				return false;
			}
			output.push_back(sphere);
		}
		return true;
	}

	inline bool EnvelopesCover(std::span<const Sphere> envelopes, std::span<const Sphere> observed)
	{
		if (envelopes.size() != observed.size())
			return false;
		for (size_t i = 0; i < observed.size(); ++i)
			if (!Contains(envelopes[i], observed[i]))
				return false;
		return true;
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

	inline bool SameGrid(const Grid& a, const Grid& b)
	{
		return a.origin == b.origin && a.extent == b.extent && a.size == b.size;
	}

	inline bool GridCovers(const Grid& grid, std::span<const Sphere> spheres)
	{
		if (spheres.empty())
			return false;
		for (uint32_t axis = 0; axis < 3; ++axis)
			if (!grid.size[axis] || grid.size[axis] > kMaxAxisCells || !(grid.extent[axis] > 0) ||
				!std::isfinite(grid.origin[axis]) || !std::isfinite(grid.extent[axis]))
				return false;
		for (const auto& sphere : spheres) {
			if (!Valid(sphere))
				return false;
			for (uint32_t axis = 0; axis < 3; ++axis)
				if (double(sphere.center[axis]) - sphere.radius < grid.origin[axis] ||
					double(sphere.center[axis]) + sphere.radius >= double(grid.origin[axis]) + double(grid.extent[axis]) * grid.size[axis])
					return false;
		}
		return true;
	}

	struct DirtyMembership
	{
		std::vector<uint32_t> cells;
		bool rebuildStatic = false;
	};

	// Mark the union of the old and new sphere bounds at changed ordered
	// indices. Include cells touching a boundary conservatively; no cell
	// outside this union can acquire or lose the corresponding mask bit.
	inline DirtyMembership FindDirtyMembership(const Grid& grid,
		std::span<const Sphere> previous, uint32_t previousPrepared,
		std::span<const Sphere> next, uint32_t nextPrepared)
	{
		DirtyMembership result;
		std::vector<uint8_t> marked(grid.Count(), 0);
		const auto mark = [&](const Sphere& sphere) {
			std::array<uint32_t, 3> lo{}, hi{};
			for (uint32_t axis = 0; axis < 3; ++axis) {
				const double origin = grid.origin[axis], extent = grid.extent[axis];
				const double lower = std::floor((double(sphere.center[axis]) - sphere.radius - origin) / extent) - 1;
				const double upper = std::floor((double(sphere.center[axis]) + sphere.radius - origin) / extent) + 1;
				if (upper < 0 || lower >= grid.size[axis])
					return;
				lo[axis] = uint32_t(std::clamp(lower, 0.0, double(grid.size[axis] - 1)));
				hi[axis] = uint32_t(std::clamp(upper, 0.0, double(grid.size[axis] - 1)));
			}
			for (uint32_t z = lo[2]; z <= hi[2]; ++z)
				for (uint32_t y = lo[1]; y <= hi[1]; ++y) {
					const auto offset = grid.size[0] * (y + grid.size[1] * z);
					std::fill(marked.begin() + offset + lo[0], marked.begin() + offset + hi[0] + 1, uint8_t(1));
				}
		};
		// The caller only uses incremental mode for validated, identical grids
		// that cover both memberships. A changed prefix classification matters
		// even when its sphere is unchanged: its persistent static bit changes.
		for (size_t i = 0; i < std::max(previous.size(), next.size()); ++i) {
			const bool had = i < previous.size(), has = i < next.size();
			const bool wasStatic = had && i < previousPrepared, isStatic = has && i < nextPrepared;
			const bool same = had && has && previous[i].center == next[i].center && previous[i].radius == next[i].radius;
			if (same && wasStatic == isStatic)
				continue;
			result.rebuildStatic |= wasStatic || isStatic;
			if (had)
				mark(previous[i]);
			if (has)
				mark(next[i]);
		}
		for (uint32_t i = 0; i < grid.Count(); ++i)
			if (marked[i])
				result.cells.push_back(i);
		return result;
	}

	inline uint32_t StepSize(uint32_t remaining, uint32_t lights)
	{
		const auto target = std::clamp(kTargetSphereTests / std::max(lights, 1u), kThreadGroupSize, kMaxClustersPerStep);
		return std::min(remaining, target / kThreadGroupSize * kThreadGroupSize);
	}
}
