#pragma once

#include "DX12Resources.h"
#include "GeometryEquivalencePolicy.h"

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
		for (size_t i = 0; i < a.transform.size(); ++i)
			if (!EquivalentGeometryComponent(a.transform[i], b.transform[i]))
				return false;
		if (a.indices != b.indices)
			return false;
		for (size_t i = 0; i < a.positions.size(); ++i) {
			const auto& x = a.positions[i];
			const auto& y = b.positions[i];
			if (!EquivalentGeometryComponent(x.x, y.x) ||
				!EquivalentGeometryComponent(x.y, y.y) || !EquivalentGeometryComponent(x.z, y.z))
				return false;
		}
		return true;
	}

	// Immutable residency lookup; topology is exact, but transform and vertex equivalence retain their tolerance.
	class PreparedGeometryIndex
	{
		using Tiles = decltype(Grid::resident);
		using Entries = std::unordered_multimap<Util::ContentHash::Hash128, const Shape*, MeshKeyHash>;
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
		std::optional<bool> Contains(const Shape& shape) const noexcept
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
							if (!prepared->identity || seen.insert(prepared->identity).second)
								built.emplace(TopologyKey(*prepared), prepared.get());
						}
					}
					entries = std::move(built);
				});
				const auto [first, last] = entries.equal_range(TopologyKey(shape));
				for (auto it = first; it != last; ++it)
					if (EquivalentGeometry(*it->second, shape))
						return true;
				return false;
			} catch (...) {
				return std::nullopt;
			}
		}
	};

	[[nodiscard]] inline bool ContainsPreparedGeometry(const Grid& grid, const Shape& shape)
	{
		if (grid.preparedGeometry) {
			if (const auto indexed = grid.preparedGeometry->Contains(shape))
				return *indexed;
		}
		return CanonicalPreparedMatch(grid.resident, shape, EquivalentGeometry);
	}
}
