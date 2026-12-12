#pragma once

#include "Features/GPUParticles/SlabAllocator.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GPUParticlesRuntime
{
	using InstanceToken = uint64_t;
	inline constexpr InstanceToken kInvalidToken = 0;

	inline constexpr uint32_t TokenSlot(InstanceToken a_token) noexcept { return static_cast<uint32_t>(a_token & 0xFFFFFFFFull); }
	inline constexpr uint32_t TokenGeneration(InstanceToken a_token) noexcept { return static_cast<uint32_t>(a_token >> 32); }
	inline constexpr InstanceToken MakeToken(uint32_t a_generation, uint32_t a_slot) noexcept
	{
		return (static_cast<uint64_t>(a_generation) << 32) | a_slot;
	}

	/** @brief 64-bit FNV-1a of a preset name. */
	inline constexpr uint64_t HashName(std::string_view a_text) noexcept
	{
		uint64_t hash = 14695981039346656037ull;
		for (const unsigned char c : a_text) {
			hash ^= c;
			hash *= 1099511628211ull;
		}
		return hash;
	}

	/** @brief What the kernel needs to know of one emitter preset. */
	struct ArchetypeSummary
	{
		std::string name;
		uint32_t requestedQuota = 0;
		float lifeMax = 1.0f;
	};

	/** @brief Immutable preset table, looked up by name without building a string. */
	class ArchetypeRegistry
	{
	public:
		explicit ArchetypeRegistry(std::vector<ArchetypeSummary> a_items) :
			items_(std::move(a_items))
		{
			byName_.reserve(items_.size());
			for (uint32_t index = 0; index < items_.size(); ++index)
				byName_.try_emplace(items_[index].name, index);
		}

		/** @brief The preset named @p a_name, or null. */
		const ArchetypeSummary* Find(std::string_view a_name) const noexcept
		{
			const auto found = byName_.find(a_name);
			return found == byName_.end() ? nullptr : &items_[found->second];
		}

		/** @brief The position of @p a_item, which must come from Find on this registry. */
		uint32_t IndexOf(const ArchetypeSummary* a_item) const noexcept { return static_cast<uint32_t>(a_item - items_.data()); }

		size_t Size() const noexcept { return items_.size(); }

		/** @brief The preset at @p a_index, which must be below Size(). */
		const ArchetypeSummary& At(size_t a_index) const noexcept { return items_[a_index]; }

	private:
		struct NameHash
		{
			using is_transparent = void;
			size_t operator()(std::string_view a_name) const noexcept { return static_cast<size_t>(HashName(a_name)); }
		};

		std::vector<ArchetypeSummary> items_;
		std::unordered_map<std::string, uint32_t, NameHash, std::equal_to<>> byName_;
	};

	enum class InstanceState : uint8_t
	{
		Free = 0,
		Active,
		Draining
	};

	/** @brief Hands out generation-checked instance tokens to any thread. */
	class TokenTable
	{
	public:
		explicit TokenTable(uint32_t a_capacity) :
			entries_(a_capacity)
		{
			for (uint32_t slot = a_capacity; slot > 0; --slot)
				free_.push_back(slot - 1);
		}

		/** @brief A fresh token, or kInvalidToken when every slot is taken. */
		InstanceToken Allocate()
		{
			std::lock_guard lock(mutex_);
			if (free_.empty())
				return kInvalidToken;
			const uint32_t slot = free_.back();
			free_.pop_back();
			entries_[slot].allocated = true;
			return MakeToken(entries_[slot].generation, slot);
		}

		bool IsValid(InstanceToken a_token) const
		{
			const uint32_t slot = TokenSlot(a_token);
			std::lock_guard lock(mutex_);
			return a_token != kInvalidToken && slot < entries_.size() && entries_[slot].allocated &&
			       entries_[slot].generation == TokenGeneration(a_token);
		}

		/** @brief Frees @p a_slot; every token issued for it stops being valid. */
		void Retire(uint32_t a_slot)
		{
			std::lock_guard lock(mutex_);
			if (a_slot >= entries_.size() || !entries_[a_slot].allocated)
				return;
			Bump(entries_[a_slot]);
			free_.push_back(a_slot);
		}

		/** @brief Frees every slot and invalidates every token issued so far. */
		void RetireAll()
		{
			std::lock_guard lock(mutex_);
			free_.clear();
			for (uint32_t slot = static_cast<uint32_t>(entries_.size()); slot > 0; --slot) {
				Bump(entries_[slot - 1]);
				free_.push_back(slot - 1);
			}
		}

	private:
		struct Entry
		{
			uint32_t generation = 1;
			bool allocated = false;
		};

		static void Bump(Entry& a_entry) noexcept
		{
			a_entry.allocated = false;
			a_entry.generation = a_entry.generation == UINT32_MAX ? 1 : a_entry.generation + 1;
		}

		mutable std::mutex mutex_;
		std::vector<Entry> entries_;
		std::vector<uint32_t> free_;
	};

	struct SpawnRequest
	{
		std::string presetName;
		float worldPos[3] = { 0.0f, 0.0f, 0.0f };
		float durationSeconds = -1.0f;
		bool allowLargeQuota = true;
	};

	/** @brief A pool range the GPU must clear before its new owner first emits into it. */
	struct PendingSlabClear
	{
		uint32_t slotBase = 0;
		uint32_t quota = 0;
		uint32_t deadCountIndex = 0;
	};

	/** @brief One running effect instance, owned by the render thread. */
	struct InstanceRecord
	{
		InstanceToken token = kInvalidToken;
		InstanceState state = InstanceState::Free;
		uint32_t archetypeIndex = 0;
		SlabAllocation slab{};
		float worldPos[3] = { 0.0f, 0.0f, 0.0f };
		float spawnCarry = 0.0f;
		float lastWorldPos[3] = { 0.0f, 0.0f, 0.0f };
		bool hasLastWorldPos = false;
		float ttlRemaining = -1.0f;
		float drainRemaining = 0.0f;
		float lifeMax = 1.0f;
		float lastActiveDt = 0.0f;  ///< Seconds of this step spent active by an instance that began draining in it.
	};

	/**
	 * @brief The instance lifecycle: other threads only take tokens and queue spawns; the render thread drains the queue once
	 * a frame and alone owns the records, the pool and the live list.
	 */
	class RuntimeKernel
	{
	public:
		explicit RuntimeKernel(uint32_t a_maxInstances = 1024u) :
			tokens_(a_maxInstances),
			instances_(a_maxInstances)
		{
			live_.reserve(a_maxInstances);
		}

		void ConfigurePool(uint32_t a_slotBase, uint32_t a_superblockCount, uint32_t a_deadCountBase)
		{
			deadCountBase_ = a_deadCountBase;
			slabs_.Configure(a_slotBase, a_superblockCount);
		}

		/** @brief The current preset table; safe from any thread. */
		std::shared_ptr<const ArchetypeRegistry> Archetypes() const
		{
			std::shared_lock lock(archetypeMutex_);
			return archetypes_;
		}

		/**
		 * @brief Queues a spawn request at a world position; safe from any thread.
		 * @return A token for the queued request, valid at once. The next drain may still refuse it (no pool range left), which
		 * retires the token; a reset retires it too.
		 * @details Each queued spawn holds a token, so the queue never outgrows the token table.
		 */
		InstanceToken Spawn(SpawnRequest a_request)
		{
			std::lock_guard lock(queueMutex_);
			const auto registry = Archetypes();
			const auto* archetype = registry->Find(a_request.presetName);
			if (!archetype || SlabAllocator::QuantizeQuota(archetype->requestedQuota, a_request.allowLargeQuota) == 0)
				return kInvalidToken;
			const InstanceToken token = tokens_.Allocate();
			if (token != kInvalidToken)
				queue_.push_back({ token, std::move(a_request) });
			return token;
		}

		/** @brief Drops every instance and queued spawn and swaps in @p a_registry when given; the GPU pool must be wiped. */
		void ResetAll(std::shared_ptr<const ArchetypeRegistry> a_registry = nullptr)
		{
			{
				std::lock_guard lock(queueMutex_);
				if (a_registry) {
					std::unique_lock registryLock(archetypeMutex_);
					archetypes_ = std::move(a_registry);
				}
				queue_.clear();
				tokens_.RetireAll();
			}
			slabs_.Reset();
			for (const uint32_t slot : live_)
				instances_[slot] = {};
			live_.clear();
			pendingWipe_.store(true, std::memory_order_release);
		}

		/**
		 * @brief Starts the queued spawns, then ages every live instance by @p a_simDt.
		 * @param a_outClears Ranges the GPU must clear this frame, reused by the caller.
		 * @return True when the whole GPU pool must be wiped first.
		 */
		bool ConsumeAndAdvance(float a_simDt, bool a_paused, std::vector<PendingSlabClear>& a_outClears)
		{
			a_outClears.clear();
			const bool wipe = pendingWipe_.exchange(false, std::memory_order_acq_rel);
			{
				std::lock_guard lock(queueMutex_);
				scratch_.clear();
				scratch_.swap(queue_);
			}
			if (!scratch_.empty()) {
				const auto registry = Archetypes();
				for (const auto& spawn : scratch_)
					Init(spawn, *registry, a_outClears);
			}
			if (a_paused || !(a_simDt > 0.0f))
				return wipe;
			for (size_t index = 0; index < live_.size();) {
				const uint32_t slot = live_[index];
				auto& record = instances_[slot];
				record.lastActiveDt = 0.0f;
				if (record.state == InstanceState::Active && record.ttlRemaining > 0.0f) {
					const float activeFor = record.ttlRemaining;
					record.ttlRemaining -= a_simDt;
					if (record.ttlRemaining <= 0.0f) {
						StartDrain(record);
						record.lastActiveDt = activeFor;
					}
				}
				if (record.state == InstanceState::Draining) {
					// particles born in the step that ended emission skip that step's aging, so the drain starts with the next one
					if (record.lastActiveDt <= 0.0f)
						record.drainRemaining -= a_simDt;
					if (record.drainRemaining <= 0.0f)
						Reap(record, a_outClears);
				}
				index += index < live_.size() && live_[index] == slot ? 1 : 0;
			}
			return wipe;
		}

		/** @brief The live record of @p a_token, or null. */
		const InstanceRecord* Find(InstanceToken a_token) const noexcept
		{
			const uint32_t slot = TokenSlot(a_token);
			if (a_token == kInvalidToken || slot >= instances_.size())
				return nullptr;
			const auto& record = instances_[slot];
			return record.state != InstanceState::Free && record.token == a_token ? &record : nullptr;
		}

		/** @brief Slots of every active or draining instance, in no fixed order. */
		std::span<const uint32_t> Live() const noexcept { return live_; }

		/** @brief The record at @p a_slot, which must come from Live(); render thread only. */
		InstanceRecord& Record(uint32_t a_slot) noexcept { return instances_[a_slot]; }
		/** @brief The record at @p a_slot, which must come from Live(); render thread only. */
		const InstanceRecord& Record(uint32_t a_slot) const noexcept { return instances_[a_slot]; }

		/** @brief The pool's allocator; render thread only. */
		const SlabAllocator& Slabs() const noexcept { return slabs_; }

		/** @brief Queued spawns dropped so far because the pool had no range left for them. */
		uint32_t RefusedSpawns() const noexcept { return refusedSpawns_; }

	private:
		struct QueuedSpawn
		{
			InstanceToken token = kInvalidToken;
			SpawnRequest request{};
		};

		void Init(const QueuedSpawn& a_spawn, const ArchetypeRegistry& a_registry, std::vector<PendingSlabClear>& a_outClears)
		{
			const uint32_t slot = TokenSlot(a_spawn.token);
			if (!tokens_.IsValid(a_spawn.token) || slot >= instances_.size())
				return;
			const auto& request = a_spawn.request;
			const auto* archetype = a_registry.Find(request.presetName);
			SlabAllocation slab;
			if (!archetype || !slabs_.Allocate(archetype->requestedQuota, slab, request.allowLargeQuota)) {
				++refusedSpawns_;
				tokens_.Retire(slot);
				return;
			}

			instances_[slot] = {
				.token = a_spawn.token,
				.state = InstanceState::Active,
				.archetypeIndex = a_registry.IndexOf(archetype),
				.slab = slab,
				.worldPos = { request.worldPos[0], request.worldPos[1], request.worldPos[2] },
				.ttlRemaining = request.durationSeconds,
				.lifeMax = archetype->lifeMax,
			};
			live_.push_back(slot);
			a_outClears.push_back({ slab.slotBase, slab.quota, deadCountBase_ + slot });
		}

		/** @brief Stops emitting and lets the particles already out live their life. */
		static void StartDrain(InstanceRecord& a_record) noexcept
		{
			a_record.state = InstanceState::Draining;
			a_record.drainRemaining = a_record.lifeMax > 0.0f ? a_record.lifeMax : 0.0f;
		}

		void Reap(InstanceRecord& a_record, std::vector<PendingSlabClear>& a_outClears)
		{
			if (a_record.state == InstanceState::Free)
				return;
			const uint32_t slot = TokenSlot(a_record.token);
			if (a_record.slab.valid) {
				a_outClears.push_back({ a_record.slab.slotBase, a_record.slab.quota, deadCountBase_ + slot });
				slabs_.Free(a_record.slab);
			}
			a_record = {};
			if (const auto found = std::ranges::find(live_, slot); found != live_.end()) {
				*found = live_.back();
				live_.pop_back();
			}
			tokens_.Retire(slot);
		}

		uint32_t deadCountBase_ = 0;
		uint32_t refusedSpawns_ = 0;
		mutable std::shared_mutex archetypeMutex_;
		std::shared_ptr<const ArchetypeRegistry> archetypes_ = std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{});
		SlabAllocator slabs_;
		TokenTable tokens_;
		std::mutex queueMutex_;
		std::vector<QueuedSpawn> queue_;
		std::vector<QueuedSpawn> scratch_;
		std::vector<InstanceRecord> instances_;
		std::vector<uint32_t> live_;
		std::atomic<bool> pendingWipe_{ false };
	};
}
