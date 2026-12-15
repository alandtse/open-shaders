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
	inline bool EquivalentGeometryComponent(float a, float b)
	{
		return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 0.01f;
	}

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

	// Allocation-free fallback preserves the first nonzero identity in residency order.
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

	// Immutable residency lookup; topology is exact, equivalence keeps its tolerance. TopologyKey maps a shape to its key and names
	// that key's Hash.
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
		explicit PreparedShapeIndex(const Tiles& resident) : tiles(resident) {}

		// The prepared shape that covers this one, null when none does; nullopt permits the original scan on allocation failure,
		// without changing coverage.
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

		// Whether a shape Find returned for an earlier grid still stands in this one.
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
