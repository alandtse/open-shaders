#include "DX12NativeRuntimeCapture.h"
#include "DX12Control.h"
#include "DX12ShapeEquivalence.h"
#include "DX12TaskScheduler.h"
#include "IlluminationMaterialCapture.h"
#include "SystemMemoryBudget.h"

#include "Globals.h"
#include "Utils/Hash.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <ranges>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kObservationPruneIntervalFrames = 120;
		constexpr uint32_t kStableObservationMaxGapFrames = 4;
		constexpr uint32_t kStableObservationCount = 3;
		constexpr uint64_t kIlluminationCopyBytes = 2ull << 20;
		constexpr double kIlluminationCopyUs = 450.0;

		uint64_t ObjectHash(const RuntimeGeometryCandidate& source)
		{
			uint64_t hash = Util::Fnv1a64(source.referenceKey);
			Util::AppendFnv1a64Byte(hash, 0);
			hash = Util::Fnv1a64(source.shapeName, hash);
			Util::AppendFnv1a64Byte(hash, 0);
			Util::AppendFnv1a64LittleEndian(hash, source.objectIdentity);
			return hash;
		}

		uint64_t Identity(const RuntimeGeometryCandidate& source, uint64_t hash)
		{
			for (float value : source.transform)
				Util::AppendFnv1a64LittleEndian(hash, std::bit_cast<uint32_t>(value));
			Util::AppendFnv1a64Byte(hash, source.primaryReceiver ? 1 : 0);
			Util::AppendFnv1a64Byte(hash, source.shadowCaster ? 1 : 0);
			for (uintptr_t value : { reinterpret_cast<uintptr_t>(source.vertices), reinterpret_cast<uintptr_t>(source.indices), source.parentIdentity, source.propertyIdentity })
				Util::AppendFnv1a64LittleEndian(hash, value);
			for (uint32_t value : { source.vertexCount, source.triangleCount, source.stride })
				Util::AppendFnv1a64LittleEndian(hash, value);
			return hash ? hash : 1;
		}

		uint64_t NextHoldEpoch() noexcept
		{
			static std::atomic<uint64_t> counter{ 0 };
			return ++counter;
		}

		HeldGeometryCache& ThreadHeldCache()
		{
			thread_local HeldGeometryCache cache;
			return cache;
		}

		HeldGeometryScope HoldScope(uint64_t epoch, const DX12::Grid& grid) noexcept
		{
			const auto& center = grid.requested.front();
			return { epoch, center.scope, center.x, center.y, grid.size, grid.wholeCell };
		}

	}

	RuntimeGeometryCapture::RuntimeGeometryCapture()
	{
		holdEpoch.store(NextHoldEpoch(), std::memory_order_release);
	}

	RuntimeGeometryCapture::~RuntimeGeometryCapture()
	{
		std::unique_lock lock(mutex);
		closing = true;
		outstanding -= staged.size();
		staged.clear();
		++generation;
		Invalidate();
		finished.wait(lock, [&] { return outstanding == 0; });
	}

	void RuntimeGeometryCapture::Reset()
	{
		std::scoped_lock lock(mutex);
		ResetCaptureLocked();
		activeCenter = {};
		activeSize = 0;
		activeWholeCell = false;
	}

	void RuntimeGeometryCapture::ResetCaptureLocked(bool preserveObservations)
	{
		outstanding -= staged.size();
		staged.clear();
		++generation;
		Invalidate();
		captured.clear();
		pending.clear();
		canceled.clear();
		trackedObjects.clear();
		for (auto& bits : trackedFilter) bits.store(0, std::memory_order_relaxed);
		if (!preserveObservations) {
			stableObservations.clear();
			lastObservationPrune = 0;
			copyFrame = UINT32_MAX;
			recycled = {};
		}
	}

	void RuntimeGeometryCapture::MarkTracked(uintptr_t object) noexcept
	{
		const auto bit = ((object >> 4) ^ (object >> 16)) % (trackedFilter.size() * 64);
		trackedFilter[bit / 64].fetch_or(uint64_t(1) << (bit % 64), std::memory_order_release);
	}

	bool RuntimeGeometryCapture::MayTrack(uintptr_t object) const noexcept
	{
		const auto bit = ((object >> 4) ^ (object >> 16)) % (trackedFilter.size() * 64);
		return (trackedFilter[bit / 64].load(std::memory_order_acquire) & (uint64_t(1) << (bit % 64))) != 0;
	}

	void RuntimeGeometryCapture::Reject(uintptr_t object)
	{
		if (!MayTrack(object))
			return;
		std::scoped_lock lock(mutex);
		RejectLocked(object);
	}

	void RuntimeGeometryCapture::RejectPlacements(std::span<const DX12::ReferencePlacement> stale)
	{
		std::scoped_lock lock(mutex);
		const auto removed = std::erase_if(trackedObjects, [&](const auto& entry) {
			const auto& tracked = entry.second;
			if (!tracked.source.formID || !std::ranges::contains(stale, tracked.source))
				return false;
			if (pending.contains(tracked.key))
				canceled.insert(tracked.key);
			captured.erase(tracked.key);
			stableObservations.erase(tracked.key);
			return true;
		});
		if (removed)
			Invalidate();
	}

	bool RuntimeGeometryCapture::RejectLocked(uintptr_t object) noexcept
	{
		const auto it = trackedObjects.find(object);
		if (it == trackedObjects.end())
			return true;
		try {
			const auto key = it->second.key;
			if (pending.contains(key))
				canceled.insert(key);
			globals::features::dx12Resources().RemoveRuntimeShape(object, activeCenter.scope);
			captured.erase(key);
			stableObservations.erase(key);
			trackedObjects.erase(it);
			Invalidate();
			return true;
		} catch (...) {
			return false;
		}
	}

	void RuntimeGeometryCapture::Invalidate() noexcept
	{
		holdEpoch.store(NextHoldEpoch(), std::memory_order_release);
	}

	bool RuntimeGeometryCapture::Holds(const HeldGeometryKey& heldKey, const DX12::Grid& grid) const
	{
		return ThreadHeldCache().Holds(heldKey, HoldScope(holdEpoch.load(std::memory_order_acquire), grid), grid.preparedGeometryRevision);
	}

	void RuntimeGeometryCapture::Observe(const RuntimeGeometryCandidate& candidate, uint32_t frame,
		const std::shared_ptr<const DX12::Grid>& grid)
	{
		if (!grid || !grid->requested.front().scope || !candidate.vertices || !candidate.indices ||
			candidate.referenceKey.empty() || candidate.shapeName.empty() ||
			candidate.stride < 16 || candidate.stride > 256 ||
			!candidate.vertexCount || !candidate.triangleCount)
			return;
		const uint64_t vertexBytes = uint64_t(candidate.stride) * candidate.vertexCount;
		const uint64_t indexCount = uint64_t(candidate.triangleCount) * 3;
		const uint64_t bytes = vertexBytes + indexCount * sizeof(uint16_t);
		if (!bytes || indexCount > UINT32_MAX)
			return;
		const auto center = grid->requested.front();
		const uint64_t seed = ObjectHash(candidate);
		const uint64_t id = Identity(candidate, seed);
		const uint64_t stableKey = candidate.objectIdentity ? (seed ? seed : 1) : 0;
		const uint64_t objectKey = stableKey ? stableKey : id;
		uint64_t admittedGeneration = 0;
		std::weak_ptr<const DX12::Shape> covering;
		int64_t copyStart = 0;
		CopyStreams streams;
		{
			std::scoped_lock lock(mutex);
			if (closing)
				return;
			if (activeCenter != center || activeSize != grid->size || activeWholeCell != grid->wholeCell) {
				const bool moved = candidate.illuminationGeometry && activeCenter.scope == center.scope &&
				                   activeSize == grid->size && activeWholeCell == grid->wholeCell;
				decltype(captured) previous;
				if (moved)
					previous.swap(captured);
				ResetCaptureLocked(moved);
				activeCenter = center;
				activeSize = grid->size;
				activeWholeCell = grid->wholeCell;
				for (const auto& item : grid->runtimeShapes) {
					if (!item.shape || !item.shape->casterSource.geometry)
						continue;
					const auto& shape = *item.shape;
					const auto object = shape.casterSource.geometry;
					trackedObjects[object] = { shape.runtimeObjectKey, uint8_t(uint8_t(shape.primaryReceiver) | (uint8_t(shape.shadowCaster) << 1)), shape.source };
					MarkTracked(object);
					if (moved) {
						const auto held = previous.find(shape.runtimeObjectKey);
						if (held != previous.end() && !held->second.preparedRevision && held->second.identity == shape.identity)
							captured.emplace(held->first, held->second);
					}
				}
				if (moved)
					TracyPlot("DX12.RuntimeGeometry.Retained", int64_t(captured.size()));
			}
			const uint8_t participation = uint8_t(candidate.primaryReceiver) | (uint8_t(candidate.shadowCaster) << 1);
			if (const auto tracked = trackedObjects.find(uintptr_t(candidate.objectIdentity)); tracked != trackedObjects.end() &&
																							   (tracked->second.key != objectKey || tracked->second.participation != participation) &&
																							   !RejectLocked(uintptr_t(candidate.objectIdentity)))
				return;
			if (pending.contains(objectKey))
				return;
			if (const auto held = captured.find(objectKey); held != captured.end() && held->second.identity == id &&
															(!held->second.preparedRevision || held->second.preparedRevision == grid->preparedGeometryRevision)) {
				if (candidate.heldKey)
					ThreadHeldCache().Remember(*candidate.heldKey, HoldScope(holdEpoch.load(std::memory_order_relaxed), *grid), held->second.preparedRevision);
				return;
			}
			if (frame - lastObservationPrune > kObservationPruneIntervalFrames) {
				lastObservationPrune = frame;
				std::erase_if(stableObservations, [frame](const auto& entry) {
					return frame - entry.second.frame > kObservationPruneIntervalFrames;
				});
			}
			Observation* observation = nullptr;
			try {
				observation = &stableObservations[objectKey];
			} catch (...) {
				return;
			}
			auto& seen = *observation;
			if (seen.identity != id) {
				seen = { id, frame, 1u };
			} else if (seen.frame != frame) {
				if (frame - seen.frame > kStableObservationMaxGapFrames)
					seen.count = 0;
				seen.frame = frame;
				seen.count = std::min(seen.count + 1u, kStableObservationCount);
			}
			if (seen.count < kStableObservationCount)
				return;
			const auto scheduler = DX12::PeekTaskScheduler();
			if (!scheduler || outstanding >= DX12::TaskLaneQueueLimit(DX12::TaskLane::RuntimeGeometry, scheduler->Capacity()) + scheduler->Capacity())
				return;
			try {
				if (const auto record = captured.find(objectKey); record != captured.end() && record->second.identity == id && record->second.preparedRevision)
					covering = record->second.covering;
				if (candidate.illuminationGeometry && covering.expired()) {
					if (copyFrame != frame) {
						copyFrame = frame;
						copyBytes = 0;
						copyUs = 0;
					}
					if (copyBytes && (copyUs >= kIlluminationCopyUs || copyBytes + bytes > kIlluminationCopyBytes))
						return;
					copyBytes += bytes;
					copyStart = Util::GetQpcTicks();
					for (auto& slot : recycled) {
						if (slot.vertices.capacity() >= vertexBytes && slot.indices.capacity() >= indexCount) {
							streams.vertices.swap(slot.vertices);
							streams.indices.swap(slot.indices);
							break;
						}
					}
				}
				captured.try_emplace(objectKey);
				trackedObjects[uintptr_t(candidate.objectIdentity)] = { objectKey, participation, candidate.source };
				MarkTracked(uintptr_t(candidate.objectIdentity));
				pending.insert(objectKey);
			} catch (...) {
				return;
			}
			++outstanding;
			admittedGeneration = generation;
		}

		bool transferred = false;
		const SKSE::stl::scope_exit reservation([&]() noexcept {
			if (!transferred)
				Complete(admittedGeneration, objectKey, id, {});
		});
		try {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return;
			const bool recheck = !covering.expired();
			DX12::PreparationMemoryReservation allocation((recheck ? 0 : bytes) + sizeof(Packet));
			if (!allocation)
				return;
			Packet packet;
			packet.identity = id;
			packet.runtimeObjectKey = stableKey;
			packet.primaryReceiver = candidate.primaryReceiver;
			packet.shadowCaster = candidate.shadowCaster;
			packet.casterSource = { uintptr_t(candidate.objectIdentity), reinterpret_cast<uintptr_t>(candidate.vertices),
				reinterpret_cast<uintptr_t>(candidate.indices), candidate.vertexCount, uint32_t(indexCount), candidate.stride, 0 };
			packet.sourceCenter = center;
			packet.transform = candidate.transform;
			packet.stride = candidate.stride;
			packet.vertexCount = candidate.vertexCount;
			packet.recheck = recheck;
			packet.batchPublication = candidate.illuminationGeometry != nullptr;
			packet.source = candidate.source;
			if (recheck) {
				packet.covering = std::move(covering);
			} else {
				if (candidate.illuminationGeometry) {
					const auto& runtime = candidate.illuminationGeometry->GetGeometryRuntimeData();
					packet.illumination = std::make_shared<const DX12::IlluminationSource>(
						DX12::CaptureIlluminationSource(runtime.shaderProperty.get(), runtime.vertexDesc,
							!candidate.primaryReceiver && !candidate.shadowCaster ? runtime.alphaProperty.get() : nullptr, candidate.illuminationGeometry));
				}
				packet.vertices.swap(streams.vertices);
				packet.indices.swap(streams.indices);
				packet.vertices.resize(static_cast<size_t>(vertexBytes));
				std::memcpy(packet.vertices.data(), candidate.vertices, packet.vertices.size());
				packet.indices.assign(candidate.indices, candidate.indices + indexCount);
			}
			packet.generation = admittedGeneration;
			packet.objectKey = objectKey;
			bool flush = false;
			{
				std::scoped_lock lock(mutex);
				if (closing || generation != admittedGeneration || activeCenter != center || activeSize != grid->size)
					return;
				if (copyStart && copyFrame == frame) {
					copyUs += Util::QpcElapsedUs(copyStart, Util::GetQpcTicks(), Util::GetQpcFrequency());
					TracyPlot("DX12.RuntimeGeometry.CopyUs", copyUs);
					TracyPlot("DX12.RuntimeGeometry.CopyBytes", int64_t(copyBytes));
				}
				staged.push_back(std::move(packet));
				transferred = true;
				flush = staged.size() >= kPacketsPerBatch;
			}
			if (flush)
				Flush();
		} catch (...) {
		}
	}

	void RuntimeGeometryCapture::Flush()
	{
		std::shared_ptr<std::vector<Packet>> batch;
		try {
			std::scoped_lock lock(mutex);
			if (closing || staged.empty())
				return;
			batch = std::make_shared<std::vector<Packet>>();
			batch->swap(staged);
		} catch (...) {
			return;
		}
		const auto scheduler = DX12::PeekTaskScheduler();
		bool accepted = false;
		try {
			if (scheduler)
				accepted = scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [this, scheduler, batch] {
					TracyPlot("DX12.RuntimeGeometry.BatchSize", int64_t(batch->size()));
					if (std::ranges::all_of(*batch, &Packet::batchPublication)) {
						PublishBatch(*batch);
						return;
					}
					for (auto& packet : *batch) {
						CaptureResult result;
						const SKSE::stl::scope_exit completion([&]() noexcept {
							Complete(packet.generation, packet.objectKey, packet.identity, result, &packet);
						});
						try {
							if (globals::game::quitGame) {
								scheduler->RecordCancellation(DX12::TaskLane::RuntimeGeometry);
								continue;
							}
							result = Process(packet);
						} catch (...) {
							logger::warn("[DX12] Runtime geometry conversion failed");
						}
					}
				});
		} catch (...) {}
		if (!accepted)
			for (const auto& packet : *batch)
				Complete(packet.generation, packet.objectKey, packet.identity, {});
	}

	void RuntimeGeometryCapture::Complete(uint64_t epoch, uint64_t objectKey, uint64_t identity, CaptureResult result, Packet* recycle) noexcept
	{
		std::scoped_lock lock(mutex);
		if (generation == epoch) {
			// Only recycle CPU snapshots after the worker has finished decoding them.
			if (recycle && recycle->illumination && recycle->vertices.capacity() +
				    recycle->indices.capacity() * sizeof(uint16_t) <= kIlluminationCopyBytes / recycled.size()) {
				for (auto& slot : recycled) {
					if (slot.vertices.capacity() < recycle->vertices.capacity() &&
					    slot.indices.capacity() < recycle->indices.capacity()) {
						slot.vertices.swap(recycle->vertices);
						slot.indices.swap(recycle->indices);
						break;
					}
				}
			}
			pending.erase(objectKey);
			if (canceled.erase(objectKey))
				result.keep = false;
			if (auto it = captured.find(objectKey); it != captured.end()) {
				if (result.keep) {
					if (it->second.identity && (it->second.identity != identity || (!it->second.preparedRevision && result.preparedRevision)))
						Invalidate();
					it->second = { identity, result.preparedRevision, std::move(result.covering) };
				} else if (!it->second.identity) {
					captured.erase(it);
				} else {
					it->second.covering.reset();
				}
			}
		}
		--outstanding;
		finished.notify_all();
	}

	void RuntimeGeometryCapture::PublishBatch(std::span<Packet> batch) noexcept
	{
		std::vector<CaptureResult> results;
		bool committed = false;
		const SKSE::stl::scope_exit completion([&]() noexcept {
			for (size_t i = 0; i < batch.size(); ++i) {
				auto& packet = batch[i];
				Complete(packet.generation, packet.objectKey, packet.identity,
					committed ? std::move(results[i]) : CaptureResult{}, &packet);
			}
		});
		try {
			if (globals::game::quitGame)
				return;
			results.resize(batch.size());
			std::vector<DX12::RuntimeUpdate> updates(batch.size());
			for (size_t i = 0; i < batch.size(); ++i)
				results[i] = Process(batch[i], &updates[i]);

			// Only workers serialize grid copies. A conflicting placement or tile change retries on observation.
			std::scoped_lock publication(publicationMutex);
			auto& resources = globals::features::dx12Resources();
			const auto source = resources.GetGrid();
			if (!source || source->requested.front().scope != batch.front().sourceCenter.scope)
				return;
			const auto next = DX12::StageRuntimeUpdates(*source, updates);
			for (size_t i = 0; i < updates.size(); ++i) {
				auto& entry = updates[i];
				if (entry.covered)
					results[i] = { true, source->preparedGeometryRevision, std::move(entry.covering) };
				else if (entry.shape)
					results[i] = { true, 0 };
				else if (results[i].preparedRevision != source->preparedGeometryRevision)
					results[i] = {};
			}
			{
				ZoneScopedN("DX12::RuntimeGeometry::CommitBatch");
				std::scoped_lock lock(mutex);
				if (closing || std::ranges::any_of(batch, [&](const Packet& p) {
						return p.generation != generation || canceled.contains(p.objectKey);
					}))
					return;
				committed = resources.CommitRuntimeUpdates(source, next);
			}
			TracyPlot("DX12.RuntimeGeometry.BatchConflict", int64_t(!committed));
			if (committed && next)
				if (const auto scheduler = DX12::PeekTaskScheduler())
					scheduler->RecordPublication(DX12::TaskLane::RuntimeGeometry);
		} catch (...) {
			try {
				logger::warn("[DX12] Illumination runtime geometry batch failed");
			} catch (...) {}
		}
	}

	RuntimeGeometryCapture::CaptureResult RuntimeGeometryCapture::Process(const Packet& packet, DX12::RuntimeUpdate* update)
	{
		{
			std::scoped_lock lock(mutex);
			if (closing || packet.generation != generation || (update && canceled.contains(packet.objectKey)))
				return {};
		}
		if (packet.recheck) {
			const auto covering = packet.covering.lock();
			const auto grid = globals::features::dx12Resources().GetGrid();
			if (!covering || !grid || !grid->preparedGeometry || grid->requested.front().scope != packet.sourceCenter.scope ||
				!grid->preparedGeometry->Holds(covering.get()))
				return {};
			return { true, grid->preparedGeometryRevision, covering };
		}
		DX12::PreparationMemoryReservation allocation(uint64_t(packet.vertexCount) * sizeof(float3) +
													  (packet.illumination ? packet.illumination->DecodedBytes(packet.vertexCount) : 0) +
													  uint64_t(packet.indices.size()) * sizeof(uint32_t) + sizeof(DX12::Shape));
		if (!allocation)
			return {};
		auto shape = std::make_shared<DX12::Shape>();
		shape->identity = packet.identity;
		shape->runtimeObjectKey = packet.runtimeObjectKey;
		shape->casterSource = packet.casterSource;
		shape->primaryReceiver = packet.primaryReceiver;
		shape->shadowCaster = packet.shadowCaster;
		shape->transform = packet.transform;
		shape->source = packet.source;
		if (!DX12::IsInvertibleTransform3x4(shape->transform))
			return {};
		shape->positions.reserve(packet.vertexCount);
		DX12::PreparationBounds bounds;
		const auto& t = shape->transform;
		for (uint32_t i = 0; i < packet.vertexCount; ++i) {
			float xyz[3];
			std::memcpy(xyz, packet.vertices.data() + size_t(i) * packet.stride, sizeof(xyz));
			const double x = double(t[0]) * xyz[0] + double(t[1]) * xyz[1] + double(t[2]) * xyz[2] + t[3];
			const double y = double(t[4]) * xyz[0] + double(t[5]) * xyz[1] + double(t[6]) * xyz[2] + t[7];
			if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]) || !std::isfinite(x) || !std::isfinite(y))
				return {};
			bounds.Include(x, y);
			shape->positions.push_back({ xyz[0], xyz[1], xyz[2] });
		}
		if (!std::ranges::all_of(packet.indices, [&](uint16_t index) { return index < packet.vertexCount; }))
			return {};
		shape->indices.assign(packet.indices.begin(), packet.indices.end());
		if (packet.illumination)
			shape->illumination = packet.illumination->Decode(packet.vertices, packet.stride);
		shape->mesh = DX12::MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)));
		if (update) {
			update->shape = std::move(shape);
			update->bounds = bounds;
			return {};
		}

		const auto grid = globals::features::dx12Resources().GetGrid();
		if (!grid || !grid->requested.front().scope ||
			grid->requested.front().scope != packet.sourceCenter.scope) {
			return {};
		}
		std::weak_ptr<const DX12::Shape> covering;
		const bool prepared = grid->preparedGeometryRevision && DX12::ContainsPreparedGeometry(*grid, *shape, &covering);
		std::scoped_lock lock(mutex);
		if (closing || packet.generation != generation || canceled.contains(packet.objectKey))
			return {};
		if (prepared && globals::features::dx12Resources().RemoveRuntimeShape(packet.casterSource.geometry,
							packet.sourceCenter.scope, grid->preparedGeometryRevision))
			return { true, grid->preparedGeometryRevision, std::move(covering) };
		const auto publication = globals::features::dx12Resources().PublishRuntimeShape(
			std::move(shape), bounds, packet.sourceCenter.scope);
		const bool published = publication == DX12::RuntimeShapePublication::Published;
		if (published) {
			if (const auto scheduler = DX12::PeekTaskScheduler())
				scheduler->RecordPublication(DX12::TaskLane::RuntimeGeometry);
		}
		if (publication == DX12::RuntimeShapePublication::OutsideTiles)
			return { globals::features::dx12Resources().RemoveRuntimeShape(packet.casterSource.geometry, packet.sourceCenter.scope), 0 };
		return { published, 0 };
	}
}
