#include "DX12Resources.h"
#include "DX12ShapeEquivalence.h"
#include "RE/S/ScriptEventSourceHolder.h"
#include "SceneCapturePolicy.h"
#include "SystemMemoryBudget.h"

#include "AlphaBakeWorker.h"
#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "DX12TaskScheduler.h"
#include "Features/LightLimitFix/ShadowCasterManager.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Menu/ThemeManager.h"
#include "RE/M/MainMenu.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESWorldSpace.h"
#include "RE/U/UI.h"
#include "ScenePrepText.h"
#include "ScenePrepWorker.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <magic_enum/magic_enum.hpp>
#include <new>
#include <ranges>
#include <stdexcept>
#include <unordered_set>

namespace DX12
{
	constexpr size_t kRetiredTileLimit = 32;
	constexpr unsigned kPreparationAttemptLimit = 3;
	constexpr uint32_t kFirstRetryDelayMs = 500;
	constexpr uint32_t kSecondRetryDelayMs = 2000;
	constexpr uint32_t kConsolidationRetryDelayMs = 2000;
	constexpr uint32_t kAlphaBakeRetryDelayMs = 2000;
	constexpr size_t kPreparationFailureMessageLimit = 320;
	constexpr uint32_t kRetiredCacheFlushTransitions = 2;
	constexpr double kMinimumMovementSquared = 1.0;
	constexpr size_t kPlacementShapesPerFrame = 512;
	constexpr size_t kPlacementLookupsPerFrame = 64;
	std::atomic<uint64_t> geometrySerial{ 0 };

	namespace
	{
		bool ParseUnsignedField(std::string_view& a_text, std::string_view a_suffix, std::string_view& a_field)
		{
			const size_t end = a_text.find(a_suffix);
			if (end == 0 || end == std::string_view::npos)
				return false;
			a_field = a_text.substr(0, end);
			if (!std::ranges::all_of(a_field, [](char c) { return c >= '0' && c <= '9'; }))
				return false;
			a_text.remove_prefix(end + a_suffix.size());
			return true;
		}
	}

	const char* LocalizePrepText(std::string_view english)
	{
		if (english == kRejectDynamicTriShape)
			return T("feature.dx12.prep.reject.dynamic_tri_shape", "dynamic triangle shape");
		if (english == kRejectUnsupportedGeometryType)
			return T("feature.dx12.prep.reject.unsupported_geometry_type", "unsupported geometry type");
		if (english == kRejectSkinnedGeometry)
			return T("feature.dx12.prep.reject.skinned_geometry", "skinned geometry");
		if (english == kRejectUnsupportedAlphaMaterial)
			return T("feature.dx12.prep.reject.unsupported_alpha_material", "unsupported alpha material");
		if (english == kRejectAlphaBlendedGeometry)
			return T("feature.dx12.prep.reject.alpha_blended_geometry", "alpha-blended geometry (not binary coverage)");
		if (english == kRejectMissingCpuMesh)
			return T("feature.dx12.prep.reject.missing_cpu_mesh", "missing CPU mesh buffers");
		if (english == kRejectInvalidVertexDescriptor)
			return T("feature.dx12.prep.reject.invalid_vertex_descriptor", "invalid vertex descriptor or counts");
		if (english == kRejectInvalidLodSlice)
			return T("feature.dx12.prep.reject.invalid_lod_slice", "invalid LOD index slice");
		if (english == kRejectSceneGraphDepth)
			return T("feature.dx12.prep.reject.scene_graph_depth", "scene graph depth limit exceeded");
		if (english == kRejectControlledSubtree)
			return T("feature.dx12.prep.reject.controlled_subtree", "controlled scene subtree");
		if (english == kRejectInvalidNifTransform)
			return T("feature.dx12.prep.reject.invalid_nif_transform", "invalid NIF transform");
		if (english == kRejectUnsupportedMeshCounts)
			return T("feature.dx12.prep.reject.unsupported_mesh_counts", "unsupported mesh counts");
		if (english == kRejectInvalidDecodedMesh)
			return T("feature.dx12.prep.reject.invalid_decoded_mesh", "invalid decoded mesh data");
		if (english == kRejectUnresolvedBase)
			return T("feature.dx12.prep.reject.unresolved_base", "unresolved base record");
		if (english == kRejectInvalidPlacement)
			return T("feature.dx12.prep.reject.invalid_placement", "invalid placement");
		if (english == kRejectUnsupportedModeledRecord)
			return T("feature.dx12.prep.reject.unsupported_modeled_record", "unsupported modeled record");
		if (english == kRejectRuntimeDependentPlacement)
			return T("feature.dx12.prep.reject.runtime_dependent_placement", "runtime-dependent placement");
		if (english == kRejectMissingMeshPath)
			return T("feature.dx12.prep.reject.missing_mesh_path", "missing mesh path");
		if (english == kRejectTileLightCapacity)
			return T("feature.dx12.prep.reject.tile_light_capacity", "tile light capacity");
		if (english == kRejectInvalidPlacedBounds)
			return T("feature.dx12.prep.reject.invalid_placed_bounds", "invalid placed bounds");
		if (english == kRejectDuplicateShapeIdentity)
			return T("feature.dx12.prep.reject.duplicate_shape_identity", "duplicate shape identity");
		if (english == kRejectMissingCapturedMesh)
			return T("feature.dx12.prep.reject.missing_captured_mesh", "missing captured mesh");
		if (english == kRejectNifUnavailable)
			return T("feature.dx12.prep.reject.nif_unavailable", "NIF unavailable or unsupported");
		if (english == kRejectNoOpaqueTriangles)
			return T("feature.dx12.prep.reject.no_opaque_triangles", "no supported opaque rigid triangles");
		if (english == kRejectInvalidAlphaPlacement)
			return T("feature.dx12.prep.reject.invalid_alpha_placement", "invalid alpha placement");
		if (english == kRejectOther)
			return T("feature.dx12.prep.reject.other", "other");
		if (english == kFailureSystemMemoryBudgetDeferred)
			return T("feature.dx12.prep.failure.system_memory_budget_deferred", "System memory budget deferred");
		if (english == kFailureSystemMemoryAllocationDeferred)
			return T("feature.dx12.prep.failure.system_memory_allocation_deferred", "System memory allocation deferred");
		if (english == kFailureUnknown)
			return T("feature.dx12.prep.failure.unknown", "Unknown scene preparation failure");
		if (english == kFailureGeometryBytesOverflow)
			return T("feature.dx12.prep.failure.geometry_bytes_overflow", "Prepared geometry byte count overflow");
		if (english == kFailureCaptureMemoryBudgetDeferred)
			return T("feature.dx12.prep.failure.capture_memory_budget_deferred", "System memory budget deferred during capture");
		if (english == kFailureDecodeMemoryAllocationDeferred)
			return T("feature.dx12.prep.failure.decode_memory_allocation_deferred", "System memory allocation deferred during decode");
		if (english == kFailureDecodeFailed)
			return T("feature.dx12.prep.failure.decode_failed", "Scene mesh decode batch failed");
		if (english == kFailurePrepareContinuationUnavailable)
			return T("feature.dx12.prep.failure.prepare_continuation_unavailable", "Scene preparation continuation unavailable");
		if (english == kFailureCanceledByScene)
			return T("feature.dx12.prep.failure.canceled_by_scene", "Preparation canceled by scene change");
		if (english == kFailureModelAcquisitionUnavailable)
			return T("feature.dx12.prep.failure.model_acquisition_unavailable", "Scene model acquisition continuation unavailable");
		if (english == kFailureModelPlacementUnavailable)
			return T("feature.dx12.prep.failure.model_placement_unavailable", "Scene model placement continuation unavailable");
		if (english == kFailureModelIntegrationUnavailable)
			return T("feature.dx12.prep.failure.model_integration_unavailable", "Scene model integration continuation unavailable");
		if (english == kFailureInteriorIncomplete)
			return T("feature.dx12.prep.failure.interior_incomplete", "Whole-interior enumeration incomplete");
		constexpr std::string_view requestPrefix = "Request: ";
		if (english.starts_with(requestPrefix)) {
			auto rest = english.substr(requestPrefix.size());
			std::string_view eligible, extracted, local, unlocalized, lights;
			if (ParseUnsignedField(rest, " eligible shapes, ", eligible) &&
				ParseUnsignedField(rest, " extracted; ", extracted) &&
				ParseUnsignedField(rest, " tile-local rejection events, ", local) &&
				ParseUnsignedField(rest, " unlocalized, ", unlocalized) &&
				ParseUnsignedField(rest, " rejected lights; enumeration complete: ", lights) &&
				(rest == kEnumerationCompleteYes || rest == kEnumerationCompleteNo)) {
				const char* complete = rest == kEnumerationCompleteYes ? T("feature.dx12.prep.yes", "yes") : T("feature.dx12.prep.no", "no");
				thread_local std::string localized;
				localized = I18n::GetSingleton()->Format("feature.dx12.prep.failure.request_summary",
					{ { "eligible", std::string(eligible) }, { "extracted", std::string(extracted) },
						{ "local", std::string(local) }, { "unlocalized", std::string(unlocalized) },
						{ "lights", std::string(lights) }, { "complete", complete } },
					"Request: {eligible} eligible shapes, {extracted} extracted; {local} tile-local rejection events, {unlocalized} unlocalized, {lights} rejected lights; enumeration complete: {complete}");
				return localized.c_str();
			}
		}
		return english.data();
	}

	uint64_t NextGeometryRevision()
	{
		return geometrySerial.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	static std::optional<SubcellKey> FindRuntimeTile(const Grid& grid, const PreparationBounds& bounds)
	{
		if (!grid.requested.front().scope || !bounds.Valid())
			return std::nullopt;
		if (grid.wholeCell)
			return grid.requested.front();
		for (const auto& key : grid.requested)
			if (key.scope && bounds.MayOverlap(key.x, key.y, grid.size))
				return key;
		return std::nullopt;
	}

	bool Grid::NeedsWholeCellRefresh() const
	{
		const auto* tile = wholeCell ? resident.front().get() : nullptr;
		return tile && (tile->state == Tile::State::Requested ||
						   (tile->state == Tile::State::RetryWaiting && !Util::QpcDeadlinePending(Util::GetQpcTicks(), tile->retryAfterQpc)));
	}

	bool MayTakeRuntimeShape(const Grid& grid, const RE::NiBound& worldBound)
	{
		PreparationBounds bounds;
		return !bounds.IncludeSphere(worldBound.center.x, worldBound.center.y, worldBound.radius) ||
		       FindRuntimeTile(grid, bounds).has_value();
	}

	void ResourceGrid::PublishSnapshot(std::shared_ptr<Grid> next)
	{
		const auto previous = snapshot.load(std::memory_order_acquire);
		const bool samePrepared = previous && SamePreparedShapes(previous->resident, next->resident);
		next->preparedGeometryRevision = samePrepared ? previous->preparedGeometryRevision : NextGeometryRevision();
		if (samePrepared && previous->preparedGeometry) {
			next->preparedGeometry = previous->preparedGeometry;
		} else {
			next->preparedGeometry.reset();
			try {
				next->preparedGeometry = std::make_shared<PreparedGeometryIndex>(next->resident);
			} catch (const std::bad_alloc&) {
			}
		}
		snapshot.store(std::move(next), std::memory_order_release);
	}

	void ResourceGrid::Advance(uint32_t scope, uint32_t size, double x, double y)
	{
		const auto desired = Neighborhood(scope, size, x, y);
		const auto predictive = PredictiveNeighborhood(scope, size, x, y);
		if (!desired || !predictive)
			return;
		std::scoped_lock lock(mutex);
		if (previousScope == scope && previousSize == size) {
			const double vx = x - previousX, vy = y - previousY;
			const double displacement = vx * vx + vy * vy;
			if (std::isfinite(displacement) && displacement > kMinimumMovementSquared && displacement < double(size) * size) {
				movementX = vx;
				movementY = vy;
			}
		} else {
			movementX = movementY = 0;
		}
		previousX = x;
		previousY = y;
		previousScope = scope;
		previousSize = size;
		const auto current = snapshot.load(std::memory_order_acquire);
		if (current->wholeCell && current->requested.front().scope == scope && current->size == size)
			return;
		if (current->requested == *desired && current->size == size)
			return;
		auto next = std::make_shared<Grid>();
		next->geometryRevision = NextGeometryRevision();
		next->size = size;
		next->requested = *desired;
		next->predictive = *predictive;
		const bool playerChangedSubcell = current->requested.front() != next->requested.front();
		if (current->size == size && !current->wholeCell) {
			const auto lookup = [&](SubcellKey key) -> std::shared_ptr<const Tile> {
				for (const auto& old : current->resident)
					if (old && old->key == key)
						return old;
				for (const auto& old : current->predictiveResident)
					if (old && old->key == key)
						return old;
				for (const auto& old : recentTiles)
					if (old && old->key == key)
						return old;
				return {};
			};
			const auto resetFailedAfterMove = [&](std::shared_ptr<const Tile>& tile) {
				if (!playerChangedSubcell || !tile ||
					(tile->state != Tile::State::Incomplete && tile->state != Tile::State::RetryWaiting))
					return;
				auto retry = std::make_shared<Tile>(*tile);
				retry->state = Tile::State::Requested;
				retry->preparationAttempts = 0;
				retry->retryAfterQpc = 0;
				retry->failureReason.clear();
				tile = std::move(retry);
			};
			for (size_t i = 0; i < kGridCapacity; ++i) {
				next->resident[i] = lookup(next->requested[i]);
				resetFailedAfterMove(next->resident[i]);
				if (next->resident[i] && next->resident[i]->state == Tile::State::Deferred) {
					auto promoted = std::make_shared<Tile>(*next->resident[i]);
					promoted->state = Tile::State::Requested;
					next->resident[i] = std::move(promoted);
				}
			}
			for (size_t i = 0; i < kPredictiveCapacity; ++i) {
				auto tile = lookup(next->predictive[i]);
				resetFailedAfterMove(tile);
				next->predictiveResident[i] = std::move(tile);
			}
			for (const auto& observed : current->runtimeShapes) {
				if (observed.tile.scope != scope)
					continue;
				if (const auto key = FindRuntimeTile(*next, observed.bounds)) {
					auto retained = observed;
					retained.tile = *key;
					next->runtimeShapes.push_back(std::move(retained));
					next->runtimeBytes += observed.bytes;
				}
			}
		}
		if (current->size == size && !current->wholeCell) {
			const auto retain = [&](const auto& tile) {
				if (!tile || (tile->state != Tile::State::Ready && tile->state != Tile::State::ReadyPartial &&
								 tile->state != Tile::State::Empty && tile->state != Tile::State::EmptyPartial))
					return;
				if (std::ranges::contains(next->requested, tile->key) || std::ranges::contains(next->predictive, tile->key))
					return;
				std::erase_if(recentTiles, [&](const auto& cached) { return cached && cached->key == tile->key; });
				recentTiles.push_back(tile);
			};
			for (const auto& tile : current->resident) retain(tile);
			for (const auto& tile : current->predictiveResident) retain(tile);
			while (recentTiles.size() > kRetiredTileLimit) recentTiles.pop_front();
		}
		if (current->size != size)
			pending.clear();
		else
			std::erase_if(pending, [&](SubcellKey key) {
				return !std::ranges::contains(next->requested, key) && !std::ranges::contains(next->predictive, key);
			});
		PublishSnapshot(std::move(next));
	}

	std::optional<SubcellKey> ResourceGrid::NextRequest(bool wholeInterior, bool allowPredictive)
	{
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		const auto center = current->requested.front();
		if (!center.scope || (current->wholeCell && !(wholeInterior && current->NeedsWholeCellRefresh())))
			return std::nullopt;

		if (wholeInterior) {
			if (!pending.empty())
				return std::nullopt;
			pending.push_back(center);
			return center;
		}

		std::optional<int64_t> nowQpc;
		const auto retryPending = [&](int64_t deadline) {
			if (!nowQpc)
				nowQpc = Util::GetQpcTicks();
			return Util::QpcDeadlinePending(*nowQpc, deadline);
		};
		const auto start = [&](SubcellKey key, bool speculative, size_t index) -> std::optional<SubcellKey> {
			const auto& existing = speculative ? current->predictiveResident[index] : current->resident[index];
			if (!key.scope || std::ranges::contains(pending, key) || (existing && existing->state != Tile::State::Requested && (existing->state != Tile::State::RetryWaiting || retryPending(existing->retryAfterQpc))))
				return std::nullopt;
			auto tile = existing ? std::make_shared<Tile>(*existing) : std::make_shared<Tile>();
			tile->key = key;
			tile->state = Tile::State::Preparing;
			auto next = std::make_shared<Grid>(*current);
			if (speculative)
				next->predictiveResident[index] = std::move(tile);
			else
				next->resident[index] = std::move(tile);
			pending.push_back(key);
			PublishSnapshot(std::move(next));
			return key;
		};
		const auto sorted = [&](auto keys, size_t begin, size_t end) {
			std::stable_sort(keys.begin() + begin, keys.begin() + end, [&](size_t a, size_t b) {
				const auto& left = current->requested[a];
				const auto& right = current->requested[b];
				return (left.x - center.x) * movementX + (left.y - center.y) * movementY >
				       (right.x - center.x) * movementX + (right.y - center.y) * movementY;
			});
			return keys;
		};
		std::array<size_t, kGridCapacity> activeOrder{};
		for (size_t i = 0; i < activeOrder.size(); ++i)
			activeOrder[i] = i;
		activeOrder = sorted(activeOrder, 1, activeOrder.size());
		for (size_t i : activeOrder) {
			const auto& key = current->requested[i];
			if (const auto request = start(key, false, i))
				return request;
		}
		if (!allowPredictive || std::ranges::any_of(current->resident, [](const auto& tile) { return tile && tile->memoryDeferred; }))
			return std::nullopt;
		std::array<size_t, kPredictiveCapacity> order{};
		for (size_t i = 0; i < order.size(); ++i)
			order[i] = i;
		std::stable_sort(order.begin(), order.begin() + kPredictiveSideCount, [&](size_t a, size_t b) {
			const auto& left = current->predictive[a];
			const auto& right = current->predictive[b];
			return (left.x - center.x) * movementX + (left.y - center.y) * movementY >
			       (right.x - center.x) * movementX + (right.y - center.y) * movementY;
		});
		std::stable_sort(order.begin() + kPredictiveSideCount, order.end(), [&](size_t a, size_t b) {
			const auto& left = current->predictive[a];
			const auto& right = current->predictive[b];
			return (left.x - center.x) * movementX + (left.y - center.y) * movementY >
			       (right.x - center.x) * movementX + (right.y - center.y) * movementY;
		});
		for (size_t i : order) {
			const auto& key = current->predictive[i];
			if (const auto request = start(key, true, i))
				return request;
		}
		return std::nullopt;
	}

	namespace
	{
		uint64_t BakedBytes(const std::vector<std::shared_ptr<const Shape>>& shapes)
		{
			uint64_t bytes = 0;
			for (const auto& shape : shapes)
				if (shape && shape->alphaBaked)
					bytes += uint64_t(shape->positions.size()) * sizeof(float3) + uint64_t(shape->indices.size()) * sizeof(uint32_t) + shape->ShadingBytes();
			return bytes;
		}
	}

	bool ResourceGrid::Publish(TilePublication publication)
	{
		std::scoped_lock lock(mutex);
		const auto admitted = std::ranges::find(pending, publication.key);
		if (admitted == pending.end())
			return false;
		pending.erase(admitted);
		const auto current = snapshot.load(std::memory_order_acquire);
		const auto active = std::ranges::find(current->requested, publication.key);
		const auto predictive = std::ranges::find(current->predictive, publication.key);
		if (active == current->requested.end() && predictive == current->predictive.end())
			return false;
		auto tile = std::make_shared<Tile>();
		tile->key = publication.key;
		const auto existing = active != current->requested.end() ?
		                          current->resident[std::distance(current->requested.begin(), active)] :
		                          current->predictiveResident[std::distance(current->predictive.begin(), predictive)];
		tile->preparationAttempts = static_cast<uint8_t>(std::min<unsigned>(existing ? unsigned(existing->preparationAttempts) + 1 : 1u, kPreparationAttemptLimit));
		tile->evictedBefore = existing && existing->evictedBefore;
		tile->preparationValidated = publication.validated;
		tile->enumerationComplete = publication.enumerationComplete;
		tile->eligibleShapes = publication.eligibleShapes;
		tile->failedShapes = publication.failedShapes;
		tile->unlocalizedRejections = publication.unlocalizedRejections;
		tile->rejectedLights = publication.rejectedLights;
		tile->hasUnattachedCells = publication.hasUnattachedCells;
		tile->failureReason = std::move(publication.failureReason);
		tile->rejectionReasons = std::move(publication.rejectionReasons);
		tile->nifSources = publication.nifSources;
		tile->missingShapes = publication.missingShapes;
		tile->shapes = std::move(publication.shapes);
		tile->placedMovers = std::move(publication.placedMovers);
		tile->alphaInputs = std::move(publication.alphaInputs);
		tile->worldReadbacks = std::move(publication.worldReadbacks);
		tile->alphaStats.discovered = tile->alphaInputs ? tile->alphaInputs->size() : 0;
		tile->bytes = publication.geometryBytes;
		tile->lights = std::move(publication.lights);
		const bool complete = !tile->alphaInputs && publication.validated && publication.enumerationComplete &&
		                      publication.failedShapes == 0 && publication.unlocalizedRejections == 0 && publication.rejectedLights == 0 &&
		                      publication.eligibleShapes == tile->shapes.size();
		const bool hasContent = !tile->shapes.empty() || !tile->lights.empty() || bool(tile->alphaInputs);
		const bool consolidate = publication.validated && CanConsolidateInterior(publication.wholeCell, publication.enumerationComplete, publication.memoryDeferred);
		const auto outcome = ClassifyTilePreparation(publication.validated &&
														 (!publication.wholeCell || consolidate),
			publication.enumerationComplete || consolidate, complete, hasContent);
		if (KeepsPreviousContents(outcome, publication.memoryDeferred, active != current->requested.end())) {
			const Tile none;
			const auto& kept = existing ? *existing : none;
			tile->shapes = kept.shapes;
			tile->bytes = kept.bytes;
			tile->lights = kept.lights;
			tile->eligibleShapes = kept.eligibleShapes;
			tile->placedMovers = kept.placedMovers;
			tile->alphaInputs = kept.alphaInputs;
			tile->worldReadbacks = kept.worldReadbacks;
			tile->alphaCursor = kept.alphaCursor;
			tile->alphaStats = kept.alphaStats;
			tile->hasUnattachedCells |= kept.hasUnattachedCells;
		} else if (existing && tile->alphaInputs) {
			tile->eligibleShapes += static_cast<uint32_t>(CarryBakedShapes(tile->shapes, existing->shapes, *tile->alphaInputs));
			tile->bytes += BakedBytes(tile->shapes);
		}
		tile->memoryDeferred = publication.memoryDeferred;
		if (publication.memoryDeferred) {
			tile->state = Tile::State::RetryWaiting;
			tile->preparationAttempts = existing ? existing->preparationAttempts : 0;
			tile->retryAfterQpc = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(), kSecondRetryDelayMs);
		} else if (outcome == TilePreparationOutcome::Ready)
			tile->state = Tile::State::Ready;
		else if (outcome == TilePreparationOutcome::Partial)
			tile->state = Tile::State::ReadyPartial;
		else if (outcome == TilePreparationOutcome::Empty)
			tile->state = Tile::State::Empty;
		else if (outcome == TilePreparationOutcome::EmptyPartial)
			tile->state = Tile::State::EmptyPartial;
		else if (tile->preparationAttempts < kPreparationAttemptLimit) {
			tile->state = Tile::State::RetryWaiting;
			tile->retryAfterQpc = Util::QpcDeadlineAfterMs(
				Util::GetQpcTicks(), Util::GetQpcFrequency(), tile->preparationAttempts == 1 ? kFirstRetryDelayMs : kSecondRetryDelayMs);
		} else {
			tile->state = Tile::State::Incomplete;
		}
		if (current->wholeCell && !consolidate)
			return false;
		auto next = std::make_shared<Grid>(*current);
		if (publication.memoryDeferred) {
			recentTiles.clear();
			for (auto& cached : next->predictiveResident) {
				if (!cached || (cached->shapes.empty() && !cached->alphaInputs))
					continue;
				auto deferred = std::make_shared<Tile>(*cached);
				deferred->shapes.clear();
				deferred->alphaInputs.reset();
				deferred->alphaCursor = 0;
				deferred->alphaStats = {};
				deferred->bytes = 0;
				deferred->state = Tile::State::Deferred;
				cached = std::move(deferred);
			}
		}
		if (consolidate && active != current->requested.end()) {
			pending.clear();
			next->wholeCell = true;
			next->requested = {};
			next->predictive = {};
			next->resident = {};
			next->predictiveResident = {};
			next->requested.front() = tile->key;
			next->resident.front() = std::move(tile);
			next->geometryRevision = NextGeometryRevision();
		} else if (active != current->requested.end()) {
			if (existing ? tile->shapes != existing->shapes : !tile->shapes.empty())
				next->geometryRevision = NextGeometryRevision();
			next->resident[std::distance(current->requested.begin(), active)] = std::move(tile);
		} else {
			next->predictiveResident[std::distance(current->predictive.begin(), predictive)] = std::move(tile);
		}
		PublishSnapshot(std::move(next));
		return true;
	}

	bool ResourceGrid::PublishAlphaBake(const AlphaBakeJob& job)
	{
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		if (current->size != job.size || current->wholeCell != job.wholeCell || current->requested.front().scope != job.tile.scope)
			return false;
		for (size_t i = 0; i < current->resident.size(); ++i) {
			const auto& old = current->resident[i];
			if (!old || old->alphaInputs != job.inputs || old->alphaCursor != job.cursor)
				continue;
			if (job.stats.bytes > UINT64_MAX - old->bytes)
				return false;
			PreparationMemoryReservation memory(uint64_t(old->shapes.size() + job.shapes.size()) * sizeof(std::shared_ptr<const Shape>) + sizeof(Tile) + sizeof(Grid));
			if (!memory)
				return false;
			auto tile = std::make_shared<Tile>(*old);
			const size_t replaced = ReplaceBakedShapes(tile->shapes, job.shapes, std::span{ *job.inputs }.subspan(job.cursor, job.processed));
			tile->eligibleShapes += static_cast<uint32_t>(job.shapes.size()) - static_cast<uint32_t>(replaced);
			tile->bytes = tile->bytes - BakedBytes(old->shapes) + BakedBytes(tile->shapes);
			tile->alphaCursor += job.processed;
			auto& a = tile->alphaStats;
			a.completed += job.stats.completed;
			a.reused += job.stats.reused;
			a.transparent += job.stats.transparent;
			a.failed += job.stats.failed;
			a.originalTriangles += job.stats.originalTriangles;
			a.generatedTriangles += job.stats.generatedTriangles;
			a.bytes += job.stats.bytes;
			a.memoryDeferred = job.stats.memoryDeferred;
			if (tile->alphaCursor >= tile->alphaInputs->size()) {
				tile->alphaInputs.reset();
				const bool complete = tile->preparationValidated && tile->enumerationComplete &&
				                      !tile->failedShapes && !tile->unlocalizedRejections && !tile->rejectedLights && !a.failed &&
				                      tile->eligibleShapes == tile->shapes.size();
				if (tile->state == Tile::State::ReadyPartial || tile->state == Tile::State::EmptyPartial)
					tile->state = tile->shapes.empty() && tile->lights.empty() ?
					                  (complete ? Tile::State::Empty : Tile::State::EmptyPartial) :
					                  (complete ? Tile::State::Ready : Tile::State::ReadyPartial);
			}
			auto next = std::make_shared<Grid>(*current);
			next->resident[i] = std::move(tile);
			if (replaced || !job.shapes.empty())
				next->geometryRevision = NextGeometryRevision();
			PublishSnapshot(std::move(next));
			return true;
		}
		return false;
	}

	RuntimeShapePublication ResourceGrid::PublishRuntimeShape(std::shared_ptr<const Shape> shape, const PreparationBounds& bounds, uint32_t expectedScope)
	{
		if (!shape || !shape->identity || shape->positions.empty() || shape->indices.empty() ||
			shape->indices.size() % 3)
			return RuntimeShapePublication::Refused;
		const uint64_t shapeBytes = uint64_t(shape->positions.size()) * sizeof(float3) +
		                            uint64_t(shape->indices.size()) * sizeof(uint32_t) + shape->ShadingBytes();
		if (!shapeBytes || !IsInvertibleTransform3x4(shape->transform))
			return RuntimeShapePublication::Refused;
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		if (!current->requested.front().scope || (expectedScope && current->requested.front().scope != expectedScope))
			return RuntimeShapePublication::Refused;
		const auto key = FindRuntimeTile(*current, bounds);
		if (!key)
			return RuntimeShapePublication::OutsideTiles;
		if (std::ranges::any_of(current->runtimeShapes, [&](const RuntimeShape& item) {
				return item.shape && item.shape->identity == shape->identity;
			}))
			return RuntimeShapePublication::Published;
		auto next = std::make_shared<Grid>(*current);
		if (shape->runtimeObjectKey) {
			std::erase_if(next->runtimeShapes, [&](const RuntimeShape& observed) {
				if (!observed.shape || observed.shape->runtimeObjectKey != shape->runtimeObjectKey)
					return false;
				next->runtimeBytes -= observed.bytes;
				return true;
			});
		}
		if (shapeBytes > UINT64_MAX - next->runtimeBytes)
			return RuntimeShapePublication::Refused;
		next->runtimeShapes.push_back({ *key, std::move(shape), shapeBytes, bounds });
		next->runtimeBytes += shapeBytes;
		next->geometryRevision = NextGeometryRevision();
		PublishSnapshot(std::move(next));
		return RuntimeShapePublication::Published;
	}

	std::shared_ptr<Grid> StageRuntimeUpdates(const Grid& source, std::span<RuntimeUpdate> updates)
	{
		ZoneScopedN("DX12::RuntimeGeometry::StageBatch");
		std::vector<RuntimeShape> additions;
		additions.reserve(updates.size());
		for (auto& update : updates) {
			const auto& shape = update.shape;
			if (!shape)
				continue;
			update.covered = source.preparedGeometryRevision && ContainsPreparedGeometry(source, *shape, &update.covering);
			if (update.covered)
				continue;
			const auto tile = FindRuntimeTile(source, update.bounds);
			update.outside = !tile;
			if (tile) {
				const uint64_t bytes = uint64_t(shape->positions.size()) * sizeof(float3) +
				                       uint64_t(shape->indices.size()) * sizeof(uint32_t) + shape->ShadingBytes();
				additions.push_back({ *tile, shape, bytes, update.bounds });
			}
		}

		std::shared_ptr<Grid> next;
		const auto replaced = [&](const RuntimeShape& item) {
			if (!item.shape)
				return false;
			const auto object = item.shape->casterSource.geometry;
			return std::ranges::any_of(updates, [&](const auto& update) {
				if (!update.shape)
					return false;
				if (update.covered || update.outside)
					return object && update.shape->casterSource.geometry == object;
				const auto key = update.shape->runtimeObjectKey;
				return (key && key == item.shape->runtimeObjectKey) || item.shape->identity == update.shape->identity;
			});
		};
		if (additions.empty() && std::ranges::none_of(source.runtimeShapes, replaced))
			return {};
		next = std::make_shared<Grid>(source);
		std::erase_if(next->runtimeShapes, [&](const auto& item) {
			if (!replaced(item))
				return false;
			next->runtimeBytes -= item.bytes;
			return true;
		});
		for (auto& item : additions) {
			if (item.bytes > UINT64_MAX - next->runtimeBytes)
				throw std::overflow_error("Runtime geometry size overflow");
			next->runtimeBytes += item.bytes;
			next->runtimeShapes.push_back(std::move(item));
		}
		return next;
	}

	bool ResourceGrid::CommitRuntimeUpdates(const std::shared_ptr<const Grid>& source, const std::shared_ptr<Grid>& next)
	{
		std::unique_lock lock(mutex, std::try_to_lock);
		if (!lock || snapshot.load(std::memory_order_acquire) != source)
			return false;
		if (next) {
			next->geometryRevision = NextGeometryRevision();
			snapshot.store(next, std::memory_order_release);
		}
		return true;
	}

	void ResourceGrid::RefreshUnattachedTiles()
	{
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		auto next = std::make_shared<Grid>(*current);
		bool changed = false;
		const auto refresh = [&](auto& tiles) {
			for (auto& tile : tiles) {
				if (!tile || !tile->hasUnattachedCells || tile->state == Tile::State::Preparing ||
					tile->state == Tile::State::Requested || tile->state == Tile::State::Deferred)
					continue;
				auto refreshed = std::make_shared<Tile>(*tile);
				refreshed->state = Tile::State::Requested;
				refreshed->preparationAttempts = 0;
				refreshed->retryAfterQpc = 0;
				tile = std::move(refreshed);
				changed = true;
			}
		};
		refresh(next->resident);
		refresh(next->predictiveResident);
		if (changed)
			PublishSnapshot(std::move(next));
	}

	void ResourceGrid::FlushRetiredCache()
	{
		std::scoped_lock lock(mutex);
		recentTiles.clear();
	}

	void ResourceGrid::ReleaseSpeculativeGeometry()
	{
		std::scoped_lock lock(mutex);
		recentTiles.clear();
		const auto current = snapshot.load(std::memory_order_acquire);
		auto next = std::make_shared<Grid>(*current);
		bool changed = false;
		for (auto& cached : next->predictiveResident) {
			if (!cached || (cached->shapes.empty() && !cached->alphaInputs))
				continue;
			auto deferred = std::make_shared<Tile>(*cached);
			deferred->shapes.clear();
			deferred->alphaInputs.reset();
			deferred->alphaCursor = 0;
			deferred->alphaStats = {};
			deferred->bytes = 0;
			deferred->state = Tile::State::Deferred;
			cached = std::move(deferred);
			changed = true;
		}
		if (changed)
			PublishSnapshot(std::move(next));
	}

	void ResourceGrid::Clear()
	{
		std::scoped_lock lock(mutex);
		pending.clear();
		recentTiles.clear();
		previousScope = previousSize = 0;
		movementX = movementY = 0;
		const auto current = snapshot.load(std::memory_order_acquire);
		auto next = std::make_shared<Grid>();
		next->geometryRevision = NextGeometryRevision();
		PublishSnapshot(std::move(next));
	}

	void ResourceGrid::MergePrepared(const Grid& source)
	{
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		if (!pending.empty() || !source.requested.front().scope || source.requested.front().scope != current->requested.front().scope || source.size != current->size)
			return;
		const auto ready = [](const auto& tile) {
			return tile && tile->preparationValidated && (tile->state == Tile::State::Ready || tile->state == Tile::State::ReadyPartial || tile->state == Tile::State::Empty || tile->state == Tile::State::EmptyPartial);
		};
		auto next = std::make_shared<Grid>(*current);
		if (source.wholeCell && ready(source.resident.front())) {
			auto tile = std::make_shared<Tile>(*source.resident.front());
			tile->key = current->requested.front();
			next->wholeCell = true;
			next->requested = {};
			next->predictive = {};
			next->resident = {};
			next->predictiveResident = {};
			next->requested.front() = tile->key;
			next->resident.front() = std::move(tile);
		} else if (!source.wholeCell && !current->wholeCell) {
			const auto find = [&](SubcellKey key) -> std::shared_ptr<const Tile> {
				for (const auto& tile : source.resident)
					if (ready(tile) && tile->key == key)
						return tile;
				for (const auto& tile : source.predictiveResident)
					if (ready(tile) && tile->key == key)
						return tile;
				return {};
			};
			const auto merge = [&](const auto& keys, auto& tiles) {
				for (size_t i = 0; i < keys.size(); ++i) {
					if (auto tile = find(keys[i])) {
						tiles[i] = std::move(tile);
					}
				}
			};
			merge(next->requested, next->resident);
			merge(next->predictive, next->predictiveResident);
		} else {
			return;
		}
		const bool sameTarget = next->wholeCell == source.wholeCell && (source.wholeCell || next->requested == source.requested);
		bool sameGeometry = sameTarget && next->runtimeShapes.empty() && source.runtimeShapes.empty();
		for (size_t i = 0; sameGeometry && i < next->resident.size(); ++i) {
			const auto& left = next->resident[i];
			const auto& right = source.resident[i];
			sameGeometry = left && right ? left->shapes == right->shapes :
			                               (!left || left->shapes.empty()) && (!right || right->shapes.empty());
		}
		next->geometryRevision = sameGeometry ? source.geometryRevision : NextGeometryRevision();
		PublishSnapshot(std::move(next));
	}

	bool ResourceGrid::RemoveRuntimeShape(uintptr_t object, uint32_t scope, uint64_t expectedPreparedRevision)
	{
		std::scoped_lock lock(mutex);
		const auto current = snapshot.load(std::memory_order_acquire);
		if (!scope || current->requested.front().scope != scope ||
			(expectedPreparedRevision && current->preparedGeometryRevision != expectedPreparedRevision))
			return false;
		if (!object || std::ranges::none_of(current->runtimeShapes, [object](const auto& item) {
				return item.shape && item.shape->casterSource.geometry == object;
			}))
			return true;
		auto next = std::make_shared<Grid>(*current);
		std::erase_if(next->runtimeShapes, [&](const auto& item) {
			if (!item.shape || item.shape->casterSource.geometry != object)
				return false;
			next->runtimeBytes -= item.bytes;
			return true;
		});
		next->geometryRevision = NextGeometryRevision();
		PublishSnapshot(std::move(next));
		return true;
	}

	void ResourceGrid::EvictPlacements(std::span<const ReferencePlacement> stale)
	{
		if (stale.empty())
			return;
		std::scoped_lock lock(mutex);
		auto next = std::make_shared<Grid>(*snapshot.load(std::memory_order_acquire));
		const auto isStale = [&](const auto& shape) { return shape && shape->source.formID && std::ranges::contains(stale, shape->source); };
		const auto hasStaleAlpha = [&](const Tile& tile) {
			return tile.alphaInputs && std::ranges::any_of(std::span{ *tile.alphaInputs }.subspan(tile.alphaCursor),
										   [&](const auto& input) { return std::ranges::contains(stale, input.source); });
		};
		std::erase_if(recentTiles, [&](const auto& tile) {
			return tile && (std::ranges::any_of(tile->shapes, isStale) || hasStaleAlpha(*tile));
		});
		const auto evict = [&](auto& tiles) {
			bool changed = false;
			for (auto& tile : tiles) {
				if (!tile)
					continue;
				bool refresh = hasStaleAlpha(*tile);
				if (!refresh && std::ranges::none_of(tile->shapes, isStale))
					continue;
				auto kept = std::make_shared<Tile>(*tile);
				std::erase_if(kept->shapes, [&](const auto& shape) {
					if (!isStale(shape))
						return false;
					refresh |= shape->alphaBaked || bool(shape->source.switchPath);
					kept->bytes -= std::min(kept->bytes, uint64_t(shape->positions.size()) * sizeof(float3) +
															 uint64_t(shape->indices.size()) * sizeof(uint32_t) + shape->ShadingBytes());
					kept->eligibleShapes -= std::min(kept->eligibleShapes, 1u);
					return true;
				});
				if (refresh) {
					kept->alphaInputs.reset();
					kept->alphaCursor = 0;
					kept->alphaStats = {};
					// Wait, because the object is probably still moving.
					kept->state = Tile::State::RetryWaiting;
					kept->preparationAttempts = 0;
					kept->retryAfterQpc = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(),
						kept->evictedBefore ? kSecondRetryDelayMs : kFirstRetryDelayMs);
					kept->evictedBefore = true;
					kept->failureReason.clear();
				} else if (kept->shapes.empty() && kept->lights.empty() && !kept->alphaInputs) {
					if (kept->state == Tile::State::Ready)
						kept->state = Tile::State::Empty;
					else if (kept->state == Tile::State::ReadyPartial)
						kept->state = Tile::State::EmptyPartial;
				}
				tile = std::move(kept);
				changed = true;
			}
			return changed;
		};
		const auto runtimeRemoved = std::erase_if(next->runtimeShapes, [&](const auto& observed) {
			if (!isStale(observed.shape))
				return false;
			next->runtimeBytes -= observed.bytes;
			return true;
		});
		const bool residentChanged = evict(next->resident) || runtimeRemoved != 0;
		if (!evict(next->predictiveResident) && !residentChanged)
			return;
		if (residentChanged)
			next->geometryRevision = NextGeometryRevision();
		PublishSnapshot(std::move(next));
	}

	void ResourceGrid::DiscardRuntimeShapes()
	{
		std::scoped_lock lock(mutex);
		previousScope = 0;
		movementX = movementY = 0;
		const auto current = snapshot.load(std::memory_order_acquire);
		if (current->runtimeShapes.empty())
			return;
		auto next = std::make_shared<Grid>(*current);
		next->runtimeShapes.clear();
		next->runtimeBytes = 0;
		next->geometryRevision = NextGeometryRevision();
		PublishSnapshot(std::move(next));
	}

	void ResourceGrid::CancelPending(std::optional<SubcellKey> key)
	{
		std::scoped_lock lock(mutex);
		if (pending.empty() || (key && !std::ranges::contains(pending, *key)))
			return;
		const auto current = snapshot.load(std::memory_order_acquire);
		auto next = std::make_shared<Grid>(*current);
		const auto reset = [&](SubcellKey canceled, auto& keys, auto& resident) {
			const auto found = std::ranges::find(keys, canceled);
			if (found == keys.end())
				return;
			const auto i = size_t(std::distance(keys.begin(), found));
			if (resident[i] && resident[i]->state == Tile::State::Preparing) {
				auto tile = std::make_shared<Tile>(*resident[i]);
				tile->state = Tile::State::Requested;
				resident[i] = std::move(tile);
			}
		};
		std::erase_if(pending, [&](SubcellKey canceled) {
			if (key && *key != canceled)
				return false;
			reset(canceled, next->requested, next->resident);
			reset(canceled, next->predictive, next->predictiveResident);
			return true;
		});
		PublishSnapshot(std::move(next));
	}
}

namespace
{
	struct SubcellMapStyle
	{
		static constexpr ImU32 waiting = ThemeManager::Constants::DX12_SUBCELL_WAITING;
		static constexpr ImU32 activeReady = ThemeManager::Constants::DX12_SUBCELL_ACTIVE_READY;
		static constexpr ImU32 predictiveReady = ThemeManager::Constants::DX12_SUBCELL_PREDICTIVE_READY;
		static constexpr ImU32 activePartial = ThemeManager::Constants::DX12_SUBCELL_ACTIVE_PARTIAL;
		static constexpr ImU32 predictivePartial = ThemeManager::Constants::DX12_SUBCELL_PREDICTIVE_PARTIAL;
		static constexpr ImU32 preparing = ThemeManager::Constants::DX12_SUBCELL_PREPARING;
		static constexpr ImU32 retryWaiting = ThemeManager::Constants::DX12_SUBCELL_RETRY_WAITING;
		static constexpr ImU32 skipped = ThemeManager::Constants::DX12_SUBCELL_SKIPPED;
		static constexpr ImU32 activeOutline = ThemeManager::Constants::DX12_SUBCELL_ACTIVE_OUTLINE;
		static constexpr ImU32 predictiveOutline = ThemeManager::Constants::DX12_SUBCELL_PREDICTIVE_OUTLINE;
		static constexpr ImU32 partialStripe = ThemeManager::Constants::DX12_SUBCELL_PARTIAL_STRIPE;
		static constexpr ImU32 playerFill = ThemeManager::Constants::DX12_SUBCELL_PLAYER_FILL;
		static constexpr ImU32 playerOutline = ThemeManager::Constants::DX12_SUBCELL_PLAYER_OUTLINE;
		static constexpr ImVec4 activeLegend = ThemeManager::Constants::DX12_SUBCELL_ACTIVE_LEGEND;
		static constexpr ImVec4 predictiveLegend = ThemeManager::Constants::DX12_SUBCELL_PREDICTIVE_LEGEND;
		static constexpr ImVec4 retryLegend = ThemeManager::Constants::DX12_SUBCELL_RETRY_LEGEND;
		static constexpr ImVec4 statsHeading = ThemeManager::Constants::DX12_SUBCELL_STATS_HEADING;
		static constexpr float minPitch = ThemeManager::Constants::DX12_SUBCELL_MIN_PITCH;
		static constexpr float maxPitch = ThemeManager::Constants::DX12_SUBCELL_MAX_PITCH;
		static constexpr float gap = ThemeManager::Constants::DX12_SUBCELL_GAP;
		static constexpr float rounding = ThemeManager::Constants::DX12_SUBCELL_ROUNDING;
		static constexpr float activeOutlineWidth = ThemeManager::Constants::DX12_SUBCELL_ACTIVE_OUTLINE_WIDTH;
		static constexpr float predictiveOutlineWidth = ThemeManager::Constants::DX12_SUBCELL_PREDICTIVE_OUTLINE_WIDTH;
		static constexpr float stripeInset = ThemeManager::Constants::DX12_SUBCELL_STRIPE_INSET;
		static constexpr float stripeWidth = ThemeManager::Constants::DX12_SUBCELL_STRIPE_WIDTH;
		static constexpr float playerRadius = ThemeManager::Constants::DX12_SUBCELL_PLAYER_RADIUS;
		static constexpr float playerOutlineWidth = ThemeManager::Constants::DX12_SUBCELL_PLAYER_OUTLINE_WIDTH;
		static constexpr float twoColumnMinWidth = ThemeManager::Constants::DX12_SUBCELL_TWO_COLUMN_MIN_WIDTH;
		static constexpr float mapColumnWidth = ThemeManager::Constants::DX12_SUBCELL_MAP_COLUMN_WIDTH;
	};

	const char* TileStatus(const std::shared_ptr<const DX12::Tile>& tile)
	{
		using State = DX12::Tile::State;
		using Label = const char* (*)();
		static constexpr auto labels = [] {
			std::array<Label, magic_enum::enum_count<State>()> result{};
			result[*magic_enum::enum_index(State::Requested)] = [] { return T("menu.dx12.resources.status.not_processed", "Not processed"); };
			result[*magic_enum::enum_index(State::Preparing)] = [] { return T("menu.dx12.resources.status.processing", "Processing"); };
			result[*magic_enum::enum_index(State::Ready)] = [] { return T("menu.dx12.resources.status.loaded", "Loaded"); };
			result[*magic_enum::enum_index(State::Empty)] = [] { return T("menu.dx12.resources.status.empty", "Confirmed empty"); };
			result[*magic_enum::enum_index(State::EmptyPartial)] = [] { return T("menu.dx12.resources.status.empty_partial", "No prepared content (incomplete coverage)"); };
			result[*magic_enum::enum_index(State::ReadyPartial)] = [] { return T("menu.dx12.resources.status.partially_loaded", "Partially loaded"); };
			result[*magic_enum::enum_index(State::RetryWaiting)] = [] { return T("menu.dx12.resources.status.retry_pending", "Failed (retry pending)"); };
			result[*magic_enum::enum_index(State::Incomplete)] = [] { return T("menu.dx12.resources.status.retry_exhausted", "Skipped (retry exhausted)"); };
			result[*magic_enum::enum_index(State::Deferred)] = [] { return T("menu.dx12.resources.status.predictive_budget", "Skipped (predictive budget)"); };
			return result;
		}();
		static_assert(std::ranges::all_of(labels, [](Label label) { return label != nullptr; }));
		if (tile && tile->memoryDeferred)
			return T("menu.dx12.resources.status.memory_deferred", "Memory budget deferred (retry pending)");
		const auto index = magic_enum::enum_index(tile ? tile->state : State::Requested);
		return index ? labels[*index]() : T("menu.dx12.resources.status.unknown", "Unknown");
	}

	ImU32 TileColor(const std::shared_ptr<const DX12::Tile>& tile, bool active)
	{
		if (!tile)
			return SubcellMapStyle::waiting;
		switch (tile->state) {
		case DX12::Tile::State::Ready:
			return active ? SubcellMapStyle::activeReady : SubcellMapStyle::predictiveReady;
		case DX12::Tile::State::ReadyPartial:
			return active ? SubcellMapStyle::activePartial : SubcellMapStyle::predictivePartial;
		case DX12::Tile::State::Empty:
		case DX12::Tile::State::EmptyPartial:
			return SubcellMapStyle::waiting;
		case DX12::Tile::State::Preparing:
			return SubcellMapStyle::preparing;
		case DX12::Tile::State::RetryWaiting:
			return SubcellMapStyle::retryWaiting;
		case DX12::Tile::State::Deferred:
		case DX12::Tile::State::Incomplete:
			return SubcellMapStyle::skipped;
		case DX12::Tile::State::Requested:
			return SubcellMapStyle::waiting;
		}
		return SubcellMapStyle::waiting;
	}

	std::shared_ptr<const DX12::Tile> FindTile(
		const DX12::Grid& grid, DX12::SubcellKey key, bool active)
	{
		if (active) {
			for (size_t i = 0; i < DX12::kGridCapacity; ++i)
				if (grid.requested[i] == key)
					return grid.resident[i];
		} else {
			for (size_t i = 0; i < DX12::kPredictiveCapacity; ++i)
				if (grid.predictive[i] == key)
					return grid.predictiveResident[i];
		}
		return {};
	}

	DX12Native::VideoMemoryBudget::Snapshot QueryGeometryVideoBudget()
	{
		if (auto* device = globals::d3d::device) {
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			winrt::com_ptr<IDXGIAdapter> adapter;
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) &&
				SUCCEEDED(dxgiDevice->GetAdapter(adapter.put()))) {
				const auto adapter3 = adapter.try_as<IDXGIAdapter3>();
				return DX12Native::VideoMemoryBudget::QueryAdapter(adapter3.get(), 0);
			}
		}
		return {};
	}

	void DrawGeometryMemoryBudget()
	{
		const auto budget = QueryGeometryVideoBudget();
		if (budget.localBudget) {
			constexpr double mib = double(DX12Native::VideoMemoryBudget::kMiB);
			ImGui::Text(T("menu.dx12.resources.dxgi_budget", "DXGI local memory: %.1f / %.1f MiB"),
				double(budget.localUsage) / mib, double(budget.localBudget) / mib);
			ImGui::ProgressBar(float(std::min(1.0, double(budget.localUsage) / double(budget.localBudget))));
			ImGui::Text(T("menu.dx12.resources.dxgi_headroom", "Available after reserve: %.1f MiB"),
				double(budget.effectiveBytes) / mib);
		}
		ImGui::Text(T("menu.dx12.resources.cpu_headroom", "Available preparation memory: %.1f MiB"),
			double(DX12::AvailablePreparationMemory()) / (1024.0 * 1024.0));
	}

	void DrawWholeCellMap(const std::shared_ptr<const DX12::Tile>& tile)
	{
		const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
		const float side = std::min(available, SubcellMapStyle::maxPitch * DX12::kPredictiveDiameter - SubcellMapStyle::gap);
		const auto origin = ImGui::GetCursorScreenPos();
		const ImVec2 p0{ origin.x + (available - side) * 0.5f, origin.y };
		const ImVec2 p1{ p0.x + side, p0.y + side };
		auto* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p0, p1, TileColor(tile, true), SubcellMapStyle::rounding);
		draw->AddRect(p0, p1, SubcellMapStyle::activeOutline, SubcellMapStyle::rounding, 0, SubcellMapStyle::activeOutlineWidth);
		if (tile && (tile->state == DX12::Tile::State::ReadyPartial || tile->state == DX12::Tile::State::EmptyPartial))
			draw->AddLine(ImVec2(p0.x + SubcellMapStyle::stripeInset, p1.y - SubcellMapStyle::stripeInset),
				ImVec2(p1.x - SubcellMapStyle::stripeInset, p0.y + SubcellMapStyle::stripeInset),
				SubcellMapStyle::partialStripe, SubcellMapStyle::stripeWidth);
		if (tile && tile->state == DX12::Tile::State::Empty) {
			const ImVec2 center{ (p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f };
			draw->AddCircle(center, SubcellMapStyle::playerRadius, SubcellMapStyle::playerOutline);
		}
		ImGui::Dummy(ImVec2(available, side));
		if (ImGui::IsItemHovered()) {
			const auto mouse = ImGui::GetIO().MousePos;
			if (mouse.x >= p0.x && mouse.x <= p1.x) {
				ImGui::BeginTooltip();
				ImGui::TextUnformatted(TileStatus(tile));
				if (tile) {
					ImGui::Text(T("menu.dx12.resources.whole_cell_counts", "Shapes: %zu | Lights: %zu"), tile->shapes.size(), tile->lights.size());
				}
				ImGui::EndTooltip();
			}
		}
	}

	void DrawSubcellMap(const DX12::Grid& grid)
	{
		const auto center = grid.requested.front();
		const float available = std::max(1.0f, ImGui::GetContentRegionAvail().x);
		const float pitch = std::clamp((available - SubcellMapStyle::gap) / DX12::kPredictiveDiameter,
			SubcellMapStyle::minPitch, SubcellMapStyle::maxPitch);
		const float side = pitch - SubcellMapStyle::gap;
		const float total = pitch * DX12::kPredictiveDiameter;
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float left = origin.x + std::max(0.0f, (available - total) * 0.5f);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		for (int row = 0; row < DX12::kPredictiveDiameter; ++row) {
			for (int col = 0; col < DX12::kPredictiveDiameter; ++col) {
				const int dx = col - DX12::kPredictiveRadius, dy = DX12::kPredictiveRadius - row;
				const bool active = std::max(std::abs(dx), std::abs(dy)) <= DX12::kGridRadius;
				const DX12::SubcellKey key{ center.scope, center.x + dx, center.y + dy };
				const auto tile = center.scope ? FindTile(grid, key, active) : nullptr;
				const ImVec2 p0{ left + col * pitch, origin.y + row * pitch };
				const ImVec2 p1{ p0.x + side, p0.y + side };
				draw->AddRectFilled(p0, p1, TileColor(tile, active), SubcellMapStyle::rounding);
				draw->AddRect(p0, p1, active ? SubcellMapStyle::activeOutline : SubcellMapStyle::predictiveOutline, SubcellMapStyle::rounding, 0,
					active ? SubcellMapStyle::activeOutlineWidth : SubcellMapStyle::predictiveOutlineWidth);
				if (tile && (tile->state == DX12::Tile::State::ReadyPartial || tile->state == DX12::Tile::State::EmptyPartial)) {
					draw->AddLine(ImVec2(p0.x + SubcellMapStyle::stripeInset, p1.y - SubcellMapStyle::stripeInset),
						ImVec2(p1.x - SubcellMapStyle::stripeInset, p0.y + SubcellMapStyle::stripeInset), SubcellMapStyle::partialStripe, SubcellMapStyle::stripeWidth);
				}
				if (tile && tile->state == DX12::Tile::State::Empty) {
					const ImVec2 marker{ (p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f };
					draw->AddCircle(marker, SubcellMapStyle::playerRadius, SubcellMapStyle::playerOutline);
				}
				if (col == DX12::kPredictiveRadius && row == DX12::kPredictiveRadius) {
					const ImVec2 marker{ (p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f };
					draw->AddCircleFilled(marker, SubcellMapStyle::playerRadius, SubcellMapStyle::playerFill);
					draw->AddCircle(marker, SubcellMapStyle::playerRadius, SubcellMapStyle::playerOutline, 0, SubcellMapStyle::playerOutlineWidth);
				}
			}
		}
		ImGui::Dummy(ImVec2(available, total));
		if (center.scope && ImGui::IsItemHovered()) {
			const ImVec2 mouse = ImGui::GetIO().MousePos;
			const int col = int((mouse.x - left) / pitch);
			const int row = int((mouse.y - origin.y) / pitch);
			if (mouse.x >= left && mouse.y >= origin.y && col >= 0 && col < DX12::kPredictiveDiameter && row >= 0 && row < DX12::kPredictiveDiameter) {
				const int dx = col - DX12::kPredictiveRadius, dy = DX12::kPredictiveRadius - row;
				const bool active = std::max(std::abs(dx), std::abs(dy)) <= DX12::kGridRadius;
				const DX12::SubcellKey key{ center.scope, center.x + dx, center.y + dy };
				const auto tile = FindTile(grid, key, active);
				ImGui::BeginTooltip();
				ImGui::Text(T("menu.dx12.resources.tooltip.subcell", "%s subcell (%lld, %lld): %s"), active ? T("menu.dx12.resources.active", "Active") : T("menu.dx12.resources.predictive", "Predictive"),
					static_cast<long long>(key.x), static_cast<long long>(key.y), TileStatus(tile));
				if (tile && tile->preparationAttempts)
					ImGui::Text("%s", tile->preparationValidated ? T("menu.dx12.resources.publication_valid", "Native preparation: valid") : T("menu.dx12.resources.publication_invalid", "Native preparation: invalid"));
				if (tile && tile->preparationAttempts)
					ImGui::Text(T("menu.dx12.resources.tooltip.attempts", "Attempts: %u / %u"), unsigned(tile->preparationAttempts), DX12::kPreparationAttemptLimit);
				if (tile) {
					ImGui::Text(T("menu.dx12.resources.whole_cell_counts", "Shapes: %zu | Lights: %zu"), tile->shapes.size(), tile->lights.size());
					if (globals::state && globals::state->IsDeveloperMode())
						ImGui::Text(T("menu.dx12.resources.rejection_counts", "Eligible: %u | local rejection events: %u | rejected lights: %u"), tile->eligibleShapes, tile->failedShapes, tile->rejectedLights);
					if (globals::state && globals::state->IsDeveloperMode() && tile->unlocalizedRejections)
						ImGui::Text(T("menu.dx12.resources.unlocalized", "Unlocalized rejection events: %u"), tile->unlocalizedRejections);
				}
				if (tile && (tile->nifSources || tile->missingShapes))
					ImGui::Text(T("menu.dx12.resources.tooltip.nif_sources", "NIF sources: %zu | Missing shape references: %zu"),
						size_t(tile->nifSources), size_t(tile->missingShapes));
				if (tile && !tile->failureReason.empty())
					ImGui::TextWrapped(T("menu.dx12.resources.tooltip.last_reason", "Last reason: %s"), DX12::LocalizePrepText(tile->failureReason));
				if (tile && globals::state && globals::state->IsDeveloperMode())
					for (const auto& [reason, count] : tile->rejectionReasons)
						ImGui::Text("%s: %u", DX12::LocalizePrepText(reason), count);
				ImGui::EndTooltip();
			}
		}
	}
}

bool DX12Resources::IsActive() const
{
	return globals::features::dx12Control.IsActive() && !globals::game::isVR;
}

DX12Resources::DX12Resources() = default;

DX12Resources::~DX12Resources() = default;

void DX12Resources::DataLoaded()
{
	if (!IsActive())
		return;
	if (globals::game::player)
		globals::game::player->AsPositionPlayerEventSource()->AddEventSink(this);
	if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
		events->AddEventSink<RE::TESObjectLoadedEvent>(this);
		events->AddEventSink<RE::TESFormDeleteEvent>(this);
	}
}

void DX12Resources::InvalidateCapturedReference(uint32_t formID)
{
	const auto invalidate = [formID](const auto& watch) {
		if (watch && DX12::CaptureAffected(watch->sortedReferences, formID))
			watch->invalidated->store(true, std::memory_order_release);
	};
	invalidate(captureWatch.load(std::memory_order_acquire));
	if (hasSubmittedCaptureWatches.load(std::memory_order_acquire)) {
		std::scoped_lock lock(submittedCaptureMutex);
		for (const auto& entry : submittedCaptureWatches)
			invalidate(entry.second);
	}
}

void DX12Resources::TrackSubmittedCapture(DX12::SubcellKey key, std::shared_ptr<const CaptureWatch> watch)
{
	if (!watch)
		return;
	std::scoped_lock lock(submittedCaptureMutex);
	submittedCaptureWatches.emplace_back(key, std::move(watch));
	hasSubmittedCaptureWatches.store(true, std::memory_order_release);
}

bool DX12Resources::SubmittedCaptureInvalidated(DX12::SubcellKey key, bool consume)
{
	if (!hasSubmittedCaptureWatches.load(std::memory_order_acquire))
		return false;
	std::scoped_lock lock(submittedCaptureMutex);
	const auto found = std::ranges::find_if(submittedCaptureWatches, [&](const auto& entry) { return entry.first == key; });
	if (found == submittedCaptureWatches.end())
		return false;
	const bool invalidated = found->second->invalidated->load(std::memory_order_acquire);
	if (consume) {
		submittedCaptureWatches.erase(found);
		hasSubmittedCaptureWatches.store(!submittedCaptureWatches.empty(), std::memory_order_release);
	}
	return invalidated;
}

void DX12Resources::ClearSubmittedCaptureWatches()
{
	std::scoped_lock lock(submittedCaptureMutex);
	submittedCaptureWatches.clear();
	hasSubmittedCaptureWatches.store(false, std::memory_order_release);
}

bool DX12Resources::CaptureInvalidated() const
{
	const auto watch = captureWatch.load(std::memory_order_acquire);
	return watch && watch->invalidated->load(std::memory_order_acquire);
}

RE::BSEventNotifyControl DX12Resources::ProcessEvent(const RE::TESObjectLoadedEvent* event,
	RE::BSTEventSource<RE::TESObjectLoadedEvent>*)
{
	if (event) {
		if (!event->loaded)
			ShadowCasterManager::InvalidateEngineShadowBatches();
		DX12::WorkloadBudget().InvalidateObservations();
		InvalidateCapturedReference(event->formID);
	}
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl DX12Resources::ProcessEvent(const RE::TESFormDeleteEvent* event,
	RE::BSTEventSource<RE::TESFormDeleteEvent>*)
{
	if (event) {
		ShadowCasterManager::InvalidateEngineShadowBatches();
		DX12::WorkloadBudget().InvalidateObservations();
		InvalidateCapturedReference(event->formID);
	}
	return RE::BSEventNotifyControl::kContinue;
}

std::optional<DX12Resources::LoadingDestination> DX12Resources::CaptureLoadingDestination()
{
	const auto* player = globals::game::player;
	if (!player || globals::game::isVR)
		return std::nullopt;
	const auto& target = player->GetPlayerRuntimeData().queuedTargetLoc;
	if (!target.isValid || !std::isfinite(target.location.x) || !std::isfinite(target.location.y) ||
		!std::isfinite(target.location.z))
		return std::nullopt;
	const bool interior = target.interior && target.interior->IsInteriorCell();
	const auto* source = interior ? static_cast<const RE::TESForm*>(target.interior) :
	                                static_cast<const RE::TESForm*>(target.world);
	if (!source || !source->GetFormID())
		return std::nullopt;
	return LoadingDestination{ source->GetFormID(), !interior,
		{ target.location.x, target.location.y, target.location.z } };
}

RE::BSEventNotifyControl DX12Resources::ProcessEvent(const RE::PositionPlayerEvent* event,
	RE::BSTEventSource<RE::PositionPlayerEvent>*)
{
	if (!event || !IsActive())
		return RE::BSEventNotifyControl::kContinue;
	using Event = RE::PositionPlayerEvent::EVENT_TYPE;
	if (event->type == Event::kPre) {
		queuedDestination = CaptureLoadingDestination();
		if (loadingActive.load(std::memory_order_acquire) && queuedDestination) {
			loadingDestination.store(std::make_shared<const LoadingDestination>(*queuedDestination), std::memory_order_release);
			loadingSerial.fetch_add(1, std::memory_order_acq_rel);
		}
	} else if (event->type == Event::kFinish) {
		queuedDestination.reset();
	}
	return RE::BSEventNotifyControl::kContinue;
}

void DX12Resources::OnLoadingMenuEvent(bool opening)
{
	if (opening && IsActive()) {
		auto destination = CaptureLoadingDestination();
		if (!destination)
			destination = queuedDestination;
		queuedDestination.reset();
		loadingDestination.store(destination ? std::make_shared<const LoadingDestination>(*destination) : nullptr,
			std::memory_order_release);
		loadingSerial.fetch_add(1, std::memory_order_acq_rel);
		loadingActive.store(true, std::memory_order_release);
	} else {
		loadingActive.store(false, std::memory_order_release);
		loadingDestination.store(nullptr, std::memory_order_release);
		queuedDestination.reset();
	}
}

void DX12Resources::CancelPreparationWork()
{
	sceneCapture.reset();
	sceneCaptureMeshes.reset();
	sceneCaptureMeshScope = 0;
	captureWatch.store(nullptr, std::memory_order_release);
	ClearSubmittedCaptureWatches();
	workerRestarts = 0;
	workerUnavailable = false;
	if (worker) {
		worker->Cancel();
		worker->DrainRetiredObjects();
	}
	if (grid)
		grid->CancelPending();
	if (loadingGrid)
		loadingGrid->CancelPending();
	inFlight.clear();
	consolidationInFlight.reset();
	inFlightSize = 0;
}

void DX12Resources::OnSceneTransitionReset(bool opening)
{
	if (!opening || (!preparationActive && !loadingGrid && !worker))
		return;
	runtimePublicationEnabled.store(false, std::memory_order_release);
	CancelPreparationWork();
	alphaJob.reset();
	alphaCache.reset();
	alphaScope = 0;
	alphaRetryAfter = 0;
	if (preparationActive)
		grid->DiscardRuntimeShapes();
	loadingGrid.reset();
	loadingGridSerial = 0;
	loadingConsolidationAttemptScope = 0;
}

void DX12Resources::ResetPreparation()
{
	if (!grid)
		return;
	lastPreparationFrame = UINT32_MAX;
	lastPreparationCell = 0;
	runtimePublicationEnabled.store(false, std::memory_order_release);
	if (!preparationActive && !loadingGrid && inFlight.empty())
		return;
	CancelPreparationWork();
	loadingGrid.reset();
	loadingGridSerial = 0;
	loadingConsolidationAttemptScope = 0;
	consolidationAttemptScope = 0;
	liveConsolidationRetry = {};
	loadingConsolidationRetry = {};
	deferredWholeRevision = UINT64_MAX;
	consolidationStatus.store(nullptr, std::memory_order_release);
	alphaJob.reset();
	alphaCache.reset();
	alphaScope = 0;
	alphaRetryAfter = 0;
	grid->Clear();
	preparationActive = false;
	lastVisitedCell = previousVisitedCell = distinctTransitions = 0;
	lastExteriorGridX = lastExteriorGridY = std::numeric_limits<int32_t>::min();
	latestPublication.store(nullptr, std::memory_order_release);
	generationStats.store(std::make_shared<const DX12::PreparationStats>(), std::memory_order_release);
}

void DX12Resources::SuspendPreparation()
{
	if (preparationSuspended)
		return;
	preparationSuspended = true;
	ResetPreparation();
	globals::features::dx12NativeScene().OnRuntimeDisabled();
}

void DX12Resources::DrawSettings()
{
	int index = int(std::ranges::find(DX12::kSubcellSizes, settings.SubcellSize) - DX12::kSubcellSizes.begin());
	if (index >= int(DX12::kSubcellSizes.size()))
		index = 0;
	static const auto labels = [] {
		std::array<std::string, DX12::kSubcellSizes.size()> result{};
		for (size_t i = 0; i < result.size(); ++i)
			result[i] = std::to_string(DX12::kSubcellSizes[i]);
		return result;
	}();
	std::array<const char*, DX12::kSubcellSizes.size()> labelPointers{};
	for (size_t i = 0; i < labels.size(); ++i)
		labelPointers[i] = labels[i].c_str();
	if (ImGui::Combo(T("menu.dx12.resources.subcell_size", "Subcell size (game units)"), &index, labelPointers.data(), int(labelPointers.size()))) {
		const uint32_t selected = DX12::kSubcellSizes[index];
		if (settings.SubcellSize != selected) {
			settings.SubcellSize = selected;
			ResetPreparation();
		}
	}

	if (ImGui::Checkbox(T("menu.dx12.resources.consolidate_interior", "Consolidate interior cells"), &settings.ConsolidateInterior))
		ResetPreparation();
}

void DX12Resources::DrawDevResourceStatus()
{
	if (!grid)
		return;
	if (!globals::state || !globals::state->IsDeveloperMode())
		return;
	if (preparationSuspended) {
		ImGui::TextDisabled("%s", T("menu.dx12.resources.suspended", "Native scene preparation suspended."));
		return;
	}
	if (const auto status = latestPublication.load(std::memory_order_acquire)) {
		const char* label = status->state == PublicationState::Valid ?
		                        T("menu.dx12.resources.publication_valid", "Native preparation: valid") :
		                        T("menu.dx12.resources.publication_invalid", "Native preparation: invalid");
		ImGui::TextUnformatted(label);
		ImGui::Text(T("menu.dx12.resources.latest_request", "Latest request: %s | scope %08X | (%lld, %lld)"),
			status->wholeCell  ? T("menu.dx12.resources.whole_cell", "Whole-cell residency (subdivisions bypassed)") :
			status->predictive ? T("menu.dx12.resources.predictive", "Predictive") :
								 T("menu.dx12.resources.active", "Active"),
			status->key.scope, static_cast<long long>(status->key.x), static_cast<long long>(status->key.y));
		if (!status->detail.empty())
			ImGui::TextWrapped("%s", DX12::LocalizePrepText(status->detail));
	} else {
		ImGui::TextDisabled("%s", T("menu.dx12.resources.publication_pending", "Native preparation: not received"));
	}
	const auto snapshot = GetGrid();
	if (snapshot) {
		DX12::AlphaBakeStats a;
		for (const auto& tile : snapshot->resident) {
			if (!tile)
				continue;
			const auto& b = tile->alphaStats;
			a.discovered += b.discovered;
			a.completed += b.completed;
			a.reused += b.reused;
			a.transparent += b.transparent;
			a.failed += b.failed;
			a.originalTriangles += b.originalTriangles;
			a.generatedTriangles += b.generatedTriangles;
			a.bytes += b.bytes;
			a.memoryDeferred |= b.memoryDeferred;
		}
		if (a.discovered) {
			ImGui::SeparatorText(T("menu.dx12.resources.alpha_bake", "Alpha geometry baking"));
			ImGui::Text(T("menu.dx12.resources.alpha_bake_counts", "Discovered: %llu | Pending: %llu | Completed: %llu"),
				static_cast<unsigned long long>(a.discovered), static_cast<unsigned long long>(a.discovered - a.completed - a.failed),
				static_cast<unsigned long long>(a.completed));
			ImGui::Text(T("menu.dx12.resources.alpha_bake_results", "Reused: %llu | Transparent: %llu | Failed: %llu"),
				static_cast<unsigned long long>(a.reused), static_cast<unsigned long long>(a.transparent), static_cast<unsigned long long>(a.failed));
			ImGui::Text(T("menu.dx12.resources.alpha_bake_triangles", "Triangles: %llu -> %llu (%.2fx) | CPU geometry: %.1f MiB"),
				static_cast<unsigned long long>(a.originalTriangles), static_cast<unsigned long long>(a.generatedTriangles),
				a.originalTriangles ? double(a.generatedTriangles) / double(a.originalTriangles) : 0.0, double(a.bytes) / (1024.0 * 1024.0));
			if (const auto scene = globals::features::dx12NativeScene().GetPublishedScene(); scene && scene->scope == snapshot->requested.front().scope)
				ImGui::Text(T("menu.dx12.resources.alpha_bake_gpu", "Published alpha instances: %u | BLAS: %u | Shared BLAS allocations: %.2f MiB"),
					scene->alphaInstances, scene->alphaUniqueBlas, double(scene->alphaBlasBytes) / (1024.0 * 1024.0));
			if (a.memoryDeferred)
				ImGui::TextUnformatted(T("menu.dx12.resources.status.memory_deferred", "Memory budget deferred (retry pending)"));
		}
	}
	if (snapshot) {
		if (snapshot->wholeCell) {
			ImGui::SeparatorText(T("menu.dx12.resources.whole_cell", "Whole-cell residency (subdivisions bypassed)"));
			const auto& tile = snapshot->resident.front();
			ImGui::TextUnformatted(TileStatus(tile));
			if (tile) {
				ImGui::Text(T("menu.dx12.resources.prepared_cpu_bytes", "Prepared CPU geometry: %.1f MiB"), double(tile->bytes) / (1024.0 * 1024.0));
				ImGui::Text(T("menu.dx12.resources.rejection_counts", "Eligible: %u | local rejection events: %u | rejected lights: %u"),
					tile->eligibleShapes, tile->failedShapes, tile->rejectedLights);
				for (const auto& [reason, count] : tile->rejectionReasons)
					ImGui::Text("%s: %u", DX12::LocalizePrepText(reason), count);
				if (!tile->failureReason.empty())
					ImGui::TextWrapped("%s", DX12::LocalizePrepText(tile->failureReason));
			}
		}
		ImGui::SeparatorText(T("menu.dx12.resources.geometry_sources", "Native scene geometry"));
		const auto scene = globals::features::dx12NativeScene().GetPublishedScene();
		ImGui::Text(T("menu.dx12.resources.runtime_residency", "Grid observed shapes: %zu | CPU bytes: %llu"),
			snapshot->runtimeShapes.size(), static_cast<unsigned long long>(snapshot->runtimeBytes));
		if (scene && scene->inputs && scene->scope == snapshot->requested.front().scope) {
			const auto& inputs = *scene->inputs;
			ImGui::Text(T("menu.dx12.resources.geometry_counts", "Published sources: prepared %zu | observed %zu | duplicates %zu"),
				inputs.preparedShapes, inputs.observedShapes, inputs.duplicateShapes);
			ImGui::Text(T("menu.dx12.resources.geometry_unique", "Unique shapes: %zu | triangles: %llu"),
				inputs.geometry.size(), static_cast<unsigned long long>(inputs.triangles));
			ImGui::Text(T("menu.dx12.resources.as_counts", "Published BLAS: %zu | TLAS instances: %zu"),
				scene->bottoms.size(), inputs.geometry.size());
			ImGui::Text(T("menu.dx12.resources.as_bytes", "AS allocation bytes: BLAS %llu | TLAS %llu"),
				static_cast<unsigned long long>(scene->blasBytes), static_cast<unsigned long long>(scene->tlasBytes));
			ImGui::TextUnformatted(scene->ShadowRevision() == snapshot->geometryRevision ?
									   T("menu.dx12.resources.tlas_current", "TLAS: current") :
									   T("menu.dx12.resources.tlas_previous", "TLAS: previous revision retained"));
		} else {
			ImGui::TextDisabled("%s", T("menu.dx12.resources.tlas_pending", "TLAS: no published scene for this scope"));
		}
	}
}

void DX12Resources::DrawResourceStatus()
{
	if (!grid)
		return;
	if (preparationSuspended) {
		ImGui::TextDisabled("%s", T("menu.dx12.resources.suspended", "Native scene preparation suspended."));
		return;
	}
	const auto snapshot = GetGrid();
	const auto timing = GetPreparationStats();
	DrawGeometryMemoryBudget();
	if (const auto status = consolidationStatus.load(std::memory_order_acquire); status && !status->empty() &&
																				 (!snapshot || !snapshot->wholeCell || globals::features::dx12NativeScene().IsWholeCellBudgetDeferred(snapshot->geometryRevision)))
		ImGui::TextWrapped("%s", DX12::LocalizePrepText(*status));
	if (snapshot && snapshot->wholeCell) {
		ImGui::SeparatorText(T("menu.dx12.resources.whole_cell", "Whole-cell residency (subdivisions bypassed)"));
		ImGui::TextUnformatted(T("menu.dx12.resources.unified_interior", "Unified interior - one active residency region"));
		DrawWholeCellMap(snapshot->resident.front());
		if (const auto& tile = snapshot->resident.front()) {
			ImGui::Text(T("menu.dx12.resources.whole_cell_counts", "Shapes: %zu | Lights: %zu"), tile->shapes.size(), tile->lights.size());
			uint64_t triangles = 0;
			for (const auto& shape : tile->shapes)
				if (shape)
					triangles += shape->indices.size() / 3u;
			ImGui::Text(T("menu.dx12.resources.geometry_unique", "Unique shapes: %zu | triangles: %llu"),
				tile->shapes.size(), static_cast<unsigned long long>(triangles));
		}
		return;
	}

	ImGui::SeparatorText(T("menu.dx12.resources.subcell_status", "Subcell status (5x5)"));
	const auto drawSubcellDetails = [&]() {
		ImGui::PushTextWrapPos(0.0f);
		if (snapshot) {
			size_t activeLoaded = 0, predictiveLoaded = 0, empty = 0, emptyPartial = 0;
			size_t activeGeometry = 0, predictiveGeometry = 0, activeLights = 0, predictiveLights = 0;
			const auto classify = [&](const auto& tile, bool active) {
				if (tile && !tile->shapes.empty())
					(active ? activeGeometry : predictiveGeometry)++;
				if (tile && !tile->lights.empty())
					(active ? activeLights : predictiveLights)++;
				if (tile && (tile->state == DX12::Tile::State::Ready || tile->state == DX12::Tile::State::ReadyPartial))
					(active ? activeLoaded : predictiveLoaded)++;
				if (tile && tile->state == DX12::Tile::State::Empty)
					++empty;
				if (tile && tile->state == DX12::Tile::State::EmptyPartial)
					++emptyPartial;
			};
			for (const auto& tile : snapshot->resident)
				classify(tile, true);
			for (const auto& tile : snapshot->predictiveResident)
				classify(tile, false);
			ImGui::Text(T("menu.dx12.resources.loaded_counts", "Content: active %zu / %zu, predictive %zu / %zu"), activeLoaded, DX12::kGridCapacity, predictiveLoaded, DX12::kPredictiveCapacity);
			ImGui::Text(T("menu.dx12.resources.geometry_tiles", "Geometry tiles: active %zu | predictive %zu"), activeGeometry, predictiveGeometry);
			ImGui::Text(T("menu.dx12.resources.light_tiles", "Light tiles: active %zu | predictive %zu"), activeLights, predictiveLights);
			ImGui::Text(T("menu.dx12.resources.empty_counts", "Confirmed empty: %zu | Incomplete empty: %zu"), empty, emptyPartial);
		}
		ImGui::TextColored(SubcellMapStyle::activeLegend, T("menu.dx12.resources.legend.yellow", "Yellow: loaded 3x3"));
		ImGui::TextColored(SubcellMapStyle::predictiveLegend, T("menu.dx12.resources.legend.light_blue", "Light blue: loaded predictive ring"));
		ImGui::TextColored(SubcellMapStyle::retryLegend, T("menu.dx12.resources.legend.red", "Red: failed (retry pending)"));
		ImGui::TextDisabled(T("menu.dx12.resources.legend.diagonal", "Diagonal: partially loaded  |  Center dot: player subcell"));
		ImGui::PopTextWrapPos();
	};

	const auto drawGenerationStats = [&]() {
		ImGui::TextColored(SubcellMapStyle::statsHeading, T("menu.dx12.resources.stats.title", "Subcell generation stats"));
		ImGui::TextDisabled(T("menu.dx12.resources.stats.timing_head", "Last / Avg / Worst (milliseconds)"));
		const auto show = [](const char* label, const DX12::PreparationTiming& value) {
			if (value.completed)
				ImGui::Text("%s: %.1f / %.1f / %.1f ms", label, value.lastMs, value.AverageMs(), value.worstMs);
			else
				ImGui::TextDisabled("%s: -- / -- / --", label);
		};
		if (timing) {
			show(T("menu.dx12.resources.stats.main", "Main"), timing->active);
			show(T("menu.dx12.resources.predictive", "Predictive"), timing->predictive);
			show(T("menu.dx12.resources.stats.corners", "Corners"), timing->corners);
			show(T("menu.dx12.resources.stats.capture", "Engine capture"), timing->capture);
			show(T("menu.dx12.resources.stats.publication", "Publication"), timing->publication);
		}
	};

	const float available = ImGui::GetContentRegionAvail().x;
	if (available >= SubcellMapStyle::twoColumnMinWidth &&
		ImGui::BeginTable("##SubcellStatusLayout", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX)) {
		ImGui::TableSetupColumn("##SubcellMap", ImGuiTableColumnFlags_WidthFixed, SubcellMapStyle::mapColumnWidth);
		ImGui::TableSetupColumn("##SubcellDetails", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		if (snapshot)
			DrawSubcellMap(*snapshot);
		ImGui::TableSetColumnIndex(1);
		drawSubcellDetails();
		ImGui::EndTable();
		drawGenerationStats();
	} else {
		if (snapshot)
			DrawSubcellMap(*snapshot);
		drawSubcellDetails();
		drawGenerationStats();
	}
}

void DX12Resources::LoadSettings(json& input)
{
	const uint32_t requested = input.value("SubcellSize", DX12::kSubcellSizes.front());
	const uint32_t selected = std::ranges::contains(DX12::kSubcellSizes, requested) ?
	                              requested :
	                              DX12::kSubcellSizes.front();
	const bool consolidate = input.value("ConsolidateInterior", true);
	if (!grid) {
		auto stats = std::make_shared<const DX12::PreparationStats>();
		grid.emplace();
		generationStats.store(std::move(stats), std::memory_order_release);
	}
	if (settings.SubcellSize != selected || settings.ConsolidateInterior != consolidate) {
		settings.SubcellSize = selected;
		settings.ConsolidateInterior = consolidate;
		ResetPreparation();
	}
}

void DX12Resources::SaveSettings(json& output, const DX12Resources* instance)
{
	const Settings defaults{};
	const auto& values = instance ? instance->settings : defaults;
	output = { { "SubcellSize", values.SubcellSize }, { "ConsolidateInterior", values.ConsolidateInterior } };
}

void DX12Resources::RecordPublication(PublicationState state, DX12::SubcellKey key, bool predictive, bool wholeCell, std::string detail)
{
	latestPublication.store(std::make_shared<const PublicationStatus>(PublicationStatus{ state, key, predictive, wholeCell, std::move(detail) }),
		std::memory_order_release);
}

void DX12Resources::ReportConsolidation(bool loading, std::string status)
{
	if (!loading)
		consolidationStatus.store(std::make_shared<const std::string>(std::move(status)), std::memory_order_release);
}

void DX12Resources::DeferConsolidation(ConsolidationRetry& retry, bool loading, bool cpuBlocked, bool gpuBlocked, std::string reason)
{
	retry.cpu = { cpuBlocked };
	retry.gpu = { gpuBlocked };
	const auto now = Util::GetQpcTicks();
	retry.deadline = Util::QpcDeadlineAfterMs(now, Util::GetQpcFrequency(), DX12::kConsolidationRetryDelayMs);
	if (cpuBlocked || gpuBlocked)
		retry.refreshDeadline = Util::QpcDeadlineAfterMs(now, Util::GetQpcFrequency(), DX12::ConsolidationRetryDelayMs(++retry.memoryFailures));
	ReportConsolidation(loading, std::move(reason));
}

void DX12Resources::PumpCompletedPreparations(DX12::ResourceGrid& target, const std::shared_ptr<DX12::TaskScheduler>& scheduler,
	uint32_t scope, bool loading, ConsolidationRetry& retry)
{
	while (auto result = worker->Take()) {
		ZoneScopedN("DX12::Preparation::Publish");
		const auto key = result->publication.key;
		const auto admitted = std::ranges::find(inFlight, key);
		if (admitted == inFlight.end())
			continue;
		inFlight.erase(admitted);
		if (SubmittedCaptureInvalidated(key, true)) {
			target.CancelPending(key);
			continue;
		}
		if (consolidationInFlight == key) {
			consolidationInFlight.reset();
			const bool invalidated = CaptureInvalidated();
			captureWatch.store(nullptr, std::memory_order_release);
			if (invalidated) {
				target.CancelPending(key);
				DeferConsolidation(retry, loading, false, false, T("feature.dx12.prep.status.interior_changed", "Interior reference changed; retrying preparation"));
				continue;
			}
		}
		const auto current = target.Snapshot();
		const bool active = std::ranges::contains(current->requested, key);
		const bool predictive = std::ranges::contains(current->predictive, key);
		if (result->consolidationAttempt && !result->publication.wholeCell) {
			DeferConsolidation(retry, loading, result->publication.memoryDeferred, false,
				result->failure.empty() ? T("feature.dx12.prep.failure.interior_unavailable", "Whole-interior preparation unavailable; subdivided residency") : result->failure);
			if (result->publication.memoryDeferred)
				target.ReleaseSpeculativeGeometry();
			target.CancelPending(key);
			continue;
		}
		if ((!active && !predictive) || (!active && std::ranges::any_of(target.Snapshot()->resident, [](const auto& tile) {
				return !tile || tile->state == DX12::Tile::State::Requested || tile->memoryDeferred;
			}))) {
			target.CancelPending(key);
			continue;
		}
		const bool valid = result->publication.validated;
		const bool wholeCell = result->publication.wholeCell;
		result->publication.failureReason = result->failure.substr(0, DX12::kPreparationFailureMessageLimit);
		const auto publishStarted = Util::GetQpcTicks();
		if (target.Publish(std::move(result->publication))) {
			if (wholeCell) {
				retry = {};
				retry.scope = scope;
				ReportConsolidation(loading, T("feature.dx12.prep.status.consolidated", "Consolidated; acceleration publication pending"));
			}
			if (valid && scheduler)
				scheduler->RecordPublication(DX12::TaskLane::ScenePrepare);
			const double publicationMs = Util::QpcElapsedUs(publishStarted, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
			RecordPublication(valid ? PublicationState::Valid : PublicationState::Invalid, key, result->predictive, wholeCell, result->failure);
			auto next = std::make_shared<DX12::PreparationStats>(*generationStats.load(std::memory_order_acquire));
			auto& timing = !result->predictive ? next->active : result->corner ? next->corners :
			                                                                     next->predictive;
			const auto record = [](DX12::PreparationTiming& stats, double ms) {
				++stats.completed;
				stats.lastMs = ms;
				stats.totalMs += ms;
				stats.worstMs = std::max(stats.worstMs, ms);
			};
			record(timing, result->preparationMs);
			record(next->capture, result->captureMs);
			record(next->publication, publicationMs);
			generationStats.store(std::move(next), std::memory_order_release);
		}
	}
}

DX12Resources::CaptureSelection DX12Resources::SelectCaptureRequest(DX12::ResourceGrid& target, const RE::TESObjectCELL* cell,
	const RE::TESWorldSpace* world, uint32_t scope, uint32_t& attemptScope, bool loading, bool needActive,
	ConsolidationRetry& retry)
{
	CaptureSelection selection;
	const auto before = target.Snapshot();
	bool requestWhole = settings.ConsolidateInterior && !world && (!before->wholeCell || before->NeedsWholeCellRefresh()) &&
	                    inFlight.empty() && cell && cell->IsAttached();
	if (requestWhole && attemptScope == scope) {
		requestWhole = !retry.deadline || !Util::QpcDeadlinePending(Util::GetQpcTicks(), retry.deadline);
		if (requestWhole && (retry.cpu.blocked || retry.gpu.blocked)) {
			const bool cpu = retry.cpu.Allows(DX12::AvailablePreparationMemory());
			const bool gpu = retry.gpu.Allows(QueryGeometryVideoBudget().effectiveBytes);
			// A consolidated cell has no subdivided tiles to fall back on, so its refresh also retries after a growing delay.
			requestWhole = (cpu && gpu) || (before->wholeCell && !Util::QpcDeadlinePending(Util::GetQpcTicks(), retry.refreshDeadline));
			if (!requestWhole)
				retry.deadline = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(), DX12::kConsolidationRetryDelayMs);
		}
	}
	if (sceneCapture)
		requestWhole = sceneCapture->request.consolidate;
	bool allowPredictive = true;
	if (!loading && !requestWhole && !needActive && DX12::WorkloadBudget().Stage() >= 2 && globals::game::graphicsState) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		allowPredictive = DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::PredictiveCapture,
			scope, frame, frame, 0.0);
	}
	if (sceneCapture && !std::ranges::contains(before->requested, sceneCapture->request.key) && !allowPredictive)
		return selection;
	selection.key = sceneCapture ? std::optional{ sceneCapture->request.key } : target.NextRequest(requestWhole, allowPredictive);
	if (!selection.key)
		return selection;
	selection.requested = target.Snapshot();
	selection.predictive = !std::ranges::contains(selection.requested->requested, *selection.key);
	selection.corner = selection.predictive &&
	                   std::ranges::find(selection.requested->predictive.begin() + DX12::kPredictiveSideCount,
						   selection.requested->predictive.end(), *selection.key) != selection.requested->predictive.end();
	selection.consolidate = requestWhole;
	if (selection.consolidate && !inFlight.empty()) {
		target.CancelPending(*selection.key);
		return selection;
	}
	selection.stop = false;
	return selection;
}

void DX12Resources::PumpSceneCaptures(DX12::ResourceGrid& target,
	const RE::TESObjectCELL* cell, const RE::TESWorldSpace* world, uint32_t scope, uint32_t& attemptScope,
	bool loading, bool needActive, ConsolidationRetry& retry, const std::shared_ptr<DX12::TaskScheduler>& scheduler)
{
	constexpr double kLoadingCaptureSliceUs = 4000.0;
	constexpr double kGameplayCaptureSliceUs = 2000.0;
	const auto captureStarted = Util::GetQpcTicks();
	const double requestedSliceUs = loading ? kLoadingCaptureSliceUs : kGameplayCaptureSliceUs;
	const double effectiveSliceUs = scheduler ? scheduler->CaptureBudgetUs(requestedSliceUs) : requestedSliceUs;
	const auto captureLimit = loading && scheduler ? std::min(worker->Capacity(), scheduler->CaptureAllowance(true, kLoadingCaptureSliceUs)) : 1u;
	for (unsigned captured = 0; captured < captureLimit && worker->CanAccept(); ++captured) {
		if (captured && Util::QpcElapsedUs(captureStarted, Util::GetQpcTicks(), Util::GetQpcFrequency()) >= effectiveSliceUs)
			break;
		const auto selection = SelectCaptureRequest(target, cell, world, scope, attemptScope, loading, needActive, retry);
		if (selection.stop)
			break;
		const auto& key = selection.key;
		const auto& requested = selection.requested;
		const bool predictive = selection.predictive;
		const bool corner = selection.corner;
		const bool consolidate = selection.consolidate;
		try {
			std::optional<DX12::ScenePrepRequest> task;
			std::shared_ptr<const CaptureWatch> completedWatch;
			const auto started = Util::GetQpcTicks();
			const bool startingCapture = !sceneCapture;
			if (sceneCaptureMeshScope != scope) {
				sceneCaptureMeshes.reset();
				sceneCaptureMeshScope = scope;
			}
			if (!sceneCaptureMeshes)
				sceneCaptureMeshes = std::make_unique<DX12::SceneCaptureMeshCache>();
			if (!sceneCapture)
				sceneCaptureMeshes->Prune();
			if (startingCapture) {
				sceneCapture = std::make_unique<DX12::SceneCaptureProgress>();
				auto watch = std::make_shared<CaptureWatch>();
				watch->invalidated = std::make_shared<std::atomic<bool>>(false);
				captureWatch.store(std::move(watch), std::memory_order_release);
			}
			task = DX12::CaptureScenePrepRequest(*key, requested->size, cell, world, predictive, corner, consolidate, loading,
				sceneCapture.get(), std::max(1.0, effectiveSliceUs - Util::QpcElapsedUs(captureStarted, started, Util::GetQpcFrequency())), sceneCaptureMeshes.get());
			if (sceneCapture && sceneCapture->initialized && (startingCapture || world)) {
				const auto previous = captureWatch.load(std::memory_order_acquire);
				size_t observedCount = sceneCapture->references.size() + sceneCapture->exteriorCells.size();
				for (const auto& refs : sceneCapture->exteriorReferences)
					observedCount += refs.size();
				if (previous && observedCount != previous->observedCount) {
					auto watch = std::make_shared<CaptureWatch>();
					watch->invalidated = previous->invalidated;
					watch->observedCount = observedCount;
					const bool incremental = globals::features::dx12Control.ExecutesRaytracedIllumination();
					auto& order = incremental ? watch->captureOrder : watch->sortedReferences;
					order.reserve(observedCount);
					for (const auto& reference : sceneCapture->references)
						order.push_back(reference.formID);
					for (const auto& entry : sceneCapture->exteriorCells)
						order.push_back(entry.formID);
					for (const auto& refs : sceneCapture->exteriorReferences)
						for (const auto& reference : refs)
							order.push_back(reference.formID);
					if (incremental && !previous->captureOrder.empty() && previous->captureOrder.size() < order.size() &&
							std::equal(previous->captureOrder.begin(), previous->captureOrder.end(), order.begin())) {
						auto& sorted = watch->sortedReferences;
						sorted.reserve(observedCount);
						sorted.insert(sorted.end(), previous->sortedReferences.begin(), previous->sortedReferences.end());
						const auto before = sorted.size();
						sorted.insert(sorted.end(), order.begin() + ptrdiff_t(previous->captureOrder.size()), order.end());
						const auto middle = sorted.begin() + ptrdiff_t(before);
						std::sort(middle, sorted.end());
						std::inplace_merge(sorted.begin(), middle, sorted.end());
						TracyPlot("DX12.SceneCapture.ReusedWatchEntries", int64_t(before));
					} else {
						if (incremental)
							watch->sortedReferences = order;
						std::ranges::sort(watch->sortedReferences);
					}
					if (incremental && task)
						std::vector<uint32_t>{}.swap(watch->captureOrder);
					watch->sortedReferences.erase(std::unique(watch->sortedReferences.begin(), watch->sortedReferences.end()), watch->sortedReferences.end());
					captureWatch.store(std::move(watch), std::memory_order_release);
				}
			}
			if (sceneCapture && CaptureInvalidated()) {
				sceneCapture.reset();
				captureWatch.store(nullptr, std::memory_order_release);
				task.reset();
				if (!consolidate) {
					target.CancelPending(*key);
					break;
				}
			}
			const double captureUs = Util::QpcElapsedUs(started, Util::GetQpcTicks(), Util::GetQpcFrequency());
			TracyPlot("DX12.SceneCapture.EngineUs", captureUs);
			TracyPlot("DX12.SceneCapture.LoadingOverrun", int64_t(loading && captureUs > effectiveSliceUs));
			TracyPlot("DX12.SceneCapture.BudgetUs", effectiveSliceUs);
			if (scheduler)
				scheduler->RecordEngineCapture(captureUs);
			if (!task && sceneCapture && sceneCapture->initialized) {
				if (world) {
					TracyPlot("DX12.SceneCapture.RemainingCells", int64_t(sceneCapture->exteriorCells.size() - sceneCapture->next));
					if (sceneCapture->next < sceneCapture->exteriorReferences.size()) {
						TracyPlot("DX12.SceneCapture.RemainingReferences",
							int64_t(sceneCapture->exteriorReferences[sceneCapture->next].size() - sceneCapture->nextReference));
					}
				} else {
					TracyPlot("DX12.SceneCapture.RemainingReferences", int64_t(sceneCapture->references.size() - sceneCapture->next));
					if (consolidate)
						ReportConsolidation(loading, T("feature.dx12.prep.status.capturing_interior", "Capturing whole interior"));
				}
				break;
			}
			const bool retryCapture = !consolidate && sceneCapture && !task;
			sceneCapture.reset();
			if (!consolidate && task)
				completedWatch = captureWatch.load(std::memory_order_acquire);
			else if (!consolidate)
				captureWatch.store(nullptr, std::memory_order_release);
			if (retryCapture) {
				target.CancelPending(*key);
				break;
			}
			if (task) {
				if (completedWatch) {
					TrackSubmittedCapture(*key, completedWatch);
					captureWatch.store(nullptr, std::memory_order_release);
				}
				inFlight.push_back(*key);
				bool admitted = false;
				try {
					admitted = worker->Enqueue(std::move(*task));
				} catch (...) {
					inFlight.pop_back();
					throw;
				}
				if (admitted) {
					if (consolidate) {
						attemptScope = scope;
						consolidationInFlight = *key;
						ReportConsolidation(loading, T("feature.dx12.prep.status.consolidating_interior", "Consolidating whole interior"));
						break;
					}
					continue;
				}
				inFlight.pop_back();
				SubmittedCaptureInvalidated(*key, true);
				captureWatch.store(nullptr, std::memory_order_release);
				target.CancelPending(*key);
				break;
			}
		} catch (const std::bad_alloc&) {
			SubmittedCaptureInvalidated(*key, true);
			sceneCapture.reset();
			sceneCaptureMeshes.reset();
			captureWatch.store(nullptr, std::memory_order_release);
			if (consolidate) {
				attemptScope = scope;
				DeferConsolidation(retry, loading, true, false, T("feature.dx12.prep.status.interior_memory_deferred", "Whole-interior system memory deferred; subdivided residency"));
				target.ReleaseSpeculativeGeometry();
				target.CancelPending(*key);
				break;
			}
			DX12::TilePublication deferred;
			deferred.key = *key;
			deferred.memoryDeferred = true;
			deferred.failureReason = T("feature.dx12.prep.failure.capture_memory_deferred", "System memory allocation deferred during capture");
			target.Publish(std::move(deferred));
			break;
		} catch (const std::exception& error) {
			SubmittedCaptureInvalidated(*key, true);
			sceneCapture.reset();
			captureWatch.store(nullptr, std::memory_order_release);
			logger::warn("[DX12Resources] Native scene capture failed: {}", error.what());
		} catch (...) {
			SubmittedCaptureInvalidated(*key, true);
			sceneCapture.reset();
			captureWatch.store(nullptr, std::memory_order_release);
			logger::warn("[DX12Resources] Native scene capture failed");
		}
		if (consolidate) {
			captureWatch.store(nullptr, std::memory_order_release);
			attemptScope = scope;
			DeferConsolidation(retry, loading, false, false, T("feature.dx12.prep.status.interior_capture_unavailable", "Whole-interior capture unavailable; subdivided residency"));
			target.CancelPending(*key);
			break;
		}
		DX12::TilePublication incomplete;
		incomplete.key = *key;
		target.Publish(std::move(incomplete));
		break;
	}
}

void DX12Resources::PumpPreparation(DX12::ResourceGrid& target, const RE::TESObjectCELL* cell,
	const RE::TESWorldSpace* world, uint32_t& attemptScope, bool loading)
{
	if (workerUnavailable)
		return;
	const auto neighborhood = target.Snapshot();
	const auto scope = neighborhood->requested.front().scope;
	auto& retry = loading ? loadingConsolidationRetry : liveConsolidationRetry;
	if (retry.scope != scope) {
		retry = {};
		retry.scope = scope;
		if (!loading)
			consolidationStatus.store(nullptr, std::memory_order_release);
	}
	const auto reportUnavailable = [&] {
		workerUnavailable = true;
		RecordPublication(PublicationState::Invalid, neighborhood->requested.front(), false, false, T("feature.dx12.prep.failure.worker_unavailable", "Scene preparation worker unavailable; restart limit reached"));
		logger::error("[DX12Resources] Scene preparation worker unavailable; restart limit reached");
	};
	if (!worker) {
		try {
			worker = std::make_unique<DX12::ScenePrepWorker>();
			inFlight.reserve(worker->Capacity());
		} catch (const std::exception& error) {
			logger::error("[DX12Resources] Scene preparation worker startup failed: {}", error.what());
			worker.reset();
			if (DX12::CanRestartPreparationWorker(workerRestarts))
				++workerRestarts;
			else
				reportUnavailable();
			return;
		}
	}
	const auto scheduler = DX12::PeekTaskScheduler();
	if (scheduler)
		DX12::UpdateTaskWorkload(*scheduler, loading);
	worker->DrainRetiredObjects();
	if (worker->Failed()) {
		for (const auto& key : inFlight) {
			DX12::TilePublication incomplete;
			incomplete.key = key;
			incomplete.failureReason = T("feature.dx12.prep.failure.executor_unavailable", "Scene preparation executor unavailable");
			target.Publish(std::move(incomplete));
			RecordPublication(PublicationState::Invalid, key, !std::ranges::contains(neighborhood->requested, key), false, T("feature.dx12.prep.failure.executor_unavailable", "Scene preparation executor unavailable"));
		}
		inFlight.clear();
		consolidationInFlight.reset();
		target.CancelPending();
		sceneCapture.reset();
		sceneCaptureMeshes.reset();
		sceneCaptureMeshScope = 0;
		captureWatch.store(nullptr, std::memory_order_release);
		ClearSubmittedCaptureWatches();
		if (!DX12::CanRestartPreparationWorker(workerRestarts)) {
			reportUnavailable();
			return;
		}
		++workerRestarts;
		worker.reset();
		return;
	}
	if (!inFlight.empty() && inFlightSize != neighborhood->size) {
		worker->Cancel();
		target.CancelPending();
		inFlight.clear();
		consolidationInFlight.reset();
		sceneCapture.reset();
		sceneCaptureMeshes.reset();
		sceneCaptureMeshScope = 0;
		captureWatch.store(nullptr, std::memory_order_release);
		ClearSubmittedCaptureWatches();
	}
	inFlightSize = neighborhood->size;
	const auto activeMissing = [&] {
		const auto current = target.Snapshot();
		return std::ranges::any_of(current->resident, [](const auto& tile) {
			return !tile || tile->state == DX12::Tile::State::Requested || tile->memoryDeferred;
		});
	};
	const bool needActive = activeMissing();
	std::erase_if(inFlight, [&](const auto& key) {
		const bool active = std::ranges::contains(neighborhood->requested, key);
		const bool predictive = std::ranges::contains(neighborhood->predictive, key);
		if ((active || (predictive && !needActive)) && !SubmittedCaptureInvalidated(key, false))
			return false;
		worker->Cancel(key);
		target.CancelPending(key);
		SubmittedCaptureInvalidated(key, true);
		if (consolidationInFlight == key) {
			consolidationInFlight.reset();
			captureWatch.store(nullptr, std::memory_order_release);
			attemptScope = 0;
		}
		return true;
	});

	if (consolidationInFlight && CaptureInvalidated()) {
		worker->Cancel(*consolidationInFlight);
		target.CancelPending(*consolidationInFlight);
		std::erase(inFlight, *consolidationInFlight);
		consolidationInFlight.reset();
		captureWatch.store(nullptr, std::memory_order_release);
		attemptScope = scope;
		DeferConsolidation(retry, loading, false, false, T("feature.dx12.prep.status.interior_changed", "Interior reference changed; retrying preparation"));
	}
	PumpCompletedPreparations(target, scheduler, scope, loading, retry);

	if (consolidationInFlight)
		return;
	if (sceneCapture) {
		const auto& captured = sceneCapture->request;
		const bool invalidated = CaptureInvalidated();
		const bool active = std::ranges::contains(neighborhood->requested, captured.key);
		const bool predictive = std::ranges::contains(neighborhood->predictive, captured.key);
		if (!cell || !cell->IsAttached() || captured.worldspace != bool(world) ||
			(captured.consolidate && (!settings.ConsolidateInterior || captured.key != neighborhood->requested.front())) ||
			(!active && (!predictive || needActive)) || captured.size != neighborhood->size ||
			captured.loading != loading || invalidated || !DX12::AvailablePreparationMemory()) {
			const bool consolidating = captured.consolidate;
			const bool retrySameScope = consolidating && invalidated && captured.key.scope == scope;
			target.CancelPending(captured.key);
			sceneCapture.reset();
			captureWatch.store(nullptr, std::memory_order_release);
			if (consolidating)
				attemptScope = retrySameScope ? scope : 0;
			if (retrySameScope)
				DeferConsolidation(retry, loading, false, false, T("feature.dx12.prep.status.interior_changed", "Interior reference changed; retrying preparation"));
		}
	}
	PumpSceneCaptures(target, cell, world, scope, attemptScope, loading, needActive, retry, scheduler);
}

void DX12Resources::Reset()
{
	if (!IsActive())
		return;
	if (!globals::features::dx12NativeScene().AllowsNativeSceneWork()) {
		SuspendPreparation();
		return;
	}
	if (!IsLoading())
		return;
	const auto serial = loadingSerial.load(std::memory_order_acquire);
	const auto destination = loadingDestination.load(std::memory_order_acquire);
	if (loadingGrid && loadingGridSerial != serial) {
		CancelPreparationWork();
		loadingGrid.reset();
		loadingConsolidationAttemptScope = 0;
	}
	if (!destination)
		return;
	if (!globals::features::dx12NativeScene().AllowsNativeSceneWork()) {
		SuspendPreparation();
		return;
	}
	const auto location = Util::GetPlayerSpatialLocation();
	if (!location || !location->cell->IsAttached())
		return;
	const auto scope = location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID();
	const auto actual = DX12::Neighborhood(scope, settings.SubcellSize, location->position.x, location->position.y);
	const auto expected = DX12::Neighborhood(destination->scope, settings.SubcellSize,
		destination->position[0], destination->position[1]);
	if (!actual || !expected || actual->front() != expected->front() ||
		bool(location->worldspace) != destination->worldspace || loadingSerial.load(std::memory_order_acquire) != serial ||
		!IsLoading())
		return;
	if (!loadingGrid) {
		CancelPreparationWork();
		loadingGrid = std::make_unique<DX12::ResourceGrid>();
		loadingGridSerial = serial;
		loadingConsolidationAttemptScope = 0;
	}
	preparationSuspended = false;
	loadingGrid->Advance(scope, settings.SubcellSize, destination->position[0], destination->position[1]);
	PumpPreparation(*loadingGrid, location->cell, location->worldspace, loadingConsolidationAttemptScope, true);
	PumpAlphaBake(*loadingGrid);
	if (loadingSerial.load(std::memory_order_acquire) == serial && IsLoading())
		globals::features::dx12NativeScene().PrepareLoadingScene(loadingGrid->Snapshot());
}

void DX12Resources::EvictStalePlacements()
{
	ZoneScopedN("DX12::Preparation::EvictStalePlacements");
	const auto current = grid->Snapshot();
	std::vector<DX12::ReferencePlacement> stale;
	DX12::SweepPlacements(placementCursor, *current, DX12::kPlacementShapesPerFrame, DX12::kPlacementLookupsPerFrame,
		[&](const DX12::ReferencePlacement& placement) {
			if (!DX12::PlacementCurrent(placement))
				stale.push_back(placement);
		});
	if (stale.empty())
		return;
	for (const auto& placement : stale)
		InvalidateCapturedReference(placement.formID);
	globals::features::dx12NativeScene().RejectRuntimePlacements(stale);
	grid->EvictPlacements(stale);
}

void DX12Resources::PreShadowMaps()
{
	if (!grid)
		return;
	if (!IsActive() || globals::game::quitGame) {
		OnRuntimeDisabled();
		return;
	}
	if (!globals::features::dx12NativeScene().AllowsNativeSceneWork()) {
		SuspendPreparation();
		return;
	}
	if (IsLoading() || !globals::state || !globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire))
		return;
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
		SuspendPreparation();
		return;
	}
	const auto location = Util::GetPlayerSpatialLocation();
	if (!location)
		return;
	if (!globals::features::dx12NativeScene().AllowsNativeSceneWork()) {
		SuspendPreparation();
		return;
	}
	if (!location->cell->IsAttached())
		return;
	preparationSuspended = false;
	CS_GPU_PASS("DX12Resources::Grid");
	const auto* cell = location->cell;
	const auto* world = location->worldspace;
	if (cell->IsExteriorCell() && !world)
		return;
	const auto cellID = cell->GetFormID();
	const auto scope = world ? world->GetFormID() : cellID;
	if (globals::game::graphicsState) {
		const auto frame = globals::game::graphicsState->GetFrameCount();
		if (lastPreparationFrame == frame && lastPreparationCell == cellID)
			return;
		lastPreparationFrame = frame;
		lastPreparationCell = cellID;
	}
	if (lastVisitedCell && cellID && cellID != lastVisitedCell) {
		if (cellID == previousVisitedCell)
			distinctTransitions = 0;
		else if (++distinctTransitions >= DX12::kRetiredCacheFlushTransitions) {
			grid->FlushRetiredCache();
			distinctTransitions = 0;
		}
		previousVisitedCell = lastVisitedCell;
	}
	if (cellID)
		lastVisitedCell = cellID;
	if (consolidationAttemptScope && consolidationAttemptScope != scope)
		consolidationAttemptScope = 0;
	if (const auto current = grid->Snapshot(); current->wholeCell && current->requested.front().scope == scope &&
											   globals::features::dx12NativeScene().IsWholeCellBudgetDeferred(current->geometryRevision)) {
		const auto now = Util::GetQpcTicks();
		if (deferredWholeRevision != current->geometryRevision) {
			deferredWholeRevision = current->geometryRevision;
			deferredWholeDeadline = Util::QpcDeadlineAfterMs(now, Util::GetQpcFrequency(), DX12::kConsolidationRetryDelayMs);
			consolidationStatus.store(std::make_shared<const std::string>(T("feature.dx12.prep.status.dxgi_deferred_waiting", "DXGI budget deferred; waiting for allocations to retire")), std::memory_order_release);
		} else if (!Util::QpcDeadlinePending(now, deferredWholeDeadline) &&
				   globals::features::dx12NativeScene().RetireBudgetDeferredWholeCell(current->geometryRevision)) {
			grid->Clear();
			consolidationAttemptScope = scope;
			liveConsolidationRetry = { scope, Util::QpcDeadlineAfterMs(now, Util::GetQpcFrequency(), DX12::kConsolidationRetryDelayMs),
				{}, { true } };
			consolidationStatus.store(std::make_shared<const std::string>(T("feature.dx12.prep.status.dxgi_deferred_subdivided", "DXGI budget deferred; subdivided residency")), std::memory_order_release);
			deferredWholeRevision = UINT64_MAX;
		}
	} else {
		if (deferredWholeRevision != UINT64_MAX && current->wholeCell)
			consolidationStatus.store(nullptr, std::memory_order_release);
		deferredWholeRevision = UINT64_MAX;
	}
	preparationActive = true;
	grid->Advance(scope, settings.SubcellSize, location->position.x, location->position.y);
	if (loadingGrid) {
		CancelPreparationWork();
		if (loadingGridSerial == loadingSerial.load(std::memory_order_acquire)) {
			grid->MergePrepared(*loadingGrid->Snapshot());
			if (grid->Snapshot()->wholeCell)
				consolidationAttemptScope = scope;
		}
		loadingGrid.reset();
		loadingGridSerial = 0;
	}
	if (world && globals::game::tes) {
		const auto gx = globals::game::tes->currentGridX;
		const auto gy = globals::game::tes->currentGridY;
		if (lastExteriorGridX != std::numeric_limits<int32_t>::min() &&
			(gx != lastExteriorGridX || gy != lastExteriorGridY))
			grid->RefreshUnattachedTiles();
		lastExteriorGridX = gx;
		lastExteriorGridY = gy;
	} else {
		lastExteriorGridX = lastExteriorGridY = std::numeric_limits<int32_t>::min();
	}
	runtimePublicationEnabled.store(true, std::memory_order_release);
	EvictStalePlacements();
	PumpPreparation(*grid, cell, world, consolidationAttemptScope, false);
	PumpAlphaBake(*grid);
}

void DX12Resources::PumpAlphaBake(DX12::ResourceGrid& target)
{
	auto current = target.Snapshot();
	const uint32_t scope = current->requested.front().scope;
	if (scope != alphaScope) {
		alphaJob.reset();
		alphaCache.reset();
		alphaScope = scope;
		alphaRetryAfter = 0;
	}
	if (!scope)
		return;
	if (alphaJob) {
		if (!alphaJob->done.load(std::memory_order_acquire))
			return;
		const auto retained = alphaJob;
		const bool stillResident = std::ranges::any_of(current->resident, [&](const auto& tile) {
			return tile && tile->alphaInputs == retained->inputs && tile->alphaCursor == retained->cursor &&
			       current->size == retained->size && current->wholeCell == retained->wholeCell;
		});
		if (stillResident) {
			if (!retained->stats.memoryDeferred && retained->cursor + retained->processed < retained->inputs->size()) {
				const auto scheduler = DX12::PeekTaskScheduler();
				if (!scheduler)
					return;
				retained->done.store(false, std::memory_order_release);
				try {
					if (scheduler->TrySubmit(DX12::TaskLane::AlphaBake, [retained] { retained->Run(); }))
						return;
				} catch (...) {}
				retained->done.store(true, std::memory_order_release);
				return;
			}
			try {
				if (!target.PublishAlphaBake(*retained))
					return;
			} catch (const std::bad_alloc&) {
				return;
			}
			if (const auto scheduler = DX12::PeekTaskScheduler())
				scheduler->RecordPublication(DX12::TaskLane::AlphaBake);
			if (retained->stats.memoryDeferred)
				alphaRetryAfter = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(), DX12::kAlphaBakeRetryDelayMs);
		}
		alphaJob.reset();
		current = target.Snapshot();
	}
	if (alphaRetryAfter && Util::QpcDeadlinePending(Util::GetQpcTicks(), alphaRetryAfter))
		return;
	for (const auto& tile : current->resident) {
		if (!tile || !tile->alphaInputs || tile->alphaCursor >= tile->alphaInputs->size())
			continue;
		try {
			const auto scheduler = DX12::PeekTaskScheduler();
			if (!scheduler)
				return;
			if (!alphaCache)
				alphaCache = std::make_shared<DX12::AlphaBakeCache>();
			auto job = std::make_shared<DX12::AlphaBakeJob>();
			job->inputs = tile->alphaInputs;
			job->cache = alphaCache;
			job->tile = tile->key;
			job->size = current->size;
			job->wholeCell = current->wholeCell;
			job->cursor = tile->alphaCursor;
			if (scheduler->TrySubmit(DX12::TaskLane::AlphaBake, [job] { job->Run(); }))
				alphaJob = std::move(job);
		} catch (const std::bad_alloc&) {}
		return;
	}
	alphaCache.reset();
}

void DX12Resources::OnRuntimeDisabled()
{
	if (!grid)
		return;
	SuspendPreparation();
	if (!globals::features::dx12Control.IsActive() || globals::game::quitGame) {
		CancelPreparationWork();
		worker.reset();
	}
}

std::vector<DX12::PreparedLight> DX12Resources::CollectPreparedLights(const DX12::Grid& current)
{
	std::vector<DX12::PreparedLight> lights;
	lights.reserve(DX12::kMaxPreparedLights);
	std::unordered_set<uint32_t> seen;
	const auto append = [&](const auto& tiles) {
		for (const auto& tile : tiles) {
			if (!tile)
				continue;
			for (const auto& light : tile->lights) {
				if (lights.size() >= DX12::kMaxPreparedLights)
					return;
				if (light.referenceID && !seen.insert(light.referenceID).second)
					continue;
				lights.push_back(light);
			}
		}
	};
	append(current.resident);
	append(current.predictiveResident);
	return lights;
}
