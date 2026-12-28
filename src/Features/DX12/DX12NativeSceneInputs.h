#pragma once

#include "DX12Resources.h"

#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace DX12Native
{
	/** @brief Scene inputs retained independently of later BLAS and TLAS lifetimes. */
	struct SceneInputs
	{
		std::shared_ptr<const DX12::Grid> residency;
		std::vector<std::shared_ptr<const DX12::Shape>> geometry;
		std::unordered_multimap<uintptr_t, size_t> casterSources;
		uint64_t geometryRevision = 0;
		size_t preparedShapes = 0, observedShapes = 0, duplicateShapes = 0;
		size_t preparedInstanceCount = 0, illuminationOnly = 0, illuminationCutouts = 0, translucent = 0;
		size_t extraPlacements = 0, movingVegetation = 0, pendingInstances = 0;
		uint64_t triangles = 0;

		/** @brief The original RT Shadows set precedes all supplemental placements. */
		[[nodiscard]] auto ShadowShapes() const { return std::span(geometry).first(InstanceCount() - illuminationOnly); }

		/** @brief Includes the additional transforms sharing each vegetation mesh. */
		[[nodiscard]] size_t InstanceCount() const { return geometry.size() + extraPlacements; }
	};

	/** @brief Collects geometry from the active neighborhood and runtime rigid supplements. */
	std::shared_ptr<const SceneInputs> CollectSceneInputs(std::shared_ptr<const DX12::Grid> a_grid);
}
