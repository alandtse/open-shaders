#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace DX12Native
{
	/** @brief Counts the parts, vertices, bones and indices one capture hands on, so its limits hold before anything is decoded. */
	class CaptureBudget
	{
	public:
		CaptureBudget(size_t partLimit, size_t vertexLimit, size_t boneLimit, size_t indexLimit) :
			freeParts(partLimit), freeVertices(vertexLimit), freeBones(boneLimit), freeIndices(indexLimit) {}

		/** @brief True while another part may fit. */
		[[nodiscard]] bool Open() const { return freeParts && freeVertices && freeBones && freeIndices; }
		[[nodiscard]] size_t FreeVertices() const { return freeVertices; }
		[[nodiscard]] size_t FreeBones() const { return freeBones; }
		[[nodiscard]] size_t FreeIndices() const { return freeIndices; }

		/** @brief Takes one part of the given size, or returns false and changes nothing when it does not fit. */
		bool Take(size_t vertices, size_t bones, size_t indices)
		{
			if (!freeParts || vertices > freeVertices || bones > freeBones || indices > freeIndices)
				return false;
			--freeParts;
			freeVertices -= vertices;
			freeBones -= bones;
			freeIndices -= indices;
			return true;
		}

	private:
		size_t freeParts, freeVertices, freeBones, freeIndices;
	};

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
