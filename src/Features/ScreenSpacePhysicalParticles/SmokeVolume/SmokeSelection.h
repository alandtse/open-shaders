#pragma once

#include "Features/ScreenSpacePhysicalParticles/Utils/ReplacedSprites.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ranges>
#include <utility>
#include <vector>

/** @brief Which tracked fires become smoke volumes; free of engine calls so it can be tested alone. */
namespace ScreenSpacePhysicalParticles::Smoke
{
	/** @brief Ratio between neighbouring voxel sizes. */
	inline constexpr float kVoxelSizeStep = 1.25F;

	/** @brief One tracked fire as the selection sees it. */
	template <class T>
	struct Candidate
	{
		const T* system{};
		float distance{};
		bool visible{};
		bool replaced{};

		[[nodiscard]] constexpr float Rank() const noexcept { return ReplacedSprites::RankDistance(distance, replaced); }
	};

	/** @brief The at most @p a_count best fires within @p a_maximumDistance: visible ones first, then nearest. */
	template <class T>
	[[nodiscard]] std::vector<const T*> PickFires(std::vector<Candidate<T>>& a_candidates, std::size_t a_count, float a_maximumDistance)
	{
		std::erase_if(a_candidates, [a_maximumDistance](const auto& candidate) { return candidate.Rank() >= a_maximumDistance; });
		std::ranges::sort(a_candidates, std::ranges::less{}, [](const auto& candidate) { return std::pair(!candidate.visible, candidate.Rank()); });
		std::vector<const T*> picked;
		for (const auto& candidate : a_candidates | std::views::take(a_count))
			picked.push_back(candidate.system);
		return picked;
	}

	/**
	 * @brief Voxel edge along one axis whose grid holds smoke of length @p a_extent and its margins, within the given limits.
	 *
	 * It grows at once but shrinks only when the smoke fits with a step to spare, so a gusty plume does not flicker between two sizes.
	 */
	[[nodiscard]] inline float FitVoxelSize(float a_current, float a_extent, std::uint32_t a_gridVoxels, std::uint32_t a_marginVoxels, float a_finest, float a_coarsest)
	{
		const float usableVoxels = static_cast<float>(a_gridVoxels - 2 * a_marginVoxels);
		float size = std::clamp(a_current, a_finest, a_coarsest);
		while (size < a_coarsest && a_extent > size * usableVoxels)
			size = std::min(size * kVoxelSizeStep, a_coarsest);
		while (size > a_finest && a_extent * kVoxelSizeStep * kVoxelSizeStep <= size * usableVoxels)
			size = std::max(size / kVoxelSizeStep, a_finest);
		return size;
	}

	/** @brief Thread groups needed to cover a grid from its floor to @p a_top plus a margin. */
	[[nodiscard]] inline std::uint32_t LayerGroups(float a_top, float a_voxelSize, std::uint32_t a_marginVoxels, std::uint32_t a_gridLayers, std::uint32_t a_groupSize)
	{
		const auto layers = static_cast<std::uint32_t>(std::ceil(std::max(a_top, 0.0F) / a_voxelSize)) + a_marginVoxels;
		return (std::min(layers, a_gridLayers) + a_groupSize - 1) / a_groupSize;
	}
}
