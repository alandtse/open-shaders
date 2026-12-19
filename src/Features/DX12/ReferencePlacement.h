#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace DX12
{
	/** @brief Placed reference a captured shape came from, with its pose at capture; formID 0 is never revalidated. */
	struct ReferencePlacement
	{
		uint32_t formID = 0;
		std::array<float, 7> pose{};  // Position, Euler angles and scale.

		/** @brief Compares two captured placements. */
		bool operator==(const ReferencePlacement&) const = default;
	};

	/**
	 * @brief Visits a bounded slice of shape sources, resuming at the cursor and wrapping at the end.
	 * Consecutive shapes of one placement are visited once.
	 */
	template <class At, class Visit>
	void SweepPlacements(size_t& cursor, size_t total, size_t maxShapes, size_t maxVisits, At&& at, Visit&& visit)
	{
		ReferencePlacement previous;
		size_t visits = 0;
		for (size_t remaining = std::min(total, maxShapes); remaining; --remaining) {
			if (cursor >= total)
				cursor = 0;
			const ReferencePlacement& placement = at(cursor);
			if (placement.formID && placement != previous) {
				if (visits == maxVisits)
					return;
				++visits;
				previous = placement;
				visit(placement);
			}
			++cursor;
		}
	}
}
