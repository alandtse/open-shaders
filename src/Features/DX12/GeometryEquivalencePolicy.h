#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace DX12
{
	/** @brief Reports whether two geometry components are finite and within tolerance. */
	inline bool EquivalentGeometryComponent(float a, float b)
	{
		return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 0.01f;
	}

	/** @brief Reports whether two tile arrays hold the same prepared shapes. */
	template <class Tiles>
	bool SamePreparedShapes(const Tiles& a, const Tiles& b)
	{
		for (std::size_t i = 0; i < a.size(); ++i) {
			if (a[i] == b[i])
				continue;
			if (!a[i] || !b[i]) {
				if ((a[i] && !a[i]->shapes.empty()) || (b[i] && !b[i]->shapes.empty()))
					return false;
			} else if (a[i]->shapes != b[i]->shapes) {
				return false;
			}
		}
		return true;
	}

	/** @brief Reports whether a shape matches the first canonical prepared shape in residency order. */
	template <class Tiles, class Shape, class Equivalent>
	bool CanonicalPreparedMatch(const Tiles& tiles, const Shape& shape, Equivalent equivalent)
	{
		for (std::size_t t = 0; t < tiles.size(); ++t) {
			if (!tiles[t])
				continue;
			const auto& shapes = tiles[t]->shapes;
			for (std::size_t s = 0; s < shapes.size(); ++s) {
				const auto& candidate = shapes[s];
				if (!candidate || !equivalent(*candidate, shape))
					continue;
				if (!candidate->identity)
					return true;
				bool first = true;
				for (std::size_t prior = 0; first && prior <= t; ++prior) {
					if (!tiles[prior])
						continue;
					const auto& earlier = tiles[prior]->shapes;
					const std::size_t end = prior == t ? s : earlier.size();
					for (std::size_t i = 0; i < end; ++i) {
						if (earlier[i] && earlier[i]->identity == candidate->identity) {
							first = false;
							break;
						}
					}
				}
				if (first)
					return true;
			}
		}
		return false;
	}

	/** @brief Indexes prepared shapes by topology key for equivalence lookups. */
	template <class Tiles, class TopologyKey, class Equivalent>
	class PreparedShapeIndex
	{
		using Pointer = typename std::remove_cvref_t<decltype(std::declval<const Tiles&>()[0]->shapes)>::value_type;
		using Shape = typename Pointer::element_type;
		using Key = std::remove_cvref_t<std::invoke_result_t<TopologyKey, const Shape&>>;
		// Each entry points at a shape pointer inside the tiles held here.
		using Entries = std::unordered_multimap<Key, const Pointer*, typename TopologyKey::Hash>;
		Tiles tiles;
		mutable std::once_flag initialized;
		mutable Entries entries;
		mutable std::unordered_set<const Shape*> canonical;

		void Build() const
		{
			std::call_once(initialized, [this] {
				Entries built;
				std::unordered_set<const Shape*> shapes;
				std::unordered_set<uint64_t> seen;
				for (const auto& tile : tiles) {
					if (!tile)
						continue;
					for (const auto& prepared : tile->shapes) {
						if (!prepared)
							continue;
						if (!prepared->identity || seen.insert(prepared->identity).second) {
							built.emplace(TopologyKey{}(*prepared), &prepared);
							shapes.insert(prepared.get());
						}
					}
				}
				entries = std::move(built);
				canonical = std::move(shapes);
			});
		}

	public:
		/** @brief Creates an index over the given resident tiles. */
		explicit PreparedShapeIndex(const Tiles& resident) : tiles(resident) {}

		/** @brief Returns the prepared shape covering the given shape, or nullopt on allocation failure. */
		std::optional<Pointer> Find(const Shape& shape) const noexcept
		{
			try {
				Build();
				const auto [first, last] = entries.equal_range(TopologyKey{}(shape));
				for (auto it = first; it != last; ++it)
					if (Equivalent{}(**it->second, shape))
						return *it->second;
				return Pointer{};
			} catch (...) {
				return std::nullopt;
			}
		}

		/** @brief Reports whether a prepared shape from an earlier grid still stands in this grid. */
		bool Holds(const Shape* prepared) const noexcept
		{
			try {
				Build();
				return canonical.contains(prepared);
			} catch (...) {
				return false;
			}
		}
	};
}
