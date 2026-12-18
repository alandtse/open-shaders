#pragma once

#include "AlphaBakeData.h"
#include "DX12MeshKey.h"
#include "Feature.h"
#include "NativeCasterSource.h"
#include "RE/B/BSTEvent.h"
#include "RE/P/PositionPlayerEvent.h"
#include "RE/T/TESFormDeleteEvent.h"
#include "RE/T/TESObjectLoadedEvent.h"
#include "ReferencePlacement.h"
#include "ScenePrepMath.h"
#include "SpatialGrid.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace DX12
{
	/** @brief Shared upper bound for prepared light records and the native shadow consumer. */
	inline constexpr uint32_t kMaxPreparedLights = 2048;

	class ScenePrepWorker;
	class TaskScheduler;
	class AlphaBakeCache;
	struct AlphaBakeJob;
	struct InteriorPreparationBatch;
	struct SceneCaptureProgress;
	struct SceneCaptureMeshCache;
	class PreparedGeometryIndex;
	/** @brief Immutable light record discovered alongside preparation geometry. */
	struct PreparedLight
	{
		uint32_t referenceID = 0, flags = 0;
		float3 position{}, color{};
		float radius = 0.0f, fade = 1.0f, emitterRadius = 0.0f, falloffExponent = 1.0f;
		uint64_t runtimeIdentity = 0;  // Supplemental Full RT emitter identity.
		uint32_t unifiedCount = 1;
		bool nativeShadowEligible = true;
		float4 nativeSpot{};
	};

	/** @brief Prepared triangle geometry without textures or materials. */
	struct Shape
	{
		uint64_t identity = 0;
		uint64_t runtimeObjectKey = 0;  // Stable across transform changes; zero for preparation shapes.
		CasterSource casterSource;
		std::vector<float3> positions;
		std::vector<uint32_t> indices;
		Util::ContentHash::Hash128 mesh;  // MeshKey of positions and indices.
		std::array<float, 12> transform{};
		bool alphaBaked = false;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
	};

	/** @brief Preparation state and contents of one runtime subcell. */
	struct Tile
	{
		/** @brief Lifecycle state of a tile. */
		enum class State : uint8_t
		{
			Requested,
			Preparing,
			Ready,         // Geometry prepared and authoritative coverage verified.
			ReadyPartial,  // Valid geometry/lights, but shadow-offload coverage not certified.
			Empty,
			EmptyPartial,  // Enumeration finished, but some caster bounds or geometry are unresolved.
			RetryWaiting,
			Incomplete,
			Deferred
		};
		SubcellKey key;
		std::vector<std::shared_ptr<const Shape>> shapes;
		std::vector<PreparedLight> lights;
		uint64_t bytes = 0;
		uint8_t preparationAttempts = 0;
		int64_t retryAfterQpc = 0;
		State state = State::Requested;
		bool preparationValidated = false;
		bool enumerationComplete = false;
		uint32_t eligibleShapes = 0, failedShapes = 0, rejectedLights = 0;
		uint32_t unlocalizedRejections = 0;
		bool hasUnattachedCells = false;
		std::string failureReason;                                       // Last bounded preparation failure, retained for Dev and tile hover.
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;  // Bounded structured preparation rejection diagnoses.
		uint32_t nifSources = 0, missingShapes = 0;
		bool memoryDeferred = false;
		std::shared_ptr<const std::vector<AlphaBakeInput>> alphaInputs;
		size_t alphaCursor = 0;
		AlphaBakeStats alphaStats;
	};

	/** @brief Preparation output with explicit enumeration coverage. */
	struct TilePublication
	{
		SubcellKey key;
		std::vector<std::shared_ptr<const Shape>> shapes;  // Fully validated and frozen on the preparation worker.
		std::vector<PreparedLight> lights;
		uint64_t geometryBytes = 0;
		bool validated = false;
		uint32_t eligibleShapes = 0;
		uint32_t failedShapes = 0;
		uint32_t unlocalizedRejections = 0;
		uint32_t rejectedLights = 0;  // Invalid light records are skipped without losing valid geometry.
		bool enumerationComplete = false;
		bool wholeCell = false;
		bool spatialBoundsComplete = false;
		bool hasUnattachedCells = false;
		std::string failureReason;
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;
		uint32_t nifSources = 0, missingShapes = 0;
		bool memoryDeferred = false;
		std::shared_ptr<const std::vector<AlphaBakeInput>> alphaInputs;
	};

	/** @brief Renderer-observed static geometry that does not prove full shadow coverage. */
	struct RuntimeShape
	{
		SubcellKey tile;
		std::shared_ptr<const Shape> shape;
		uint64_t bytes = 0;
		PreparationBounds bounds;
	};

	/** @brief Immutable view of the active and predictive runtime cells. */
	struct Grid
	{
		uint64_t geometryRevision = 0, preparedGeometryRevision = 0;
		uint32_t size = kSubcellSizes.front();
		bool wholeCell = false;
		std::array<SubcellKey, kGridCapacity> requested{};  // Active 3x3, available to future native consumers.
		std::array<std::shared_ptr<const Tile>, kGridCapacity> resident{};
		std::array<SubcellKey, kPredictiveCapacity> predictive{};  // Preparation-only outer 5x5 ring.
		std::array<std::shared_ptr<const Tile>, kPredictiveCapacity> predictiveResident{};
		// Bounded, transient observations from existing engine render passes. No persistent cache, materials, or raster-shadow coverage authority.
		std::vector<RuntimeShape> runtimeShapes;
		uint64_t runtimeBytes = 0;
		std::shared_ptr<const PreparedGeometryIndex> preparedGeometry;
	};

	/** @brief Reports whether a drawn shape's world bound can fall in any requested tile. */
	[[nodiscard]] bool MayTakeRuntimeShape(const Grid& grid, const RE::NiBound& worldBound);

	/** @brief Outcome of publishing an observed runtime shape. */
	enum class RuntimeShapePublication : uint8_t
	{
		Refused,
		OutsideTiles,  // Valid, but under no requested tile: the same answer until the tiles change.
		Published
	};

	/** @brief Timing counters for one preparation category. */
	struct PreparationTiming
	{
		uint64_t completed = 0;  // Accepted, completed preparation publications.
		double lastMs = 0.0, totalMs = 0.0, worstMs = 0.0;
		/** @brief Returns the mean preparation time in milliseconds. */
		double AverageMs() const { return completed ? totalMs / double(completed) : 0.0; }
	};

	/** @brief Generation timings for active, predictive and other preparation categories. */
	struct PreparationStats
	{
		PreparationTiming active, predictive, corners, capture, publication;
		uint64_t reusedInterior = 0;
	};

	/** @brief Owns resident and predictive tiles and publishes immutable grid snapshots. */
	class ResourceGrid
	{
	public:
		/** @brief Recenters the live grid and retires unneeded tiles without saving geometry. */
		void Advance(uint32_t scope, uint32_t size, double x, double y);
		/** @brief Admits one unprepared tile while other independent tiles are in flight. */
		std::optional<SubcellKey> NextRequest(bool wholeInterior = false, bool allowPredictive = true);
		/** @brief Publishes one fully enumerated preparation subcell or marks it incomplete. */
		bool Publish(TilePublication publication);
		/** @brief Publishes the shapes produced by one alpha-bake job. */
		bool PublishAlphaBake(const AlphaBakeJob& job);
		/** @brief Refreshes tiles that contain unattached model placements. */
		void RefreshUnattachedTiles();
		/** @brief Merges only compatible immutable prepared tiles, never runtime observations. */
		void MergePrepared(const Grid& source);
		/** @brief Accepts an observed static shape within the active grid without caching it on disk. */
		RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const Shape> shape, uint32_t expectedScope = 0);
		/** @brief Releases every in-memory tile at scene transition. */
		void Clear();
		/** @brief Retires cached tiles from DRAM according to the caller's transition policy. */
		void FlushRetiredCache();  // DRAM only; caller decides transition policy.
		/** @brief Releases speculative geometry retained outside the active grid. */
		void ReleaseSpeculativeGeometry();
		/** @brief Cancels a superseded predictive request and lets active work preempt it. */
		void CancelPending(std::optional<SubcellKey> key = std::nullopt);
		/** @brief Retires runtime observations at loading boundaries while retaining prepared geometry. */
		void DiscardRuntimeShapes();
		bool RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision = 0);
		/** @brief Drops prepared shapes captured from these placements. */
		void EvictPrepared(std::span<const ReferencePlacement> stale);
		/** @brief Retains an immutable render-consumer snapshot. */
		std::shared_ptr<const Grid> Snapshot() const { return snapshot.load(std::memory_order_acquire); }

	private:
		std::mutex mutex;
		std::atomic<std::shared_ptr<const Grid>> snapshot{ std::make_shared<const Grid>() };
		void PublishSnapshot(std::shared_ptr<Grid> next);
		std::vector<SubcellKey> pending;
		std::deque<std::shared_ptr<const Tile>> recentTiles;
		double previousX = 0, previousY = 0, movementX = 0, movementY = 0;
		uint32_t previousScope = 0, previousSize = 0;
	};
}

/** @brief Prepares and holds memory-resident scene geometry and lights. */
struct DX12Resources final : private RE::BSTEventSink<RE::PositionPlayerEvent>, private RE::BSTEventSink<RE::TESObjectLoadedEvent>, private RE::BSTEventSink<RE::TESFormDeleteEvent>
{
	/** @brief Creates the resources feature state. */
	DX12Resources();
	/** @brief Destroys the resources feature state. */
	~DX12Resources();
	/** @brief User settings for scene preparation. */
	struct Settings
	{
		uint32_t SubcellSize = DX12::kSubcellSizes.front();
		bool ConsolidateInterior = true;
	};

	/** @brief Draws the feature settings. */
	void DrawSettings();
	/** @brief Draws read-only preparation publication and residency status. */
	void DrawResourceStatus();
	/** @brief Draws developer-only preparation and acceleration diagnostics. */
	void DrawDevResourceStatus();
	/** @brief Loads resources settings. */
	void LoadSettings(json& input);
	/** @brief Saves resources settings. */
	static void SaveSettings(json& output, const DX12Resources* instance);
	/** @brief Pumps scene preparation before shadow maps. */
	void PreShadowMaps();
	/** @brief Resets scene preparation state. */
	void Reset();
	/** @brief Initializes data after the game loads. */
	void DataLoaded();
	/** @brief Tracks loading menu transitions. */
	void OnLoadingMenuEvent(bool opening);
	/** @brief Resets preparation state at a scene transition. */
	void OnSceneTransitionReset(bool opening);
	/** @brief Releases preparation state when native DX12 stops. */
	void OnRuntimeDisabled();
	/** @brief Returns current geometry residency without traversing engine objects. */
	std::shared_ptr<const DX12::Grid> GetGrid() const { return grid ? grid->Snapshot() : nullptr; }
	/** @brief Accepts a bounded renderer observation for native geometry. */
	DX12::RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const DX12::Shape> shape, uint32_t expectedScope = 0)
	{
		return runtimePublicationEnabled.load(std::memory_order_acquire) && grid ?
		           grid->PublishRuntimeShape(std::move(shape), expectedScope) :
		           DX12::RuntimeShapePublication::Refused;
	}
	/** @brief Removes an observed runtime shape from the active grid. */
	bool RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision = 0)
	{
		return grid && grid->RemoveRuntimeShape(object, scope, expectedPreparedRevision);
	}
	/** @brief Reports whether scene preparation is active. */
	bool IsActive() const;
	/** @brief Reports whether the main-thread loading menu notification is active. */
	bool IsLoading() const { return loadingActive.load(std::memory_order_acquire); }
	/** @brief Collects an immutable grid's ordered light selection without engine access. */
	static std::vector<DX12::PreparedLight> CollectPreparedLights(const DX12::Grid& grid);
	/** @brief Returns generation timings for active, predictive and corner preparation. */
	std::shared_ptr<const DX12::PreparationStats> GetPreparationStats() const
	{
		return generationStats.load(std::memory_order_acquire);
	}

private:
	struct LoadingDestination
	{
		uint32_t scope = 0;
		bool worldspace = false;
		std::array<float, 3> position{};
	};
	static std::optional<LoadingDestination> CaptureLoadingDestination();
	RE::BSEventNotifyControl ProcessEvent(const RE::PositionPlayerEvent* event,
		RE::BSTEventSource<RE::PositionPlayerEvent>*) override;
	RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
		RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override;
	RE::BSEventNotifyControl ProcessEvent(const RE::TESFormDeleteEvent* event,
		RE::BSTEventSource<RE::TESFormDeleteEvent>*) override;
	struct CaptureWatch
	{
		std::shared_ptr<std::atomic<bool>> invalidated;
		std::vector<uint32_t> sortedReferences;
		size_t observedCount = 0;
	};
	std::atomic<std::shared_ptr<const CaptureWatch>> captureWatch;
	std::mutex submittedCaptureMutex;
	std::vector<std::pair<DX12::SubcellKey, std::shared_ptr<const CaptureWatch>>> submittedCaptureWatches;
	std::atomic<bool> hasSubmittedCaptureWatches{ false };
	void InvalidateCapturedReference(uint32_t formID);
	bool CaptureInvalidated() const;
	void TrackSubmittedCapture(DX12::SubcellKey key, std::shared_ptr<const CaptureWatch> watch);
	bool SubmittedCaptureInvalidated(DX12::SubcellKey key, bool consume);
	void ClearSubmittedCaptureWatches();
	std::optional<LoadingDestination> queuedDestination;
	std::atomic<std::shared_ptr<const LoadingDestination>> loadingDestination;
	std::atomic<bool> loadingActive{ false };
	std::atomic<uint64_t> loadingSerial{ 0 };
	std::unique_ptr<DX12::ResourceGrid> loadingGrid;
	uint64_t loadingGridSerial = 0;
	uint32_t loadingConsolidationAttemptScope = 0;
	void CancelPreparationWork();
	void PumpPreparation(DX12::ResourceGrid& target, const RE::TESObjectCELL* cell,
		const RE::TESWorldSpace* world, uint32_t& attemptScope, bool loading);
	enum class PublicationState
	{
		Valid,
		Invalid
	};
	struct PublicationStatus
	{
		PublicationState state;
		DX12::SubcellKey key;
		bool predictive = false;
		bool wholeCell = false;
		std::string detail;
	};
	std::atomic<std::shared_ptr<const PublicationStatus>> latestPublication;
	void RecordPublication(PublicationState state, DX12::SubcellKey key, bool predictive, bool wholeCell, std::string detail);
	uint32_t consolidationAttemptScope = 0;
	struct ConsolidationRetry
	{
		uint32_t scope = 0;
		int64_t deadline = 0;
		uint64_t cpuHeadroom = 0, gpuHeadroom = 0;
		bool cpuBlocked = false, gpuBlocked = false;
	};
	ConsolidationRetry liveConsolidationRetry, loadingConsolidationRetry;
	/** @brief Publishes a consolidation status message when not loading. */
	void ReportConsolidation(bool loading, std::string status);
	/** @brief Records a deferred consolidation retry with current memory headroom. */
	void DeferConsolidation(ConsolidationRetry& retry, bool loading, bool cpuBlocked, bool gpuBlocked, std::string reason);
	/** @brief Publishes completed preparation results for the current pump. */
	void PumpCompletedPreparations(DX12::ResourceGrid& target, const std::shared_ptr<DX12::TaskScheduler>& scheduler,
		uint32_t scope, bool loading, ConsolidationRetry& retry);
	struct CaptureSelection
	{
		std::optional<DX12::SubcellKey> key;
		std::shared_ptr<const DX12::Grid> requested;
		bool predictive = false;
		bool corner = false;
		bool consolidate = false;
		bool stop = true;
	};
	/** @brief Selects the next capture request for one scene capture iteration. */
	CaptureSelection SelectCaptureRequest(DX12::ResourceGrid& target, const RE::TESObjectCELL* cell,
		const RE::TESWorldSpace* world, uint32_t scope, uint32_t& attemptScope, bool loading, bool needActive,
		ConsolidationRetry& retry);
	/** @brief Runs bounded scene capture and enqueues preparation work for the current pump. */
	void PumpSceneCaptures(DX12::ResourceGrid& target, const std::shared_ptr<const DX12::Grid>& neighborhood,
		const RE::TESObjectCELL* cell, const RE::TESWorldSpace* world, uint32_t scope, uint32_t& attemptScope,
		bool loading, bool needActive, ConsolidationRetry& retry, const std::shared_ptr<DX12::TaskScheduler>& scheduler);
	uint64_t deferredWholeRevision = UINT64_MAX;
	int64_t deferredWholeDeadline = 0;
	std::atomic<std::shared_ptr<const std::string>> consolidationStatus;
	void ResetPreparation();
	void PumpAlphaBake(DX12::ResourceGrid& target);
	std::shared_ptr<DX12::AlphaBakeJob> alphaJob;
	std::shared_ptr<DX12::AlphaBakeCache> alphaCache;
	uint32_t alphaScope = 0;
	int64_t alphaRetryAfter = 0;
	void SuspendPreparation();
	void EvictStalePlacements();
	size_t placementCursor = 0;
	uint32_t lastPreparationFrame = UINT32_MAX, lastPreparationCell = 0;
	bool preparationSuspended = false;
	bool preparationActive = false;
	std::atomic<bool> runtimePublicationEnabled{ false };
	std::optional<DX12::ResourceGrid> grid;
	std::unique_ptr<DX12::ScenePrepWorker> worker;
	uint32_t workerRestarts = 0;
	bool workerUnavailable = false;
	std::shared_ptr<const DX12::InteriorPreparationBatch> interiorBatch;
	std::unique_ptr<DX12::SceneCaptureProgress> sceneCapture;
	std::unique_ptr<DX12::SceneCaptureMeshCache> sceneCaptureMeshes;
	uint32_t sceneCaptureMeshScope = 0;
	uint32_t lastVisitedCell = 0, previousVisitedCell = 0, distinctTransitions = 0;
	int32_t lastExteriorGridX = std::numeric_limits<int32_t>::min();
	int32_t lastExteriorGridY = std::numeric_limits<int32_t>::min();
	std::vector<DX12::SubcellKey> inFlight;
	std::optional<DX12::SubcellKey> consolidationInFlight;
	uint32_t inFlightSize = 0;
	std::atomic<std::shared_ptr<const DX12::PreparationStats>> generationStats{};
	Settings settings;
};
