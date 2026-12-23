#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace DX12
{
	/** @brief Smallest selectable subcell size in game units. */
	inline constexpr uint32_t kMinSubcellSize = 4096;
	/** @brief Largest selectable subcell size in game units. */
	inline constexpr uint32_t kMaxSubcellSize = 16384;
	/** @brief Increment between selectable subcell sizes. */
	inline constexpr uint32_t kSubcellSizeStep = 2048;
	/** @brief Selectable subcell sizes. */
	inline constexpr auto kSubcellSizes = [] {
		std::array<uint32_t, (kMaxSubcellSize - kMinSubcellSize) / kSubcellSizeStep + 1> sizes{};
		for (size_t i = 0; i < sizes.size(); ++i)
			sizes[i] = kMinSubcellSize + static_cast<uint32_t>(i) * kSubcellSizeStep;
		return sizes;
	}();
	/** @brief Active grid radius in subcells. */
	inline constexpr int kGridRadius = 1;
	/** @brief Active grid width in subcells per axis. */
	inline constexpr int kGridDiameter = 2 * kGridRadius + 1;
	/** @brief Number of active subcells. */
	inline constexpr size_t kGridCapacity = kGridDiameter * kGridDiameter;
	/** @brief Predictive ring radius in subcells. */
	inline constexpr int kPredictiveRadius = kGridRadius + 1;
	/** @brief Predictive grid width in subcells per axis. */
	inline constexpr int kPredictiveDiameter = 2 * kPredictiveRadius + 1;
	/** @brief Number of predictive ring subcells. */
	inline constexpr size_t kPredictiveCapacity = kPredictiveDiameter * kPredictiveDiameter - kGridCapacity;
	/** @brief Number of corner subcells in the predictive ring. */
	inline constexpr size_t kPredictiveCornerCount = 4;
	/** @brief Number of side subcells in the predictive ring. */
	inline constexpr size_t kPredictiveSideCount = kPredictiveCapacity - kPredictiveCornerCount;

	/** @brief Identifies one runtime subcell, independent of any on-disk cache. */
	struct SubcellKey
	{
		uint32_t scope = 0;
		int64_t x = 0, y = 0;
		/** @brief Compares two subcell keys. */
		bool operator==(const SubcellKey&) const = default;
	};

	/** @brief Returns the subcell coordinate containing a position even for negative coordinates. */
	inline std::optional<int64_t> Coordinate(double position, uint32_t size)
	{
		if (!std::isfinite(position) || !std::ranges::contains(kSubcellSizes, size))
			return std::nullopt;
		const double result = std::floor(position / double(size));
		if (result < double(std::numeric_limits<int64_t>::min()) ||
			result >= double(std::numeric_limits<int64_t>::max()))
			return std::nullopt;
		return int64_t(result);
	}

	/** @brief Calculates the nine active subcells around a point, closest first. */
	inline std::optional<std::array<SubcellKey, kGridCapacity>> Neighborhood(uint32_t scope, uint32_t size, double x, double y)
	{
		const auto centerX = Coordinate(x, size), centerY = Coordinate(y, size);
		if (!scope || !centerX || !centerY || *centerX <= std::numeric_limits<int64_t>::min() + kPredictiveRadius ||
			*centerX >= std::numeric_limits<int64_t>::max() - kPredictiveRadius ||
			*centerY <= std::numeric_limits<int64_t>::min() + kPredictiveRadius ||
			*centerY >= std::numeric_limits<int64_t>::max() - kPredictiveRadius)
			return std::nullopt;
		std::array<SubcellKey, kGridCapacity> tiles{};
		size_t index = 0;
		for (int radius = 0; radius <= kGridRadius; ++radius)
			for (int dy = -radius; dy <= radius; ++dy)
				for (int dx = -radius; dx <= radius; ++dx)
					if (std::max(std::abs(dx), std::abs(dy)) == radius)
						tiles[index++] = { scope, *centerX + dx, *centerY + dy };
		return tiles;
	}

	/** @brief Calculates the outer predictive ring around a point. */
	inline std::optional<std::array<SubcellKey, kPredictiveCapacity>> PredictiveNeighborhood(
		uint32_t scope, uint32_t size, double x, double y)
	{
		const auto center = Neighborhood(scope, size, x, y);
		if (!center)
			return std::nullopt;
		const auto origin = center->front();
		std::array<SubcellKey, kPredictiveCapacity> tiles{};
		size_t side = 0, corner = kPredictiveSideCount;
		for (int64_t dy = -kPredictiveRadius; dy <= kPredictiveRadius; ++dy)
			for (int64_t dx = -kPredictiveRadius; dx <= kPredictiveRadius; ++dx) {
				if (std::max(std::abs(dx), std::abs(dy)) != kPredictiveRadius)
					continue;
				const bool outerCorner = std::abs(dx) == kPredictiveRadius && std::abs(dy) == kPredictiveRadius;
				tiles[outerCorner ? corner++ : side++] = { scope, origin.x + dx, origin.y + dy };
			}
		return tiles;
	}

	/** @brief One tile in a loading preparation order. */
	struct LoadingTileRequest
	{
		SubcellKey key;
		bool predictive = false;
		bool corner = false;
	};

	/** @brief Orders active and predictive tiles for preparation at a queued destination. */
	inline std::optional<std::array<LoadingTileRequest, kGridCapacity + kPredictiveCapacity>> LoadingPreparationOrder(
		uint32_t scope, uint32_t size, double x, double y)
	{
		const auto active = Neighborhood(scope, size, x, y);
		const auto predictive = PredictiveNeighborhood(scope, size, x, y);
		if (!active || !predictive)
			return std::nullopt;
		std::array<LoadingTileRequest, kGridCapacity + kPredictiveCapacity> order{};
		for (size_t i = 0; i < active->size(); ++i)
			order[i] = { (*active)[i], false, false };
		for (size_t i = 0; i < predictive->size(); ++i)
			order[active->size() + i] = { (*predictive)[i], true, i >= kPredictiveSideCount };
		return order;
	}

}
