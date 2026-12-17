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
	// Shared upper bound for preparation light records and the native shadow consumer.
	inline constexpr uint32_t kMaxPreparedLights = 2048;

	class ScenePrepWorker;
	class AlphaBakeCache;
	struct AlphaBakeJob;
	struct InteriorPreparationBatch;
	struct SceneCaptureProgress;
	struct SceneCaptureMeshCache;
	class PreparedGeometryIndex;
	// Immutable light record discovered alongside preparation geometry.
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

	// The preparation publishes triangle geometry without textures or materials.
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

	struct Tile
	{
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

	// Preparation output with explicit enumeration coverage.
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

	// Renderer-observed static geometry, never proof of full shadow coverage.
	struct RuntimeShape
	{
		SubcellKey tile;
		std::shared_ptr<const Shape> shape;
		uint64_t bytes = 0;
		PreparationBounds bounds;
	};

	// Immutable view of the nine resident runtime cells.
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

	// False only when a drawn shape's world bound proves that no requested tile can take it.
	[[nodiscard]] bool MayTakeRuntimeShape(const Grid& grid, const RE::NiBound& worldBound);

	enum class RuntimeShapePublication : uint8_t
	{
		Refused,
		OutsideTiles,  // Valid, but under no requested tile: the same answer until the tiles change.
		Published
	};

	struct PreparationTiming
	{
		uint64_t completed = 0;  // Accepted, completed preparation publications.
		double lastMs = 0.0, totalMs = 0.0, worstMs = 0.0;
		double AverageMs() const { return completed ? totalMs / double(completed) : 0.0; }
	};

	struct PreparationStats
	{
		PreparationTiming active, predictive, corners, capture, publication;
		uint64_t reusedInterior = 0;
	};

	class ResourceGrid
	{
	public:
		// Recenters the live grid and retires unneeded tiles without saving geometry.
		void Advance(uint32_t scope, uint32_t size, double x, double y);
		// Admit one unprepared tile while other independent tiles are in flight.
		std::optional<SubcellKey> NextRequest(bool wholeInterior = false, bool allowPredictive = true);
		// Publishes one fully enumerated preparation subcell, otherwise marks it incomplete.
		bool Publish(TilePublication publication);
		bool PublishAlphaBake(const AlphaBakeJob& job);
		void RefreshUnattachedTiles();
		// Merges only compatible immutable prepared tiles, never runtime observations.
		void MergePrepared(const Grid& source);
		// Accept an observed static shape within the active 3x3 without caching it on disk.
		RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const Shape> shape, uint32_t expectedScope = 0);
		// Releases every in-memory tile at scene transition.
		void Clear();
		void FlushRetiredCache();  // DRAM only; caller decides transition policy.
		void ReleaseSpeculativeGeometry();
		// Cancel a superseded predictive request and allow active work to preempt it.
		void CancelPending(std::optional<SubcellKey> key = std::nullopt);
		// Retires runtime observations at loading boundaries while retaining prepared geometry.
		void DiscardRuntimeShapes();
		bool RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision = 0);
		// Drops prepared shapes captured from these placements; draw-time observation recaptures any still visible.
		void EvictPrepared(std::span<const ReferencePlacement> stale);
		// Retains an immutable render-consumer snapshot.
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

// Memory-resident geometry and lights prepared in-process.
struct DX12Resources final : private RE::BSTEventSink<RE::PositionPlayerEvent>, private RE::BSTEventSink<RE::TESObjectLoadedEvent>, private RE::BSTEventSink<RE::TESFormDeleteEvent>
{
	// Keep construction and destruction out of this header: the unique_ptr pointee is forward-declared until ScenePrepWorker.h is included in the TU.
	DX12Resources();
	~DX12Resources();
	struct Settings
	{
		uint32_t SubcellSize = DX12::kSubcellSizes.front();
		bool ConsolidateInterior = true;
	};

	void DrawSettings();
	// Read-only preparation publication and residency display.
	void DrawResourceStatus();
	// Developer-only preparation and acceleration structure diagnostics.
	void DrawDevResourceStatus();
	void LoadSettings(json& input);
	static void SaveSettings(json& output, const DX12Resources* instance);
	void PreShadowMaps();
	void Reset();
	void DataLoaded();
	void OnLoadingMenuEvent(bool opening);
	void OnSceneTransitionReset(bool opening);
	void OnRuntimeDisabled();
	// Returns current geometry residency without traversing engine objects.
	std::shared_ptr<const DX12::Grid> GetGrid() const { return grid ? grid->Snapshot() : nullptr; }
	// Accepts a bounded, static renderer observation for native geometry (never for raster suppression).
	DX12::RuntimeShapePublication PublishRuntimeShape(std::shared_ptr<const DX12::Shape> shape, uint32_t expectedScope = 0)
	{
		return runtimePublicationEnabled.load(std::memory_order_acquire) && grid ?
		           grid->PublishRuntimeShape(std::move(shape), expectedScope) :
		           DX12::RuntimeShapePublication::Refused;
	}
	bool RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision = 0)
	{
		return grid && grid->RemoveRuntimeShape(object, scope, expectedPreparedRevision);
	}
	bool IsActive() const;
	// True while the main-thread loading menu notification is active.
	bool IsLoading() const { return loadingActive.load(std::memory_order_acquire); }
	// Collect an immutable grid's ordered light selection without engine access.
	static std::vector<DX12::PreparedLight> CollectPreparedLights(const DX12::Grid& grid);
	// In-memory generation timings for active 3x3, predictive sides and corners.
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
