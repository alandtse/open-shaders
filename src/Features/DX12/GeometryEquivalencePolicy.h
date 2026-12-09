#pragma once

#include <cmath>
#include <cstddef>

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
}
