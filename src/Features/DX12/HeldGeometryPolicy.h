#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DX12Native
{
	/** @brief One drawn shape's object, name, pose and size, kept exactly so a match is never a hash coincidence. */
	struct HeldGeometryKey
	{
		uintptr_t object = 0;
		uintptr_t name = 0;
		std::array<uint32_t, 13> pose{};  // Bit patterns of scale, translation and the 3x3 rotation.
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint8_t participation = 3;

		bool operator==(const HeldGeometryKey&) const noexcept = default;
	};

	/** @brief Builds the key of a drawn shape from values already in hand: no string, lock or lookup. */
	inline HeldGeometryKey MakeHeldGeometryKey(uintptr_t a_object, uintptr_t a_name, const std::array<float, 13>& a_pose, uint32_t a_vertexCount, uint32_t a_triangleCount, uint8_t participation = 3) noexcept
	{
		HeldGeometryKey key{ a_object, a_name, {}, a_vertexCount, a_triangleCount, participation };
		for (size_t i = 0; i < a_pose.size(); ++i)
			key.pose[i] = std::bit_cast<uint32_t>(a_pose[i]);
		return key;
	}

	/** @brief Spreads keys over the buckets; equality is always the exact key, so a hash collision costs a probe, never a wrong answer. */
	struct HeldGeometryKeyHash
	{
		size_t operator()(const HeldGeometryKey& a_key) const noexcept
		{
			uint64_t hash = 0xCBF29CE484222325ull;
			const auto add = [&hash](uint64_t a_word) noexcept {
				hash = (hash ^ a_word) * 0x9E3779B97F4A7C15ull;
				hash ^= hash >> 32;
			};
			add(a_key.object);
			add(a_key.name);
			for (const uint32_t word : a_key.pose)
				add(word);
			add((uint64_t(a_key.vertexCount) << 32) | a_key.triangleCount);
			add(a_key.participation);
			return static_cast<size_t>(hash);
		}
	};

	/** @brief What a recorded hold was true for: one capture's epoch, the grid center and tile size. A different scope answers nothing. */
	struct HeldGeometryScope
	{
		uint64_t epoch = 0;
		uint32_t scope = 0;
		int64_t x = 0;
		int64_t y = 0;
		uint32_t size = 0;

		bool operator==(const HeldGeometryScope&) const noexcept = default;
	};

	/** @brief Fixed-size set-associative record of shapes already held, owned by one thread so a lookup takes no lock. */
	class HeldGeometryCache
	{
	public:
		static constexpr size_t kSets = 4096;
		static constexpr size_t kWays = 4;

		[[nodiscard]] static size_t SetOf(const HeldGeometryKey& a_key) noexcept { return HeldGeometryKeyHash{}(a_key) & (kSets - 1); }

		/** @brief True when this exact key was remembered under this exact scope; any other scope empties the record first. */
		[[nodiscard]] bool Holds(const HeldGeometryKey& a_key, const HeldGeometryScope& a_scope)
		{
			if (a_scope != scope) {
				Adopt(a_scope);
				return false;
			}
			for (const auto& slot : sets[SetOf(a_key)].ways)
				if (slot.object && slot == a_key)
					return true;
			return false;
		}

		/** @brief Records a held shape; a full set gives up its oldest slot, so the record never grows and never empties at once. */
		void Remember(const HeldGeometryKey& a_key, const HeldGeometryScope& a_scope)
		{
			if (!a_key.object)
				return;
			if (a_scope != scope)
				Adopt(a_scope);
			auto& set = sets[SetOf(a_key)];
			for (const auto& slot : set.ways)
				if (slot.object && slot == a_key)
					return;
			size_t way = 0;
			while (way < kWays && set.ways[way].object)
				++way;
			if (way == kWays) {
				way = set.victim;
				set.victim = static_cast<uint8_t>((set.victim + 1) % kWays);
			}
			set.ways[way] = a_key;
		}

	private:
		struct Set
		{
			std::array<HeldGeometryKey, kWays> ways{};  // An empty slot has object 0.
			uint8_t victim = 0;
		};

		void Adopt(const HeldGeometryScope& a_scope)
		{
			scope = a_scope;
			sets.assign(kSets, Set{});
		}

		HeldGeometryScope scope;
		std::vector<Set> sets;
	};
}
