#pragma once

#include "DX12Resources.h"
#include "ScenePrepMath.h"

#include <ankerl/unordered_dense.h>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace DX12
{
	struct CapturedAttachedShape
	{
		uint64_t identity = 0;
		std::shared_ptr<const CapturedMeshSlice> mesh;
		std::array<float, 12> transform{};
		CasterSource casterSource;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
	};

	struct UnattachedModelPlacement
	{
		uint32_t refFormID = 0;
		std::string nifPath;
		AffineTransform transform{};
		ReferencePlacement source;
	};

	struct InteriorPreparationBatch
	{
		struct BoundedShape
		{
			std::shared_ptr<const Shape> shape;
			PreparationBounds bounds;
			uint64_t bytes = 0;
		};
		SubcellKey center;
		uint32_t size = 0;
		bool loading = false;
		int64_t expiresQpc = 0;
		std::vector<BoundedShape> shapes;
		std::vector<PreparedLight> lights;
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;
		uint32_t scopeRejections = 0;
	};

	/** @brief Engine-thread snapshot of a reference's current placement. */
	[[nodiscard]] ReferencePlacement ReadPlacement(const RE::TESObjectREFR& reference);

	struct ScenePrepRequest
	{
		SubcellKey key{};
		uint32_t size = kMinSubcellSize;
		bool worldspace = false;
		bool predictive = false;
		bool corner = false;
		bool consolidate = false;
		bool loading = false;
		bool enumerationComplete = false;
		bool hasUnattachedCells = false;
		bool lightCapacityExceeded = false;
		bool captureBudgetExceeded = false;
		bool spatialBoundsKnown = true;
		PreparationBounds spatialBounds;
		std::shared_ptr<const InteriorPreparationBatch> interiorBatch;
		uint32_t unlocalizedRejections = 0;
		double captureMs = 0.0;
		std::vector<CapturedAttachedShape> attachedShapes;
		std::vector<AlphaBakeInput> alphaShapes;
		std::vector<UnattachedModelPlacement> unattachedPlacements;
		std::vector<PreparedLight> lights;
		uint32_t nifSources = 0, missingShapes = 0;
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;
		uint32_t failedShapes = 0;
		uint32_t rejectedLights = 0;
	};

	struct SceneCaptureMeshCache
	{
		using Key = std::tuple<uintptr_t, uint32_t, uint32_t, uint32_t, uint32_t>;
		std::map<Key, std::weak_ptr<const CapturedMeshSlice>> meshes;
		bool verifyBytes = false;

		void Prune()
		{
			std::erase_if(meshes, [](const auto& entry) { return entry.second.expired(); });
		}
	};

	// Game-phase continuation; no retained engine pointers or iterators.
	struct SceneCaptureProgress
	{
		struct Reference
		{
			uint32_t formID = 0;
			uintptr_t identity = 0;
			bool eligible = false;
			bool operator==(const Reference&) const = default;
		};
		struct ExteriorCell
		{
			uint32_t formID = 0;
			uintptr_t identity = 0, terrainIdentity = 0;
			bool core = false, persistent = false;
			bool operator==(const ExteriorCell&) const = default;
		};
		ScenePrepRequest request;
		SceneCaptureMeshCache meshCache;
		ankerl::unordered_dense::set<uint32_t> visitedRefs;
		std::vector<Reference> references;
		std::vector<ExteriorCell> exteriorCells;
		std::vector<std::vector<Reference>> exteriorReferences;
		size_t next = 0, nextReference = 0;
		bool initialized = false, sliced = false, cellEnumerated = false;
	};

	struct ScenePrepResult
	{
		TilePublication publication;
		std::string failure;
		bool predictive = false;
		bool corner = false;
		bool consolidationAttempt = false;
		bool reusedInterior = false;
		std::shared_ptr<const InteriorPreparationBatch> interiorBatch;
		double preparationMs = 0.0;
		double captureMs = 0.0;
	};

	// Captures live references, terrain, lights, and unattached model descriptors on the game thread.
	[[nodiscard]] std::optional<ScenePrepRequest> CaptureScenePrepRequest(
		SubcellKey a_key, uint32_t a_size, const RE::TESObjectCELL* a_cell,
		const RE::TESWorldSpace* a_world, bool a_predictive, bool a_corner, bool a_consolidate, bool a_loading,
		SceneCaptureProgress* a_progress = nullptr, double a_sliceUs = 0.0, SceneCaptureMeshCache* a_sharedCache = nullptr);

	// Bounded, revision-aware subcell preparation on the shared native executor.
	class ScenePrepWorker
	{
	public:
		ScenePrepWorker();
		~ScenePrepWorker();

		ScenePrepWorker(const ScenePrepWorker&) = delete;
		ScenePrepWorker& operator=(const ScenePrepWorker&) = delete;

		bool CanAccept() const;
		bool Failed() const;
		unsigned Capacity() const;
		bool Enqueue(ScenePrepRequest a_request);
		std::optional<ScenePrepResult> Take();
		void Cancel();
		void Cancel(SubcellKey key);
		// Releases retained engine NiObjects only on the owning game thread.
		void DrainRetiredObjects();

	private:
		struct State;
		struct Work;
		std::shared_ptr<State> state;
	};
}
