#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace DX12Native
{
	/** @brief Sorts entries by distance and drops those beyond the limit; an entry without a usable distance comes last. */
	template <class Entry>
	void KeepNearest(std::vector<Entry>& entries, size_t limit)
	{
		for (auto& entry : entries)
			if (!std::isfinite(entry.distance))
				entry.distance = std::numeric_limits<float>::max();
		std::ranges::stable_sort(entries, {}, &Entry::distance);
		if (entries.size() > limit)
			entries.resize(limit);
	}
}
