#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace NativeLLF::DeliveryPolicy
{
	/** @brief Dirty upload interval between two record arrays. */
	struct DirtyRange
	{
		uint32_t first = 0, last = 0;
		bool identical = false;
	};

	/** @brief Computes the contiguous dirty range between previous and next records. */
	template <class Record, class Equal>
	DirtyRange Compare(std::span<const Record> previous, std::span<const Record> next, Equal equal)
	{
		const auto common = std::min(previous.size(), next.size());
		size_t first = 0;
		while (first < common && equal(previous[first], next[first]))
			++first;
		size_t rangeEnd = next.size();
		if (next.size() <= previous.size())
			while (rangeEnd > first && equal(previous[rangeEnd - 1], next[rangeEnd - 1]))
				--rangeEnd;
		return { uint32_t(first), uint32_t(rangeEnd), previous.size() == next.size() && first == next.size() };
	}

	/** @brief Include changed gains and restore records that are no longer lit by a flame. */
	template <class Gain>
	DirtyRange UpdateGains(DirtyRange dirty, std::span<float> resident, Gain gain)
	{
		for (uint32_t i = 0; i < resident.size(); ++i) {
			const float next = gain(i);
			if (next == resident[i])
				continue;
			resident[i] = next;
			if (dirty.first == dirty.last)
				dirty = { i, i + 1, false };
			else {
				dirty.first = std::min(dirty.first, i);
				dirty.last = std::max(dirty.last, i + 1);
				dirty.identical = false;
			}
		}
		return dirty;
	}

	/** @brief Returns the dirty range when the resident buffer matches, otherwise the full range. */
	constexpr DirtyRange UploadRange(uint64_t resident, uint64_t previous, uint32_t count, DirtyRange dirty)
	{
		return resident && resident == previous ? dirty : DirtyRange{ 0, count, false };
	}

}
