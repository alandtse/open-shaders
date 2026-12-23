#pragma once

#include "DX12Resources.h"
#include "GeometryEquivalencePolicy.h"

#include <memory>

namespace DX12
{
	/** @brief Reports whether two prepared shapes match by topology, transform and positions. */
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

	/** @brief Hashes a shape's index topology for prepared geometry lookup. */
	struct ShapeTopologyKey
	{
		/** @brief Hash function used for topology keys. */
		using Hash = MeshKeyHash;
		/** @brief Hashes a shape's index buffer. */
		Util::ContentHash::Hash128 operator()(const Shape& shape) const
		{
			return Util::ContentHash::HashBytes(shape.indices.data(), shape.indices.size() * sizeof(uint32_t));
		}
	};

	/** @brief Compares two prepared shapes for equivalence. */
	struct EquivalentShapes
	{
		/** @brief Reports whether two shapes are equivalent. */
		bool operator()(const Shape& a, const Shape& b) const { return EquivalentGeometry(a, b); }
	};

	/** @brief Indexes prepared shapes by topology for fast equivalence lookups. */
	class PreparedGeometryIndex : public PreparedShapeIndex<decltype(Grid::resident), ShapeTopologyKey, EquivalentShapes>
	{
	public:
		/** @brief Inherits the prepared shape index constructor. */
		using PreparedShapeIndex::PreparedShapeIndex;
	};

	/** @brief Reports whether the grid holds a prepared shape equivalent to the given shape. */
	[[nodiscard]] inline bool ContainsPreparedGeometry(const Grid& grid, const Shape& shape, std::weak_ptr<const Shape>* covering = nullptr)
	{
		if (grid.preparedGeometry) {
			if (const auto indexed = grid.preparedGeometry->Find(shape)) {
				if (covering)
					*covering = *indexed;
				return *indexed != nullptr;
			}
		}
		return CanonicalPreparedMatch(grid.resident, shape, EquivalentGeometry);
	}
}
