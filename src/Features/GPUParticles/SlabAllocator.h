#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <vector>

namespace GPUParticlesRuntime
{
	/** @brief One emitter's slot range in the particle pool. */
	struct SlabAllocation
	{
		uint32_t slotBase = 0;
		uint32_t quota = 0;
		uint32_t superblockIndex = 0;
		uint32_t superblockCount = 1;
		uint32_t subIndex = 0;
		bool valid = false;
		uint32_t id = 0;  ///< Unique per allocation, so a stale copy never frees the range's next owner.
	};

	/**
	 * @brief Hands out power-of-four slot ranges from fixed superblocks of the particle pool.
	 * @details A superblock is free exactly when its size class is zero; that flag is the only free list, so
	 * repeated allocate / free cycles never grow any container.
	 */
	class SlabAllocator
	{
	public:
		static constexpr uint32_t kSuperblockSlots = 4096u;
		static constexpr std::array<uint32_t, 4> kSizeClasses = { 64u, 256u, 1024u, 4096u };

		/** @brief The slot count an allocation of @p a_requested slots takes, or 0 when it cannot be served. */
		static constexpr uint32_t QuantizeQuota(uint32_t a_requested, bool a_allowMultiSuperblock = false) noexcept
		{
			if (a_requested == 0)
				return 0;
			if (a_requested <= kSuperblockSlots) {
				for (const uint32_t sizeClass : kSizeClasses) {
					if (a_requested <= sizeClass)
						return sizeClass;
				}
			}
			if (!a_allowMultiSuperblock)
				return 0;
			if (a_requested > UINT32_MAX - kSuperblockSlots)
				return 0;
			return (a_requested + kSuperblockSlots - 1u) / kSuperblockSlots * kSuperblockSlots;
		}

		/** @brief Lays out @p a_superblockCount empty superblocks starting at pool slot @p a_baseSlot. */
		void Configure(uint32_t a_baseSlot, uint32_t a_superblockCount)
		{
			baseSlot_ = a_baseSlot;
			superblocks_.assign(a_superblockCount, {});
			ids_.assign(static_cast<size_t>(a_superblockCount) * kMaxSubs, 0u);
			Reset();
		}

		/** @brief Frees every allocation at once; no handle taken before stays valid. */
		void Reset() noexcept
		{
			for (auto& partials : partialByClass_)
				partials.clear();
			std::ranges::fill(ids_, 0u);
			for (uint32_t index = 0; index < SuperblockCount(); ++index)
				superblocks_[index] = { baseSlot_ + index * kSuperblockSlots };
		}

		/** @brief Takes a range of at least @p a_requestedSlots slots; false when the pool has no room. */
		bool Allocate(uint32_t a_requestedSlots, SlabAllocation& a_out, bool a_allowMultiSuperblock = false)
		{
			a_out = {};
			const uint32_t sizeClass = QuantizeQuota(a_requestedSlots, a_allowMultiSuperblock);
			if (sizeClass == 0)
				return false;
			if (sizeClass > kSuperblockSlots)
				return AllocateRun(sizeClass / kSuperblockSlots, a_out);

			auto& partials = partialByClass_[ClassIndex(sizeClass)];
			while (!partials.empty() && superblocks_[partials.back()].freeMask == 0)
				partials.pop_back();

			uint32_t superblockIndex = partials.empty() ? FirstFree() : partials.back();
			if (superblockIndex == kNone)
				return false;
			auto& superblock = superblocks_[superblockIndex];
			if (partials.empty() || partials.back() != superblockIndex) {
				const uint32_t subCount = kSuperblockSlots / sizeClass;
				superblock.sizeClass = sizeClass;
				superblock.freeMask = subCount >= 64u ? ~0ull : (1ull << subCount) - 1ull;
				superblock.allocatedCount = 0;
				partials.push_back(superblockIndex);
			}

			const uint32_t subIndex = static_cast<uint32_t>(std::countr_zero(superblock.freeMask));
			superblock.freeMask &= ~(1ull << subIndex);
			++superblock.allocatedCount;
			if (superblock.freeMask == 0)
				partials.pop_back();

			a_out = { superblock.baseSlot + subIndex * sizeClass, sizeClass, superblockIndex, 1u, subIndex, true, Stamp(superblockIndex, subIndex) };
			return true;
		}

		/** @brief Returns @p a_alloc to the pool and clears it; a stale or repeated free changes nothing. */
		void Free(SlabAllocation& a_alloc)
		{
			if (!a_alloc.valid || a_alloc.superblockIndex >= SuperblockCount() ||
				a_alloc.superblockCount > SuperblockCount() - a_alloc.superblockIndex) {
				a_alloc = {};
				return;
			}
			if (a_alloc.superblockCount > 1u) {
				FreeRun(a_alloc);
				a_alloc = {};
				return;
			}
			auto& superblock = superblocks_[a_alloc.superblockIndex];
			const uint64_t bit = a_alloc.subIndex < 64u ? 1ull << a_alloc.subIndex : 0;
			if (superblock.run || superblock.sizeClass != a_alloc.quota || bit == 0 || (superblock.freeMask & bit) != 0 ||
				!Owns(a_alloc.superblockIndex, a_alloc.subIndex, a_alloc.id)) {
				a_alloc = {};
				return;
			}
			ids_[IdIndex(a_alloc.superblockIndex, a_alloc.subIndex)] = 0u;

			const bool wasFull = superblock.freeMask == 0;
			superblock.freeMask |= bit;
			--superblock.allocatedCount;
			auto& partials = partialByClass_[ClassIndex(superblock.sizeClass)];
			if (superblock.allocatedCount == 0) {
				std::erase(partials, a_alloc.superblockIndex);
				superblock.sizeClass = 0;
				superblock.freeMask = 0;
			} else if (wasFull) {
				partials.push_back(a_alloc.superblockIndex);
			}
			a_alloc = {};
		}

		/** @brief Superblocks laid out by Configure. */
		uint32_t SuperblockCount() const noexcept { return static_cast<uint32_t>(superblocks_.size()); }

		/** @brief Superblocks holding no allocation. */
		uint32_t FreeSuperblockCount() const noexcept
		{
			return static_cast<uint32_t>(std::ranges::count(superblocks_, 0u, &Superblock::sizeClass));
		}

	private:
		static constexpr uint32_t kNone = UINT32_MAX;
		static constexpr uint32_t kMaxSubs = kSuperblockSlots / kSizeClasses[0];

		static constexpr size_t IdIndex(uint32_t a_superblock, uint32_t a_sub) noexcept
		{
			return static_cast<size_t>(a_superblock) * kMaxSubs + a_sub;
		}

		uint32_t Stamp(uint32_t a_superblock, uint32_t a_sub) noexcept
		{
			nextId_ = nextId_ == UINT32_MAX ? 1u : nextId_ + 1u;
			ids_[IdIndex(a_superblock, a_sub)] = nextId_;
			return nextId_;
		}

		bool Owns(uint32_t a_superblock, uint32_t a_sub, uint32_t a_id) const noexcept
		{
			return a_id != 0u && a_sub < kMaxSubs && ids_[IdIndex(a_superblock, a_sub)] == a_id;
		}

		struct Superblock
		{
			uint32_t baseSlot = 0;
			uint32_t sizeClass = 0;
			uint64_t freeMask = 0;
			uint32_t allocatedCount = 0;
			bool run = false;
		};

		static constexpr uint32_t ClassIndex(uint32_t a_sizeClass) noexcept
		{
			return static_cast<uint32_t>(std::ranges::find(kSizeClasses, a_sizeClass) - kSizeClasses.begin()) & 3u;
		}

		uint32_t FirstFree() const noexcept
		{
			const auto found = std::ranges::find(superblocks_, 0u, &Superblock::sizeClass);
			return found == superblocks_.end() ? kNone : static_cast<uint32_t>(found - superblocks_.begin());
		}

		bool AllocateRun(uint32_t a_blocks, SlabAllocation& a_out)
		{
			uint32_t runLength = 0;
			for (uint32_t index = 0; index < SuperblockCount(); ++index) {
				runLength = superblocks_[index].sizeClass == 0 ? runLength + 1 : 0;
				if (runLength < a_blocks)
					continue;
				const uint32_t first = index + 1 - a_blocks;
				for (uint32_t block = first; block <= index; ++block)
					superblocks_[block] = { superblocks_[block].baseSlot, kSuperblockSlots, 0, 1, true };
				a_out = { superblocks_[first].baseSlot, a_blocks * kSuperblockSlots, first, a_blocks, 0, true, Stamp(first, 0u) };
				return true;
			}
			return false;
		}

		void FreeRun(const SlabAllocation& a_alloc)
		{
			const auto first = superblocks_.begin() + a_alloc.superblockIndex;
			const auto last = first + a_alloc.superblockCount;
			const bool owned = a_alloc.quota == a_alloc.superblockCount * kSuperblockSlots && Owns(a_alloc.superblockIndex, 0u, a_alloc.id) &&
			                   std::all_of(first, last, [](const Superblock& a_block) {
								   return a_block.run && a_block.allocatedCount == 1;
							   });
			if (!owned)
				return;
			ids_[IdIndex(a_alloc.superblockIndex, 0u)] = 0u;
			for (auto block = first; block != last; ++block)
				*block = { block->baseSlot };
		}

		uint32_t baseSlot_ = 0;
		uint32_t nextId_ = 0;
		std::vector<Superblock> superblocks_;
		std::vector<uint32_t> ids_;
		std::array<std::vector<uint32_t>, kSizeClasses.size()> partialByClass_{};
	};
}
