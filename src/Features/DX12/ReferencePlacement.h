#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace DX12
{
	/** @brief One child slot on the route from the reference root to a selected switch child. */
	struct SwitchStep
	{
		uint16_t slot;
		bool selector;

		bool operator==(const SwitchStep&) const = default;

		/** @brief Checks the slot against the current children and, on switches, the active index. */
		[[nodiscard]] bool Matches(size_t count, std::optional<int32_t> active) const noexcept
		{
			return slot < count && selector == active.has_value() && (!active || *active == slot);
		}
	};

	using SwitchPath = std::shared_ptr<const std::vector<SwitchStep>>;

	/** @brief Placed reference a captured shape came from, with its pose at capture; formID 0 is never revalidated. */
	struct ReferencePlacement
	{
		uint32_t formID = 0;
		std::array<float, 7> pose{};  // Position, Euler angles and scale.
		SwitchPath switchPath{};

		/** @brief Retains the captured pose while descending into a selected branch. */
		[[nodiscard]] ReferencePlacement WithSwitchPath(const SwitchPath& path) const
		{
			return { formID, pose, path };
		}

		/** @brief Exact snapshot identity for eviction, independent of movement thresholds. */
		bool operator==(const ReferencePlacement& other) const
		{
			return formID == other.formID && pose == other.pose &&
			       (switchPath == other.switchPath || (switchPath && other.switchPath && *switchPath == *other.switchPath));
		}

		/** @brief Ignores pose writeback noise relative to the original capture. */
		[[nodiscard]] bool MatchesPose(const ReferencePlacement& current) const noexcept
		{
			constexpr float kAngleToleranceRadians = 1e-5f;
			for (size_t axis = 0; axis < 3; ++axis) {
				if (!Util::ApproxEqual(pose[axis], current.pose[axis], Util::kRangeChangeEpsilon) ||
					!Util::ApproxEqual(pose[axis + 3], current.pose[axis + 3], kAngleToleranceRadians))
					return false;
			}
			return formID == current.formID && Util::ApproxEqual(pose.back(), current.pose.back(), Util::kUniformScaleEpsilon);
		}
	};

	/** @brief Group zero is runtime geometry, followed by resident and predictive tiles. */
	struct PlacementCursor
	{
		size_t group = 0;
		size_t shape = 0;
	};

	/** @brief Visits at most one circuit, resuming at the first unprocessed shape after either budget runs out. */
	template <class GridView, class Visit>
	void SweepPlacements(PlacementCursor& cursor, const GridView& grid, size_t maxShapes, size_t maxVisits, Visit&& visit)
	{
		const size_t groups = 1 + grid.resident.size() + grid.predictiveResident.size();
		if (cursor.group >= groups)
			cursor = {};
		const auto start = cursor;
		const ReferencePlacement* previous = nullptr;
		for (size_t step = 0; step <= groups; ++step) {
			const auto* tile = cursor.group == 0                    ? nullptr :
			                   cursor.group <= grid.resident.size() ? grid.resident[cursor.group - 1].get() :
			                                                          grid.predictiveResident[cursor.group - 1 - grid.resident.size()].get();
			const size_t shapes = !cursor.group ? grid.runtimeShapes.size() : tile ? tile->shapes.size() :
			                                                                         0;
			const size_t count = shapes + (tile && tile->alphaInputs ? tile->alphaInputs->size() - tile->alphaCursor : 0);
			const size_t end = step == groups ? std::min(start.shape, count) : count;
			while (cursor.shape < end) {
				if (!maxShapes)
					return;
				const ReferencePlacement* source = nullptr;
				if (cursor.shape < shapes) {
					const auto& shape = !cursor.group ? grid.runtimeShapes[cursor.shape].shape : tile->shapes[cursor.shape];
					if (shape)
						source = &shape->source;
				} else {
					source = &(*tile->alphaInputs)[tile->alphaCursor + (cursor.shape - shapes)].source;
				}
				if (source && source->formID && (!previous || *source != *previous)) {
					if (!maxVisits)
						return;
					--maxVisits;
					previous = source;
					visit(*source);
				}
				--maxShapes;
				++cursor.shape;
			}
			if (step == groups)
				return;
			cursor = { (cursor.group + 1) % groups, 0 };
		}
	}
}
