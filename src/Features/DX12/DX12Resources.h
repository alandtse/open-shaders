#pragma once

#include "AlphaBakeData.h"
#include "DX12MeshKey.h"
#include "Feature.h"
#include "IlluminationCapture.h"
#include "NativeCasterSource.h"
#include "RE/B/BSPointerHandle.h"
#include "RE/B/BSTEvent.h"
#include "RE/N/NiBound.h"
#include "RE/P/PositionPlayerEvent.h"
#include "RE/T/TESFormDeleteEvent.h"
#include "RE/T/TESObjectLoadedEvent.h"
#include "ReferencePlacement.h"
#include "ScenePrepMath.h"
#include "SpatialGrid.h"
#include "TilePreparationPolicy.h"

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
	struct SceneCaptureProgress;
	struct SceneCaptureMeshCache;
	class PreparedGeometryIndex;
	/** @brief Immutable light record discovered alongside preparation geometry. */
	struct PreparedLight
	{
		uint32_t referenceID = 0, flags = 0;
		float3 position{}, color{};
		float radius = 0.0f, fade = 1.0f, emitterRadius = 0.0f, falloffExponent = 1.0f;
		uint64_t runtimeIdentity = 0;
		uint32_t unifiedCount = 1;
		bool nativeShadowEligible = true;
		float4 nativeSpot{};
	};

	/** @brief Prepared triangle geometry with optional indirect hit data. */
	struct Shape
	{
		uint64_t identity = 0;
		uint64_t runtimeObjectKey = 0;
		CasterSource casterSource;
		std::vector<float3> positions;
		std::vector<uint32_t> indices;
		Util::ContentHash::Hash128 mesh;
		std::array<float, 12> transform{};
		std::shared_ptr<const IlluminationCapture> illumination;
		[[nodiscard]] uint64_t ShadingBytes() const { return illumination ? illumination->Bytes() : 0; }
		bool alphaBaked = false;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
	};

	/** @brief Prioritize nearby missing streams without resolving every reference on the render thread. */
	struct WorldReadbackOwner
	{
		RE::ObjectRefHandle handle;
		RE::NiBound bound;
	};

	/** @brief Preparation state and contents of one runtime subcell. */
	struct Tile
	{
		/** @brief Lifecycle state of a tile. */
		enum class State : uint8_t
		{
			Requested,
			Preparing,
			Ready,
			ReadyPartial,
			Empty,
			EmptyPartial,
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
		bool evictedBefore = false;
		State state = State::Requested;
		bool preparationValidated = false;
		bool enumerationComplete = false;
		uint32_t eligibleShapes = 0, failedShapes = 0, rejectedLights = 0;
		uint32_t unlocalizedRejections = 0;
		bool hasUnattachedCells = false;
		std::string failureReason;
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;
		uint32_t nifSources = 0, missingShapes = 0;
		bool memoryDeferred = false;
		std::shared_ptr<const std::vector<RE::ObjectRefHandle>> placedMovers;
		std::shared_ptr<const std::vector<AlphaBakeInput>> alphaInputs;
		std::shared_ptr<const std::vector<WorldReadbackOwner>> worldReadbacks;
		size_t alphaCursor = 0;
		AlphaBakeStats alphaStats;
	};

	/** @brief Preparation output with explicit enumeration coverage. */
	struct TilePublication
	{
		SubcellKey key;
		std::vector<std::shared_ptr<const Shape>> shapes;
		std::vector<PreparedLight> lights;
		uint64_t geometryBytes = 0;
		bool validated = false;
		uint32_t eligibleShapes = 0;
		uint32_t failedShapes = 0;
		uint32_t unlocalizedRejections = 0;
		uint32_t rejectedLights = 0;
		bool enumerationComplete = false;
		bool wholeCell = false;
		bool hasUnattachedCells = false;
		std::string failureReason;
		std::vector<std::pair<std::string, uint32_t>> rejectionReasons;
		uint32_t nifSources = 0, missingShapes = 0;
		bool memoryDeferred = false;
		std::shared_ptr<const std::vector<RE::ObjectRefHandle>> placedMovers;
		std::shared_ptr<const std::vector<AlphaBakeInput>> alphaInputs;
		std::shared_ptr<const std::vector<WorldReadbackOwner>> worldReadbacks;
	};

	/** @brief Renderer-observed static geometry that does not prove full shadow coverage. */
	struct RuntimeShape
	{
		SubcellKey tile;
		std::shared_ptr<const Shape> shape;
		uint64_t bytes = 0;
		PreparationBounds bounds;
	};

	/** @brief Allocates a unique scene serial for a changed instance list. */
	[[nodiscard]] uint64_t NextGeometryRevision();

	/** @brief Immutable view of the active and predictive runtime cells. */
	struct Grid
	{
		uint64_t geometryRevision = 0, preparedGeometryRevision = 0;
		uint32_t size = kSubcellSizes.front();
		bool wholeCell = false;
		std::array<SubcellKey, kGridCapacity> requested{};
		std::array<std::shared_ptr<const Tile>, kGridCapacity> resident{};
		std::array<SubcellKey, kPredictiveCapacity> predictive{};
		std::array<std::shared_ptr<const Tile>, kPredictiveCapacity> predictiveResident{};
		std::vector<RuntimeShape> runtimeShapes;
		std::vector<std::shared_ptr<const Shape>> illuminationWorld;
		uint64_t illuminationBaseRevision = 0;
		uint64_t runtimeBytes = 0;
		std::shared_ptr<const PreparedGeometryIndex> preparedGeometry;

		/** @brief A consolidated cell may only be replaced by another complete capture. */
		[[nodiscard]] bool NeedsWholeCellRefresh() const;
	};

	struct RuntimeUpdate
	{
		std::shared_ptr<const Shape> shape;
		PreparationBounds bounds;
		bool covered = false, outside = false;
		std::weak_ptr<const Shape> covering;
	};

	/** @brief Applies one illumination worker batch to a private copy of the active snapshot. */
	[[nodiscard]] std::shared_ptr<Grid> StageRuntimeUpdates(const Grid& source, std::span<RuntimeUpdate> updates);

	/** @brief Reports whether a drawn shape's world bound can fall in any requested tile. */
	[[nodiscard]] bool MayTakeRuntimeShape(const Grid& grid, const RE::NiBound& worldBound);

	/** @brief Outcome of publishing an observed runtime shape. */
	enum class RuntimeShapePublication : uint8_t
	{
		Refused,
		OutsideTiles,
		Published
	};

	/** @brief Timing counters for one preparation category. */
	struct PreparationTiming
	{
		uint64_t completed = 0;
		double lastMs = 0.0, totalMs = 0.0, worstMs = 0.0;
		/** @brief Returns the mean preparation time in milliseconds. */
		double AverageMs() const { return completed ? totalMs / double(completed) : 0.0; }
	};

	/** @brief Generation timings for active, predictive and other preparation categories. */
	struct PreparationStats
	{
		PreparationTiming active, predictive, corners, capture, publication;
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
		RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const Shape> shape, const PreparationBounds& bounds, uint32_t expectedScope);
		bool CommitRuntimeUpdates(const std::shared_ptr<const Grid>& source, const std::shared_ptr<Grid>& next);
		/** @brief Releases every in-memory tile at scene transition. */
		void Clear();
		/** @brief Retires cached tiles from DRAM according to the caller's transition policy. */
		void FlushRetiredCache();
		/** @brief Releases speculative geometry retained outside the active grid. */
		void ReleaseSpeculativeGeometry();
		/** @brief Cancels a superseded predictive request and lets active work preempt it. */
		void CancelPending(std::optional<SubcellKey> key = std::nullopt);
		/** @brief Retires runtime observations at loading boundaries while retaining prepared geometry. */
		void DiscardRuntimeShapes();
		bool RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision = 0);
		/** @brief Drops prepared shapes and untracked runtime copies captured from these placements. */
		void EvictPlacements(std::span<const ReferencePlacement> stale);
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
	DX12::RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const DX12::Shape> shape, const DX12::PreparationBounds& bounds, uint32_t expectedScope)
	{
		return runtimePublicationEnabled.load(std::memory_order_acquire) && grid ?
		           grid->PublishRuntimeShape(std::move(shape), bounds, expectedScope) :
		           DX12::RuntimeShapePublication::Refused;
	}
	bool CommitRuntimeUpdates(const std::shared_ptr<const DX12::Grid>& source, const std::shared_ptr<DX12::Grid>& next)
	{
		return runtimePublicationEnabled.load(std::memory_order_acquire) && grid &&
		       grid->CommitRuntimeUpdates(source, next);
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
		std::vector<uint32_t> captureOrder;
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
		DX12::ConsolidationHeadroom cpu, gpu;
		uint32_t memoryFailures = 0;
		int64_t refreshDeadline = 0;
	};
	ConsolidationRetry liveConsolidationRetry, loadingConsolidationRetry;
	/** @brief Publishes a consolidation status message when not loading. */
	void ReportConsolidation(bool loading, std::string status);
	/** @brief Records a deferred consolidation retry and the memory that blocked it. */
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
	void PumpSceneCaptures(DX12::ResourceGrid& target,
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
	DX12::PlacementCursor placementCursor;
	uint32_t lastPreparationFrame = UINT32_MAX, lastPreparationCell = 0;
	bool preparationSuspended = false;
	bool preparationActive = false;
	std::atomic<bool> runtimePublicationEnabled{ false };
	std::optional<DX12::ResourceGrid> grid;
	std::unique_ptr<DX12::ScenePrepWorker> worker;
	uint32_t workerRestarts = 0;
	bool workerUnavailable = false;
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
