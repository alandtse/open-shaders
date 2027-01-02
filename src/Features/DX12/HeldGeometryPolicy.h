#pragma once

#include "Utils/Hash.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DX12Native
{
	/** @brief Identity, pose and size of one drawn shape held by the capture cache. */
	struct HeldGeometryKey
	{
		uintptr_t object = 0;
		uintptr_t name = 0;
		std::array<uint32_t, 13> pose{};  // Bit patterns of scale, translation and the 3x3 rotation.
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint8_t participation = 3;
		std::array<uintptr_t, 4> sourceIdentities{};
		uint32_t stride = 0;

		/** @brief Compares two held geometry keys. */
		bool operator==(const HeldGeometryKey&) const noexcept = default;
	};

	/** @brief Builds a held geometry key from values already available at the call site. */
	inline HeldGeometryKey MakeHeldGeometryKey(uintptr_t a_object, uintptr_t a_name, const std::array<float, 13>& a_pose, uint32_t a_vertexCount, uint32_t a_triangleCount, uint8_t participation = 3,
		std::array<uintptr_t, 4> sourceIdentities = {}, uint32_t stride = 0) noexcept
	{
		HeldGeometryKey key{ a_object, a_name, {}, a_vertexCount, a_triangleCount, participation, sourceIdentities, stride };
		for (size_t i = 0; i < a_pose.size(); ++i)
			key.pose[i] = std::bit_cast<uint32_t>(a_pose[i]);
		return key;
	}

	/** @brief Capture epoch and grid scope that qualifies held keys. */
	struct HeldGeometryScope
	{
		uint64_t epoch = 0;
		uint32_t scope = 0;
		int64_t x = 0;
		int64_t y = 0;
		uint32_t size = 0;
		bool wholeCell = false;

		/** @brief Compares two held geometry scopes. */
		bool operator==(const HeldGeometryScope&) const noexcept = default;
	};

	/** @brief Remembers which geometry one thread has already observed in a frame; a collision only repeats an observation. */
	class FrameGeometryFilter
	{
	public:
		/** @brief Number of remembered geometries, a power of two. */
		static constexpr size_t kSlots = 8192;

		/** @brief Returns the slot for a geometry address. */
		[[nodiscard]] static size_t SlotOf(uintptr_t a_geometry) noexcept
		{
			constexpr uint32_t kAlignmentBits = 4, kFoldBits = 17;
			return ((a_geometry >> kAlignmentBits) ^ (a_geometry >> kFoldBits)) & (kSlots - 1);
		}

		/** @brief Returns true the first time a geometry is seen in a frame. */
		[[nodiscard]] bool FirstInFrame(uintptr_t a_geometry, uint32_t a_frame)
		{
			if (slots.empty())
				slots.resize(kSlots);
			auto& slot = slots[SlotOf(a_geometry)];
			if (slot.geometry == a_geometry && slot.frame == a_frame)
				return false;
			slot = { a_geometry, a_frame };
			return true;
		}

	private:
		struct Slot
		{
			uintptr_t geometry = 0;
			uint32_t frame = 0;
		};
		std::vector<Slot> slots;
	};

	/** @brief Thread-local bounded cache of held geometry keys. */
	class HeldGeometryCache
	{
	public:
		/** @brief Number of cache sets. */
		static constexpr size_t kSets = 4096;
		/** @brief Ways per cache set. */
		static constexpr size_t kWays = 4;

		/** @brief Returns the cache set for a key. */
		[[nodiscard]] static size_t SetOf(const HeldGeometryKey& a_key) noexcept
		{
			uint64_t hash = Util::kFnv1a64Basis;
			Util::AppendFnv1a64LittleEndian(hash, a_key.object);
			return static_cast<size_t>(hash) & (kSets - 1);
		}

		/** @brief Reports whether a key is held under the scope and optional prepared revision. */
		[[nodiscard]] bool Holds(const HeldGeometryKey& a_key, const HeldGeometryScope& a_scope, uint64_t preparedRevision = 0)
		{
			if (sets.empty() || a_scope != scope) {
				Adopt(a_scope);
				return false;
			}
			const auto& set = sets[SetOf(a_key)];
			if (set.generation != generation)
				return false;
			for (size_t way = 0; way < kWays; ++way)
				if (a_key.object && set.objects[way] == a_key.object) {
					const auto& slot = set.ways[way];
					if (slot.key == a_key && (!slot.preparedRevision || slot.preparedRevision == preparedRevision))
						return true;
				}
			return false;
		}

		/** @brief Records a held key, replacing a slot when its set is full. */
		void Remember(const HeldGeometryKey& a_key, const HeldGeometryScope& a_scope, uint64_t preparedRevision = 0)
		{
			if (!a_key.object)
				return;
			if (sets.empty() || a_scope != scope)
				Adopt(a_scope);
			auto& set = sets[SetOf(a_key)];
			if (set.generation != generation) {
				set = {};
				set.generation = generation;
			}
			for (auto& slot : set.ways)
				if (slot.key.object && slot.key == a_key) {
					slot.preparedRevision = preparedRevision;
					return;
				}
			size_t way = 0;
			while (way < kWays && set.ways[way].key.object)
				++way;
			if (way == kWays) {
				way = set.victim;
				set.victim = static_cast<uint8_t>((set.victim + 1) % kWays);
			}
			set.objects[way] = a_key.object;
			set.ways[way] = { a_key, preparedRevision };
		}

	private:
		struct Entry
		{
			HeldGeometryKey key;
			uint64_t preparedRevision = 0;
		};
		/** @brief One set; the objects of its ways stand together, so a lookup reads only the way that matches. */
		struct Set
		{
			std::array<uintptr_t, kWays> objects{};
			uint64_t generation = 0;
			uint8_t victim = 0;
			std::array<Entry, kWays> ways{};
		};

		void Adopt(const HeldGeometryScope& a_scope)
		{
			if (sets.empty())
				sets.resize(kSets);
			scope = a_scope;
			if (++generation == 0) {
				sets.assign(kSets, Set{});
				generation = 1;
			}
		}

		HeldGeometryScope scope;
		uint64_t generation = 0;
		std::vector<Set> sets;
	};
}
