#pragma once

#include "Features/GPUParticles/SlabAllocator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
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

	/** @brief 64-bit FNV-1a of a tag or node name. */
	inline constexpr uint64_t HashTag(std::string_view a_text) noexcept
	{
		uint64_t hash = 14695981039346656037ull;
		for (const unsigned char c : a_text) {
			hash ^= c;
			hash *= 1099511628211ull;
		}
		return hash;
	}

	/** @brief Counts each side pool an instance holds besides its particle slots. */
	struct SubpoolDemand
	{
		uint32_t crossSlots = 0;
		uint32_t ribbonStreams = 0;
		uint32_t meshInstances = 0;
		uint32_t surfaceBounceSlots = 0;
		uint32_t sceneMeshCaptureTargets = 0;
		uint32_t sceneLights = 0;
	};

	/** @brief Shares the side pools between instances; a reservation is all or nothing. */
	class SubpoolArena
	{
	public:
		void Configure(const SubpoolDemand& a_limits) noexcept
		{
			limits_ = a_limits;
			used_ = {};
		}

		void Reset() noexcept { used_ = {}; }

		/** @brief Reserves @p a_demand in full or not at all. */
		bool TryReserve(const SubpoolDemand& a_demand) noexcept
		{
			const bool fits = std::ranges::all_of(kFields, [&](auto a_field) {
				return a_demand.*a_field <= limits_.*a_field - std::min(used_.*a_field, limits_.*a_field);
			});
			if (fits) {
				for (const auto field : kFields)
					used_.*field += a_demand.*field;
			}
			return fits;
		}

		/** @brief Gives back a reservation made by TryReserve. */
		void Release(const SubpoolDemand& a_demand) noexcept
		{
			for (const auto field : kFields)
				used_.*field -= std::min(used_.*field, a_demand.*field);
		}

		const SubpoolDemand& Used() const noexcept { return used_; }

	private:
		static constexpr std::array<uint32_t SubpoolDemand::*, 6> kFields{ &SubpoolDemand::crossSlots, &SubpoolDemand::ribbonStreams,
			&SubpoolDemand::meshInstances, &SubpoolDemand::surfaceBounceSlots, &SubpoolDemand::sceneMeshCaptureTargets, &SubpoolDemand::sceneLights };

		SubpoolDemand limits_{};
		SubpoolDemand used_{};
	};

	/** @brief What the kernel needs to know of one emitter preset. */
	struct ArchetypeSummary
	{
		std::string name;
		uint32_t requestedQuota = 0;
		float lifeMax = 1.0f;
		float ribbonLifetime = 0.0f;
		bool needsAsyncAsset = false;
		SubpoolDemand subpoolDemand{};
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
			size_t operator()(std::string_view a_name) const noexcept { return static_cast<size_t>(HashTag(a_name)); }
		};

		std::vector<ArchetypeSummary> items_;
		std::unordered_map<std::string, uint32_t, NameHash, std::equal_to<>> byName_;
	};

	enum class HostKind : uint8_t
	{
		WorldPosition = 0,
		ObjectRefHandle,
		ObjectRefNode,
		ActiveEffectTriple
	};

	/** @brief Identifies one active effect on one actor. */
	struct ActiveEffectKey
	{
		uint32_t actorHandle = 0;
		uint16_t uniqueId = 0;
		uint32_t effectFormId = 0;

		bool operator==(const ActiveEffectKey&) const noexcept = default;
	};

	/** @brief A caller's name for an instance on one target. */
	struct TagKey
	{
		uint32_t targetHandle = 0;
		uint64_t tagHash = 0;

		bool operator==(const TagKey&) const noexcept = default;
	};

	struct KeyHash
	{
		size_t operator()(const ActiveEffectKey& a_key) const noexcept
		{
			uint64_t hash = a_key.actorHandle * 0x9E3779B97F4A7C15ull;
			hash ^= a_key.uniqueId * 0xBF58476D1CE4E5B9ull;
			hash ^= a_key.effectFormId * 0x94D049BB133111EBull;
			return static_cast<size_t>(hash ^ (hash >> 30));
		}
		size_t operator()(const TagKey& a_key) const noexcept
		{
			const uint64_t hash = a_key.targetHandle * 0x9E3779B97F4A7C15ull ^ a_key.tagHash;
			return static_cast<size_t>(hash ^ (hash >> 30));
		}
	};

	enum class InstanceState : uint8_t
	{
		Free = 0,
		PendingAsset,
		Active,
		Draining
	};

	/** @brief Hands out generation-checked instance tokens to any thread. */
	class TokenTable
	{
	public:
		explicit TokenTable(uint32_t a_capacity) { Configure(a_capacity); }

		void Configure(uint32_t a_capacity)
		{
			std::lock_guard lock(mutex_);
			entries_.assign(a_capacity, {});
			free_.clear();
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

	/** @brief Per-instance values a caller may change while it runs; a field changes only when its flag is set. */
	struct DynamicOverrides
	{
		enum Field : uint8_t
		{
			kRate = 1 << 0,
			kTint = 1 << 1,
			kEmissive = 1 << 2,
			kPosition = 1 << 3,
			kActive = 1 << 4
		};

		uint8_t fields = 0;
		float rateScale = 1.0f;
		float colorTint[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		float emissiveScale = 1.0f;
		float worldPos[3] = { 0.0f, 0.0f, 0.0f };
		bool active = true;
	};

	struct SpawnRequest
	{
		std::string presetName;
		HostKind hostKind = HostKind::WorldPosition;
		uint32_t targetHandle = 0;
		std::string nodeName;
		ActiveEffectKey effectKey{};
		bool hasTag = false;
		TagKey tagKey{};
		float worldPos[3] = { 0.0f, 0.0f, 0.0f };
		float durationSeconds = -1.0f;
		bool allowLargeQuota = false;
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
		HostKind hostKind = HostKind::WorldPosition;
		uint32_t targetHandle = 0;
		uint64_t nodeNameHash = 0;
		std::string nodeName;
		ActiveEffectKey effectKey{};
		bool hasTag = false;
		TagKey tagKey{};
		SlabAllocation slab{};
		SubpoolDemand subpool{};
		float rateScale = 1.0f;
		float colorTint[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		float emissiveScale = 1.0f;
		float worldPos[3] = { 0.0f, 0.0f, 0.0f };
		bool positionPinned = false;
		bool active = true;
		uint32_t pendingBurstCount = 0;
		float spawnCarry = 0.0f;
		float lastWorldPos[3] = { 0.0f, 0.0f, 0.0f };
		bool hasLastWorldPos = false;
		float ttlRemaining = -1.0f;
		float drainRemaining = 0.0f;
		float lifeMax = 1.0f;
		float ribbonLifetime = 0.0f;

		/** @brief True when the instance sits at worldPos rather than following its host. */
		bool UsesOwnPosition() const noexcept { return hostKind == HostKind::WorldPosition || positionPinned; }
	};

	/**
	 * @brief The instance lifecycle: other threads only take tokens and queue commands; the render thread drains the
	 * queue once a frame and alone owns the records, the pool and the indexes.
	 */
	class RuntimeKernel
	{
	public:
		static constexpr size_t kMaxQueuedCommands = 8192;

		explicit RuntimeKernel(uint32_t a_maxInstances = 1024u) :
			tokens_(a_maxInstances),
			instances_(a_maxInstances)
		{
			live_.reserve(a_maxInstances);
		}

		void ConfigurePool(uint32_t a_slotBase, uint32_t a_superblockCount, uint32_t a_deadCountBase, const SubpoolDemand& a_subpoolLimits)
		{
			deadCountBase_ = a_deadCountBase;
			slabs_.Configure(a_slotBase, a_superblockCount);
			subpools_.Configure(a_subpoolLimits);
		}

		/** @brief The current preset table; safe from any thread. */
		std::shared_ptr<const ArchetypeRegistry> Archetypes() const
		{
			std::shared_lock lock(archetypeMutex_);
			return archetypes_;
		}

		/** @brief Queues a new instance; the token is valid at once and the instance starts at the next drain. */
		InstanceToken Spawn(SpawnRequest a_request)
		{
			const auto registry = Archetypes();
			const auto* archetype = registry->Find(a_request.presetName);
			if (!archetype || SlabAllocator::QuantizeQuota(archetype->requestedQuota, a_request.allowLargeQuota) == 0)
				return kInvalidToken;
			const InstanceToken token = tokens_.Allocate();
			if (token == kInvalidToken)
				return kInvalidToken;
			if (!Enqueue({ .kind = CommandKind::Init, .token = token, .spawn = std::move(a_request) })) {
				tokens_.Retire(TokenSlot(token));
				return kInvalidToken;
			}
			return token;
		}

		bool SetOverrides(InstanceToken a_token, const DynamicOverrides& a_overrides)
		{
			return tokens_.IsValid(a_token) && Enqueue({ .kind = CommandKind::Overrides, .token = a_token, .overrides = a_overrides });
		}

		bool Burst(InstanceToken a_token, uint32_t a_count)
		{
			return tokens_.IsValid(a_token) && Enqueue({ .kind = CommandKind::Burst, .token = a_token, .count = a_count });
		}

		/** @brief Bursts the instance holding @p a_tag when the queue is drained; safe from any thread. */
		bool BurstByTag(const TagKey& a_tag, uint32_t a_count) { return Enqueue({ .kind = CommandKind::BurstByTag, .count = a_count, .tag = a_tag }); }

		bool Stop(InstanceToken a_token, bool a_drain = true)
		{
			return tokens_.IsValid(a_token) && Enqueue({ .kind = CommandKind::Stop, .token = a_token, .drain = a_drain });
		}

		/** @brief Stops every instance hosted by the active effect @p a_owner. */
		bool StopByOwner(const ActiveEffectKey& a_owner, bool a_drain = true)
		{
			return Enqueue({ .kind = CommandKind::StopByOwner, .drain = a_drain, .owner = a_owner });
		}

		bool StopByTag(const TagKey& a_tag, bool a_drain = true) { return Enqueue({ .kind = CommandKind::StopByTag, .drain = a_drain, .tag = a_tag }); }

		/** @brief Drops every instance and queued command and swaps in @p a_registry when given; the GPU pool must be wiped. */
		void ResetAll(std::shared_ptr<const ArchetypeRegistry> a_registry = nullptr)
		{
			if (a_registry) {
				std::unique_lock lock(archetypeMutex_);
				archetypes_ = std::move(a_registry);
			}
			{
				std::lock_guard lock(queueMutex_);
				queue_.clear();
			}
			tokens_.RetireAll();
			slabs_.Reset();
			subpools_.Reset();
			tagIndex_.clear();
			ownerIndex_.clear();
			for (const uint32_t slot : live_)
				instances_[slot] = {};
			live_.clear();
			pendingWipe_.store(true, std::memory_order_release);
		}

		/**
		 * @brief Runs the queued commands, then ages every live instance by @p a_simDt.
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
				for (const auto& command : scratch_)
					Run(command, *registry, a_outClears);
			}
			if (a_paused || !(a_simDt > 0.0f))
				return wipe;
			for (size_t index = 0; index < live_.size();) {
				const uint32_t slot = live_[index];
				auto& record = instances_[slot];
				if (record.state == InstanceState::Active && record.ttlRemaining > 0.0f) {
					record.ttlRemaining -= a_simDt;
					if (record.ttlRemaining <= 0.0f)
						StopRecord(record, true, a_outClears);
				}
				if (record.state == InstanceState::Draining) {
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

		/** @brief Slots of every pending, active or draining instance, in no fixed order. */
		std::span<const uint32_t> Live() const noexcept { return live_; }
		InstanceRecord& Record(uint32_t a_slot) noexcept { return instances_[a_slot]; }
		const InstanceRecord& Record(uint32_t a_slot) const noexcept { return instances_[a_slot]; }

		/** @brief Starts draining @p a_token because its host is gone. */
		void MarkHostLost(InstanceToken a_token, std::vector<PendingSlabClear>& a_outClears)
		{
			if (auto* record = FindActive(a_token))
				StopRecord(*record, true, a_outClears);
		}

		const SlabAllocator& Slabs() const noexcept { return slabs_; }
		const SubpoolArena& Subpools() const noexcept { return subpools_; }

	private:
		enum class CommandKind : uint8_t
		{
			Init,
			Overrides,
			Burst,
			BurstByTag,
			Stop,
			StopByOwner,
			StopByTag
		};

		struct Command
		{
			CommandKind kind = CommandKind::Init;
			InstanceToken token = kInvalidToken;
			SpawnRequest spawn{};
			DynamicOverrides overrides{};
			uint32_t count = 0;
			bool drain = true;
			ActiveEffectKey owner{};
			TagKey tag{};
		};

		bool Enqueue(Command&& a_command)
		{
			std::lock_guard lock(queueMutex_);
			if (queue_.size() >= kMaxQueuedCommands)
				return false;
			queue_.push_back(std::move(a_command));
			return true;
		}

		static void AddBurst(InstanceRecord& a_record, uint32_t a_count) noexcept
		{
			a_record.pendingBurstCount = a_count > UINT32_MAX - a_record.pendingBurstCount ? UINT32_MAX : a_record.pendingBurstCount + a_count;
		}

		static void Apply(InstanceRecord& a_record, const DynamicOverrides& a_overrides) noexcept
		{
			const auto has = [&](uint8_t a_field) { return (a_overrides.fields & a_field) != 0; };
			if (has(DynamicOverrides::kRate) && std::isfinite(a_overrides.rateScale))
				a_record.rateScale = std::clamp(a_overrides.rateScale, 0.0f, 1000.0f);
			if (has(DynamicOverrides::kTint))
				std::ranges::copy(a_overrides.colorTint, a_record.colorTint);
			if (has(DynamicOverrides::kEmissive))
				a_record.emissiveScale = a_overrides.emissiveScale;
			if (has(DynamicOverrides::kPosition) && std::ranges::all_of(a_overrides.worldPos, [](float a_value) { return std::isfinite(a_value); })) {
				std::ranges::copy(a_overrides.worldPos, a_record.worldPos);
				a_record.positionPinned = true;
			}
			if (has(DynamicOverrides::kActive))
				a_record.active = a_overrides.active;
		}

		void Run(const Command& a_command, const ArchetypeRegistry& a_registry, std::vector<PendingSlabClear>& a_outClears)
		{
			switch (a_command.kind) {
			case CommandKind::Init:
				Init(a_command, a_registry, a_outClears);
				break;
			case CommandKind::Overrides:
				if (auto* record = FindActive(a_command.token))
					Apply(*record, a_command.overrides);
				break;
			case CommandKind::Burst:
				if (auto* record = FindActive(a_command.token))
					AddBurst(*record, a_command.count);
				break;
			case CommandKind::BurstByTag:
				if (const auto found = tagIndex_.find(a_command.tag); found != tagIndex_.end())
					AddBurst(instances_[found->second], a_command.count);
				break;
			case CommandKind::Stop:
				if (auto* record = FindActive(a_command.token))
					StopRecord(*record, a_command.drain, a_outClears);
				break;
			case CommandKind::StopByOwner:
				if (const auto found = ownerIndex_.find(a_command.owner); found != ownerIndex_.end()) {
					const auto slots = std::move(found->second);
					ownerIndex_.erase(found);
					for (const uint32_t slot : slots)
						StopRecord(instances_[slot], a_command.drain, a_outClears);
				}
				break;
			case CommandKind::StopByTag:
				if (const auto found = tagIndex_.find(a_command.tag); found != tagIndex_.end())
					StopRecord(instances_[found->second], a_command.drain, a_outClears);
				break;
			}
		}

		InstanceRecord* FindActive(InstanceToken a_token) noexcept
		{
			const uint32_t slot = TokenSlot(a_token);
			if (a_token == kInvalidToken || slot >= instances_.size())
				return nullptr;
			auto& record = instances_[slot];
			return record.state != InstanceState::Free && record.token == a_token ? &record : nullptr;
		}

		void Init(const Command& a_command, const ArchetypeRegistry& a_registry, std::vector<PendingSlabClear>& a_outClears)
		{
			const uint32_t slot = TokenSlot(a_command.token);
			if (!tokens_.IsValid(a_command.token) || slot >= instances_.size())
				return;
			const auto& spawn = a_command.spawn;
			const auto* archetype = a_registry.Find(spawn.presetName);
			const auto replaced = spawn.hasTag ? tagIndex_.find(spawn.tagKey) : tagIndex_.end();
			SlabAllocation slab;
			bool reserved = archetype && slabs_.Allocate(archetype->requestedQuota, slab, spawn.allowLargeQuota) &&
			                subpools_.TryReserve(archetype->subpoolDemand);
			if (!reserved && archetype && replaced != tagIndex_.end()) {
				slabs_.Free(slab);
				StopRecord(instances_[replaced->second], false, a_outClears);
				reserved = slabs_.Allocate(archetype->requestedQuota, slab, spawn.allowLargeQuota) && subpools_.TryReserve(archetype->subpoolDemand);
			} else if (reserved && replaced != tagIndex_.end()) {
				StopRecord(instances_[replaced->second], false, a_outClears);
			}
			if (!reserved) {
				slabs_.Free(slab);
				tokens_.Retire(slot);
				return;
			}

			auto& record = instances_[slot];
			record = {
				.token = a_command.token,
				.state = archetype->needsAsyncAsset ? InstanceState::PendingAsset : InstanceState::Active,
				.archetypeIndex = a_registry.IndexOf(archetype),
				.hostKind = spawn.hostKind,
				.targetHandle = spawn.targetHandle,
				.nodeNameHash = spawn.nodeName.empty() ? 0 : HashTag(spawn.nodeName),
				.nodeName = spawn.nodeName,
				.effectKey = spawn.effectKey,
				.hasTag = spawn.hasTag,
				.tagKey = spawn.tagKey,
				.slab = slab,
				.subpool = archetype->subpoolDemand,
				.worldPos = { spawn.worldPos[0], spawn.worldPos[1], spawn.worldPos[2] },
				.ttlRemaining = spawn.durationSeconds,
				.lifeMax = archetype->lifeMax,
				.ribbonLifetime = archetype->ribbonLifetime,
			};
			live_.push_back(slot);
			if (record.hasTag)
				tagIndex_[record.tagKey] = slot;
			if (record.hostKind == HostKind::ActiveEffectTriple)
				ownerIndex_[record.effectKey].push_back(slot);
			a_outClears.push_back({ slab.slotBase, slab.quota, deadCountBase_ + slot });
		}

		void Unindex(const InstanceRecord& a_record, uint32_t a_slot)
		{
			if (a_record.hasTag) {
				if (const auto found = tagIndex_.find(a_record.tagKey); found != tagIndex_.end() && found->second == a_slot)
					tagIndex_.erase(found);
			}
			if (a_record.hostKind == HostKind::ActiveEffectTriple) {
				if (const auto found = ownerIndex_.find(a_record.effectKey); found != ownerIndex_.end()) {
					std::erase(found->second, a_slot);
					if (found->second.empty())
						ownerIndex_.erase(found);
				}
			}
		}

		void StopRecord(InstanceRecord& a_record, bool a_drain, std::vector<PendingSlabClear>& a_outClears)
		{
			if (a_record.state == InstanceState::Free)
				return;
			Unindex(a_record, TokenSlot(a_record.token));
			a_record.hasTag = false;
			if (!a_drain) {
				Reap(a_record, a_outClears);
				return;
			}
			if (a_record.state != InstanceState::Draining) {
				a_record.state = InstanceState::Draining;
				a_record.drainRemaining = std::max({ 0.0f, a_record.lifeMax, a_record.ribbonLifetime });
				a_record.active = false;
			}
		}

		void Reap(InstanceRecord& a_record, std::vector<PendingSlabClear>& a_outClears)
		{
			if (a_record.state == InstanceState::Free)
				return;
			const uint32_t slot = TokenSlot(a_record.token);
			Unindex(a_record, slot);
			if (a_record.slab.valid) {
				a_outClears.push_back({ a_record.slab.slotBase, a_record.slab.quota, deadCountBase_ + slot });
				slabs_.Free(a_record.slab);
			}
			subpools_.Release(a_record.subpool);
			a_record = {};
			if (const auto found = std::ranges::find(live_, slot); found != live_.end()) {
				*found = live_.back();
				live_.pop_back();
			}
			tokens_.Retire(slot);
		}

		uint32_t deadCountBase_ = 0;
		mutable std::shared_mutex archetypeMutex_;
		std::shared_ptr<const ArchetypeRegistry> archetypes_ = std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{});
		SlabAllocator slabs_;
		SubpoolArena subpools_;
		TokenTable tokens_;
		std::mutex queueMutex_;
		std::vector<Command> queue_;
		std::vector<Command> scratch_;
		std::vector<InstanceRecord> instances_;
		std::vector<uint32_t> live_;
		std::unordered_map<TagKey, uint32_t, KeyHash> tagIndex_;
		std::unordered_map<ActiveEffectKey, std::vector<uint32_t>, KeyHash> ownerIndex_;
		std::atomic<bool> pendingWipe_{ false };
	};
}
