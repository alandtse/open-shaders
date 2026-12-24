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
	/** @brief Captured placement and mesh of an attached shape. */
	struct CapturedAttachedShape
	{
		uint64_t identity = 0;
		std::shared_ptr<const CapturedMeshSlice> mesh;
		std::array<float, 12> transform{};
		CasterSource casterSource;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
	};

	/** @brief Placement description for an unattached model reference. */
	struct UnattachedModelPlacement
	{
		uint32_t refFormID = 0;
		std::string nifPath;
		AffineTransform transform{};
		ReferencePlacement source;
	};

	/** @brief Whole-interior preparation batch shared with worker requests. */
	struct InteriorPreparationBatch
	{
		/** @brief One bounded shape and its stored byte size. */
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
	[[nodiscard]] ReferencePlacement ReadPlacement(const RE::TESObjectREFR& reference, RE::NiAVObject* geometry = nullptr);

	/** @brief Revalidates a captured source against the current reference and live switch path. */
	[[nodiscard]] bool PlacementCurrent(const ReferencePlacement& placement);

	/** @brief Value snapshot passed to the preparation executor. */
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

	/** @brief Weak cache of captured meshes keyed by buffer identity. */
	struct SceneCaptureMeshCache
	{
		/** @brief Cache key identifying a mesh buffer configuration. */
		using Key = std::tuple<uintptr_t, uint32_t, uint32_t, uint32_t, uint32_t>;
		/** @brief Cached mesh and the capture pass that last matched it against the engine buffers. */
		struct Entry
		{
			std::weak_ptr<const CapturedMeshSlice> mesh;
			uint64_t verifiedPass = 0;
		};
		std::map<Key, Entry> meshes;
		uint64_t pass = 0;
		bool verifyBytes = false;

		/** @brief Removes expired mesh cache entries. */
		void Prune()
		{
			std::erase_if(meshes, [](const auto& entry) { return entry.second.mesh.expired(); });
		}
	};

	/** @brief Resumable game-phase capture state without retained engine pointers. */
	struct SceneCaptureProgress
	{
		/** @brief Observed reference identity and eligibility. */
		struct Reference
		{
			uint32_t formID = 0;
			uintptr_t identity = 0;
			bool eligible = false;
			/** @brief Compares two captured references. */
			bool operator==(const Reference&) const = default;
		};
		/** @brief Observed exterior cell identity and roles. */
		struct ExteriorCell
		{
			uint32_t formID = 0;
			uintptr_t identity = 0, terrainIdentity = 0;
			bool core = false, persistent = false;
			/** @brief Compares two captured exterior cells. */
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

	/** @brief Result of one preparation subcell. */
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

	/** @brief Captures live references, terrain, lights and unattached model descriptors on the game thread. */
	[[nodiscard]] std::optional<ScenePrepRequest> CaptureScenePrepRequest(
		SubcellKey a_key, uint32_t a_size, const RE::TESObjectCELL* a_cell,
		const RE::TESWorldSpace* a_world, bool a_predictive, bool a_corner, bool a_consolidate, bool a_loading,
		SceneCaptureProgress* a_progress = nullptr, double a_sliceUs = 0.0, SceneCaptureMeshCache* a_sharedCache = nullptr);

	/** @brief Runs bounded, revision-aware subcell preparation on the shared native executor. */
	class ScenePrepWorker
	{
	public:
		/** @brief Creates a preparation worker with an idle state. */
		ScenePrepWorker();
		/** @brief Stops the worker and releases its state. */
		~ScenePrepWorker();

		/** @brief Disables copying a preparation worker. */
		ScenePrepWorker(const ScenePrepWorker&) = delete;
		/** @brief Disables assigning a preparation worker. */
		ScenePrepWorker& operator=(const ScenePrepWorker&) = delete;

		/** @brief Reports whether the worker can accept another request. */
		bool CanAccept() const;
		/** @brief Reports whether the worker has failed. */
		bool Failed() const;
		/** @brief Returns the worker's request capacity. */
		unsigned Capacity() const;
		/** @brief Submits one preparation request. */
		bool Enqueue(ScenePrepRequest a_request);
		/** @brief Takes one completed result if available. */
		std::optional<ScenePrepResult> Take();
		/** @brief Cancels all pending work. */
		void Cancel();
		/** @brief Cancels pending work for one subcell. */
		void Cancel(SubcellKey key);
		/** @brief Releases retained engine objects on the owning game thread. */
		void DrainRetiredObjects();

	private:
		struct State;
		struct Work;
		std::shared_ptr<State> state;
	};
}
