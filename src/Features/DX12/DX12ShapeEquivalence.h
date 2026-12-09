#pragma once

#include "DX12Resources.h"

#include <cmath>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace DX12
{
	[[nodiscard]] inline bool EquivalentGeometry(const Shape& a, const Shape& b)
	{
		if (a.primaryReceiver != b.primaryReceiver || a.shadowCaster != b.shadowCaster ||
			a.positions.size() != b.positions.size() || a.indices.size() != b.indices.size())
			return false;
		constexpr float kTolerance = 0.01f;
		for (size_t i = 0; i < a.transform.size(); ++i)
			if (std::abs(a.transform[i] - b.transform[i]) > kTolerance)
				return false;
		if (a.indices != b.indices)
			return false;
		for (size_t i = 0; i < a.positions.size(); ++i) {
			const auto& x = a.positions[i];
			const auto& y = b.positions[i];
			if (std::abs(x.x - y.x) > kTolerance ||
				std::abs(x.y - y.y) > kTolerance ||
				std::abs(x.z - y.z) > kTolerance)
				return false;
		}
		return true;
	}

	// Immutable residency lookup; topology is exact, but transform and vertex equivalence retain their tolerance.
	class PreparedGeometryIndex
	{
		using Tiles = decltype(Grid::resident);
		struct Entry
		{
			const Shape* shape;
			bool firstIdentity;
		};
		using Entries = std::unordered_multimap<Util::ContentHash::Hash128, Entry, MeshKeyHash>;
		Tiles tiles;
		mutable std::once_flag initialized;
		mutable Entries entries;

		static Util::ContentHash::Hash128 TopologyKey(const Shape& shape)
		{
			return Util::ContentHash::HashBytes(shape.indices.data(), shape.indices.size() * sizeof(uint32_t));
		}

	public:
		explicit PreparedGeometryIndex(const Tiles& resident) : tiles(resident) {}

		// nullopt permits the original scan on allocation failure, without changing coverage.
		std::optional<bool> Contains(const Shape& shape, bool uniqueOnly = false) const noexcept
		{
			try {
				std::call_once(initialized, [this] {
					Entries built;
					std::unordered_set<uint64_t> seen;
					for (const auto& tile : tiles) {
						if (!tile)
							continue;
						for (const auto& prepared : tile->shapes) {
							if (!prepared)
								continue;
							const bool first = !prepared->identity || seen.insert(prepared->identity).second;
							built.emplace(TopologyKey(*prepared), Entry{ prepared.get(), first });
						}
					}
					entries = std::move(built);
				});
				const auto [first, last] = entries.equal_range(TopologyKey(shape));
				for (auto it = first; it != last; ++it)
					if ((!uniqueOnly || it->second.firstIdentity) && EquivalentGeometry(*it->second.shape, shape))
						return true;
				return false;
			} catch (...) {
				return std::nullopt;
			}
		}
	};

}
