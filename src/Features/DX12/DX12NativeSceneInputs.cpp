#include "DX12NativeSceneInputs.h"
#include "DX12ShapeEquivalence.h"
#include "IlluminationCapture.h"

#include <span>
#include <unordered_set>
#include <utility>

namespace DX12Native
{
	std::shared_ptr<const SceneInputs> CollectSceneInputs(std::shared_ptr<const DX12::Grid> a_grid)
	{
		auto inputs = std::make_shared<SceneInputs>();
		inputs->residency = std::move(a_grid);
		if (!inputs->residency)
			return inputs;

		const auto& grid = *inputs->residency;
		inputs->geometryRevision = grid.geometryRevision;

		std::unordered_set<uint64_t> seenShapes;
		std::unordered_set<uintptr_t> represented;
		std::vector<std::shared_ptr<const DX12::Shape>> supplemental;
		const auto secondaryOnly = [](const DX12::Shape& shape) {
			return !shape.primaryReceiver && !shape.shadowCaster && shape.illumination;
		};
		const auto appendShape = [&](const std::shared_ptr<const DX12::Shape>& shape) {
			if (!shape)
				return;
			if (shape->identity && !seenShapes.insert(shape->identity).second) {
				++inputs->duplicateShapes;
				return;
			}
			size_t placements = 1;
			if (secondaryOnly(*shape)) {
				placements += shape->illumination->extraPlacements.size();
				inputs->extraPlacements += placements - 1;
				inputs->illuminationOnly += placements;
				if (shape->illumination->HasTranslucent())
					inputs->translucent += placements;
			}
			if (!shape->alphaBaked && shape->illumination && shape->illumination->HasCutout())
				inputs->illuminationCutouts += placements;
			if (shape->illumination && shape->illumination->motion)
				inputs->movingVegetation += placements;
			if (shape->illumination && shape->casterSource.geometry)
				represented.insert(shape->casterSource.geometry);
			if ((shape->primaryReceiver || shape->shadowCaster || shape->illumination) && shape->casterSource.Valid())
				inputs->casterSources.emplace(shape->casterSource.geometry, inputs->geometry.size());
			inputs->triangles += placements * (shape->indices.size() / 3);
			inputs->geometry.push_back(shape);
		};
		for (const auto& tile : grid.resident) {
			if (!tile)
				continue;
			for (const auto& shape : tile->shapes) {
				if (!shape)
					continue;
				++inputs->preparedShapes;
				if (secondaryOnly(*shape))
					supplemental.push_back(shape);
				else
					appendShape(shape);
			}
		}
		inputs->preparedInstanceCount = inputs->geometry.size();
		const auto preparedSupplements = supplemental.size();
		for (const auto& observed : grid.runtimeShapes) {
			if (!observed.shape)
				continue;
			++inputs->observedShapes;
			// A prepared alpha-baked mesh owns the live source even though its tessellated
			// indices no longer match the original cutout seen by the runtime observer.
			const auto& shape = *observed.shape;
			if ((secondaryOnly(shape) && represented.contains(shape.casterSource.geometry)) ||
				DX12::ContainsPreparedGeometry(grid, shape)) {
				++inputs->duplicateShapes;
				continue;
			}
			if (secondaryOnly(shape))
				supplemental.push_back(observed.shape);
			else
				appendShape(observed.shape);
		}
		// A trunk can also be present as an ordinary shadow receiver. Preserve that
		// observation and skip its duplicate. Generated instances have no source object.
		const auto appendSupplement = [&](const auto& shape) {
			if (shape && shape->casterSource.geometry && represented.contains(shape->casterSource.geometry)) {
				++inputs->duplicateShapes;
				return;
			}
			appendShape(shape);
		};
		// Keep every shadow instance in its original order, then prefer live observations among supplements.
		const auto extras = std::span(supplemental);
		for (const auto& shape : extras.subspan(preparedSupplements))
			appendSupplement(shape);
		for (const auto& shape : extras.first(preparedSupplements))
			appendSupplement(shape);
		for (const auto& shape : grid.illuminationWorld)
			appendSupplement(shape);

		return inputs;
	}
}
