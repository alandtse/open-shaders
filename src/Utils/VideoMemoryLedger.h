#pragma once

#include "Utils/FeatureNames.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Util
{
	/** @brief Who a tracked video memory allocation belongs to. */
	enum class VideoMemoryGroup : uint8_t
	{
		GameTextures,
		GameRenderTargets,
		GameDepth,
		GameBuffers,
		OpenShaders,
		Module
	};

	/** @brief One live allocation. */
	struct VideoMemoryAllocation
	{
		VideoMemoryGroup group = VideoMemoryGroup::Module;
		std::string owner;   ///< Resource name prefix for OpenShaders, module name for Module, empty for the game's groups
		std::string name;    ///< Debug name, empty when the resource has none
		std::string origin;  ///< Module and offset of the code that created it
		uint64_t bytes = 0;
	};

	/** @brief Thread-safe totals of live video memory allocations per owner. It never calls into D3D. */
	class VideoMemoryLedger
	{
	public:
		/** @brief One owner's live total. */
		struct Row
		{
			VideoMemoryGroup group;
			std::string owner;
			uint64_t bytes = 0;
			uint32_t count = 0;
		};

		/** @brief Every owner's total, largest first, and their sum. */
		struct Summary
		{
			std::vector<Row> rows;
			uint64_t trackedBytes = 0;
			uint64_t leftoverBytes = 0;  ///< Game targets still alive from before the last target setup
		};

		/** @brief Records a new allocation under an id the caller never reuses. */
		void Add(uint64_t a_id, VideoMemoryAllocation a_allocation)
		{
			const std::scoped_lock lock(mutex);
			const auto [it, inserted] = live.try_emplace(a_id, Entry{ std::move(a_allocation) });
			if (inserted)
				Credit(it->second.allocation);
		}

		/** @brief Stores an allocation's debug name; one of our own moves to the owner the name gives. */
		void Rename(uint64_t a_id, std::string_view a_name)
		{
			const std::scoped_lock lock(mutex);
			const auto it = live.find(a_id);
			if (it == live.end())
				return;
			auto& allocation = it->second.allocation;
			allocation.name = a_name;
			if (allocation.group != VideoMemoryGroup::OpenShaders)
				return;
			Debit(allocation);
			allocation.owner = ParseFeatureName(a_name).feature;
			Credit(allocation);
		}

		/** @brief Drops a released allocation. */
		void Remove(uint64_t a_id)
		{
			const std::scoped_lock lock(mutex);
			const auto it = live.find(a_id);
			if (it == live.end())
				return;
			Debit(it->second.allocation);
			if (it->second.leftover)
				leftoverBytes -= it->second.allocation.bytes;
			live.erase(it);
		}

		/** @brief Marks the game's live targets as leftovers: the setup that follows replaces all of them. */
		void BeginTargetSetup()
		{
			const std::scoped_lock lock(mutex);
			leftoverBytes = 0;
			for (auto& [id, entry] : live) {
				const auto group = entry.allocation.group;
				entry.leftover = group == VideoMemoryGroup::GameRenderTargets || group == VideoMemoryGroup::GameDepth;
				if (entry.leftover)
					leftoverBytes += entry.allocation.bytes;
			}
		}

		/** @brief Totals per owner, largest first. */
		Summary Summarize() const
		{
			Summary summary;
			{
				const std::scoped_lock lock(mutex);
				summary.leftoverBytes = leftoverBytes;
				summary.rows.reserve(totals.size());
				for (const auto& [key, total] : totals) {
					summary.rows.push_back({ key.first, key.second, total.bytes, total.count });
					summary.trackedBytes += total.bytes;
				}
			}
			std::ranges::stable_sort(summary.rows, std::ranges::greater{}, &Row::bytes);
			return summary;
		}

		/** @brief The live total of every owner together. */
		uint64_t TotalBytes() const
		{
			const std::scoped_lock lock(mutex);
			uint64_t bytes = 0;
			for (const auto& [key, total] : totals)
				bytes += total.bytes;
			return bytes;
		}

		/** @brief One owner's live total, or 0 when it holds nothing. */
		uint64_t BytesOf(VideoMemoryGroup a_group, const std::string& a_owner) const
		{
			const std::scoped_lock lock(mutex);
			const auto it = totals.find(OwnerKey{ a_group, a_owner });
			return it == totals.end() ? 0 : it->second.bytes;
		}

		/** @brief The largest live allocations, largest first. */
		std::vector<VideoMemoryAllocation> Largest(size_t a_count) const
		{
			const std::scoped_lock lock(mutex);
			std::vector<const VideoMemoryAllocation*> order;
			order.reserve(live.size());
			for (const auto& [id, entry] : live)
				order.push_back(&entry.allocation);
			const auto count = static_cast<std::ptrdiff_t>(std::min(a_count, order.size()));
			std::ranges::partial_sort(order, order.begin() + count, std::ranges::greater{}, &VideoMemoryAllocation::bytes);
			std::vector<VideoMemoryAllocation> largest;
			largest.reserve(static_cast<size_t>(count));
			for (std::ptrdiff_t i = 0; i < count; ++i)
				largest.push_back(*order[static_cast<size_t>(i)]);
			return largest;
		}

	private:
		struct Entry
		{
			VideoMemoryAllocation allocation;
			bool leftover = false;
		};

		struct Total
		{
			uint64_t bytes = 0;
			uint32_t count = 0;
		};

		using OwnerKey = std::pair<VideoMemoryGroup, std::string>;

		void Credit(const VideoMemoryAllocation& a_allocation)
		{
			auto& total = totals[OwnerKey{ a_allocation.group, a_allocation.owner }];
			total.bytes += a_allocation.bytes;
			++total.count;
		}

		void Debit(const VideoMemoryAllocation& a_allocation)
		{
			const auto it = totals.find(OwnerKey{ a_allocation.group, a_allocation.owner });
			it->second.bytes -= a_allocation.bytes;
			if (--it->second.count == 0)
				totals.erase(it);
		}

		mutable std::mutex mutex;
		std::unordered_map<uint64_t, Entry> live;
		std::map<OwnerKey, Total> totals;
		uint64_t leftoverBytes = 0;
	};
}
