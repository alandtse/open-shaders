#include "IlluminationWorld.h"

#include "AdaptiveWorkloadBudget.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "IlluminationMaterialCapture.h"
#include "IlluminationReadback.h"
#include "IlluminationSettings.h"
#include "IlluminationVegetation.h"
#include "NativeGeometryPolicy.h"
#include "ScenePrepEngineBridge.h"
#include "State.h"
#include "SystemMemoryBudget.h"
#include "Utils/Game.h"
#include "Utils/Hash.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <unordered_set>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kScanIntervalFrames = 12;
		constexpr uint32_t kBacklogIntervalFrames = 3;
		constexpr size_t kWorldShapeLimit = 2048;
		constexpr double kScanSliceUs = 350.0;
		constexpr uint64_t kCopySlice = 1ull << 20;
		constexpr uint64_t kCaptureBytes = 4ull << 20;
		constexpr uint64_t kDecodedBytes = 64ull << 20;
		constexpr size_t kReadbacksPerBatch = 64;
		constexpr size_t kReadbackRegions = 4096;

		using ShapePtr = std::shared_ptr<const DX12::Shape>;
		using Snapshots = std::unordered_map<uintptr_t, ShapePtr>;

		struct Capture
		{
			DX12::CasterSource caster;
			uint64_t identity;
			std::array<float, 12> transform;
			DX12::IlluminationSource material;
			std::vector<uint8_t> vertices;
			std::vector<uint16_t> indices;
		};

		struct Batch
		{
			static_assert(std::is_nothrow_move_constructible_v<Capture>);
			std::vector<Capture> captures;
			IlluminationReadback readback{ kReadbackRegions };
			bool submitted = false;

			bool Snapshot(const RE::BSGraphics::TriShape& mesh, std::span<const IlluminationSlice> slices)
			{
				auto& capture = captures.back();
				if (!readback.Snapshot(Util::AsReal(mesh.vertexBuffer), mesh.rawVertexData, capture.vertices.data(), capture.vertices.size()))
					return false;
				size_t offset = 0;
				for (const auto slice : slices) {
					if (!readback.Snapshot(Util::AsReal(mesh.indexBuffer), mesh.rawIndexData, capture.indices.data() + offset,
							size_t(slice.count) * sizeof(uint16_t), size_t(slice.first) * sizeof(uint16_t)))
						return false;
					offset += slice.count;
				}
				return true;
			}

			Snapshots results;
			std::atomic<bool> complete = false;

			void Decode() noexcept
			{
				try {
					for (const auto& source : captures) {
						const auto count = source.caster.vertexCount;
						DX12::PreparationMemoryReservation reservation(sizeof(DX12::Shape) + count * sizeof(float3) + source.material.DecodedBytes(count) +
																	   source.indices.size() * sizeof(uint32_t));
						if (!reservation)
							continue;
						auto shape = std::make_shared<DX12::Shape>();
						if (!DX12::DecodeRawMeshBuffers(source.vertices.data(), count, source.caster.stride, source.indices.data(), 0,
								uint32_t(source.indices.size()), shape->positions, shape->indices))
							continue;
						shape->identity = source.identity;
						shape->casterSource = source.caster;
						shape->primaryReceiver = shape->shadowCaster = false;
						shape->transform = source.transform;
						shape->mesh = DX12::MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)));
						shape->illumination = source.material.Decode(source.vertices, source.caster.stride);
						results.emplace(source.caster.geometry, std::move(shape));
					}
				} catch (...) {
					ReportDecodeFailure("world");
				}
				complete.store(true, std::memory_order_release);
			}
		};

		bool ActiveSlices(RE::BSGeometry& geometry, uint32_t triangles, std::vector<IlluminationSlice>& slices)
		{
			slices.clear();
			if (auto* segmented = geometry.AsSubIndexTriShape()) {
				const auto& segments = segmented->GetSubIndexedTrishapeRuntimeData();
				if (!segments.segmentData)
					return false;
				for (uint32_t i = 0; i < (segments.nonSegmented ? 1u : segments.numSegments); ++i) {
					const auto& range = segments.segmentData[i];
					if (!AddIlluminationSegment(slices, triangles, bool(range.flags), segments.nonSegmented, range.index, range.numTris))
						return false;
				}
				return !slices.empty();
			}
			if (geometry.GetType() == RE::BSGeometry::Type::kMeshLODTriShape) {
				const auto& counts = static_cast<const RE::BSMeshLODTriShape&>(geometry).GetMeshLODTriShapeRuntimeData().lodTriangleCounts;
				const auto slice = DX12::ResolveMeshLODSlice(geometry.GetLODMode(), counts, triangles);
				if (!slice)
					return false;
				slices.push_back({ slice->first, slice->second });
				return true;
			}
			return AddIlluminationSegment(slices, triangles, true, true, 0, triangles);
		}

		struct Scan
		{
			Scan(std::shared_ptr<const DX12::Grid> snapshot, const Snapshots& kept, float reach) :
				source(std::move(snapshot)), grid(*source), cached(kept), distance(reach) {}

			std::shared_ptr<const DX12::Grid> source;
			const DX12::Grid& grid;
			const Snapshots& cached;
			std::shared_ptr<const Batch> decodedBatch;
			bool changed = false;
			uint32_t frame = 0;
			float distance;
			uint32_t ownerHandle = 0;
			uint64_t decoded = 0, copied = 0;
			size_t readbacks = 0, deferred = 0, rejected = 0;
			std::vector<IlluminationSlice> slices;
			std::unordered_set<uintptr_t> seen;
			Snapshots live;
			std::shared_ptr<Batch> batch = std::make_shared<Batch>();

			void Visit(RE::NiAVObject* object, uint32_t depth = 0, bool readbackOnly = false)
			{
				if (!object || object->GetAppCulled() || seen.size() >= kWorldShapeLimit)
					return;
				if (depth > DX12::kMaxSceneGraphDepth) {
					++rejected;
					return;
				}
				if (readbackOnly && object->GetControllers())
					return;
				if (auto* node = object->AsNode()) {
					DX12::ForEachDrawnChild(*node, [&](RE::NiAVObject* child, bool) {
						Visit(child, depth + 1, readbackOnly);
					});
				} else if (auto* geometry = object->AsGeometry()) {
					Inspect(*geometry, readbackOnly);
				}
			}

			void Inspect(RE::BSGeometry& geometry, bool readbackOnly)
			{
				const auto& bound = geometry.worldBound;
				const auto& center = grid.requested.front();
				const auto reach = distance + bound.radius + double(grid.size) * 1.5;
				if (!std::isfinite(reach) || bound.radius < 0 ||
					(!grid.wholeCell && (std::abs(bound.center.x - (double(center.x) + 0.5) * grid.size) > reach ||
											std::abs(bound.center.y - (double(center.y) + 0.5) * grid.size) > reach)))
					return;
				auto* tri = geometry.AsTriShape();
				if (!tri || geometry.AsDynamicTriShape() || !IsSupportedRigidGeometryType(geometry.GetType().get()))
					return;
				const auto& runtime = geometry.GetGeometryRuntimeData();
				const auto* mesh = runtime.rendererData;
				const auto* property = runtime.shaderProperty.get();
				if (!mesh || runtime.skinInstance || !IsLightingProperty(property))
					return;
				const bool readback = NeedsWorldReadback(mesh->rawVertexData, mesh->rawIndexData, mesh->vertexBuffer, mesh->indexBuffer);
				if (!readback && (readbackOnly || !mesh->rawVertexData || !mesh->rawIndexData))
					return;
				using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
				if (property->flags.any(Flag::kCloudLOD, Flag::kMenuScreen))
					return;
				if (!ExtendIlluminationCoverage(geometry, ClassifyGeometryWithRuntime(geometry, runtime, false, false, frame, true), frame))
					return;
				auto desc = runtime.vertexDesc;
				const auto counts = tri->GetTrishapeRuntimeData();
				const uint32_t stride = desc.GetSize();
				if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
					!counts.vertexCount || !counts.triangleCount || counts.vertexCount > UINT16_MAX || counts.triangleCount > UINT16_MAX ||
					!ActiveSlices(geometry, counts.triangleCount, slices))
					return;
				const auto transform = DX12::TransformToRows3x4(DX12::FromNiTransform(geometry.world));
				if (!DX12::IsInvertibleTransform3x4(transform))
					return;
				const auto key = reinterpret_cast<uintptr_t>(&geometry);
				uint64_t signature = Util::Fnv1a64("illumination-world");
				Util::AppendFnv1a64LittleEndian(signature, key);
				Util::AppendFnv1a64LittleEndian(signature, ownerHandle);
				Util::AppendFnv1a64LittleEndian(signature, reinterpret_cast<uintptr_t>(mesh->rawVertexData));
				Util::AppendFnv1a64LittleEndian(signature, reinterpret_cast<uintptr_t>(mesh->rawIndexData));
				if (readback) {
					Util::AppendFnv1a64LittleEndian(signature, reinterpret_cast<uintptr_t>(mesh->vertexBuffer));
					Util::AppendFnv1a64LittleEndian(signature, reinterpret_cast<uintptr_t>(mesh->indexBuffer));
				}
				Util::AppendFnv1a64LittleEndian(signature, reinterpret_cast<uintptr_t>(property->material));
				if (DX12::IlluminationTerrain::IsTerrain(property))
					Util::AppendFnv1a64LittleEndian(signature, DX12::IlluminationTerrainRevision(&geometry));
				else
					Util::AppendFnv1a64LittleEndian(signature, DX12::IlluminationMaterialRevision(property));
				if (runtime.alphaProperty) {
					Util::AppendFnv1a64LittleEndian(signature, uint32_t(runtime.alphaProperty->alphaFlags));
					Util::AppendFnv1a64Byte(signature, runtime.alphaProperty->alphaThreshold);
				}
				Util::AppendFnv1a64LittleEndian(signature, std::bit_cast<uint64_t>(desc));
				Util::AppendFnv1a64LittleEndian(signature, uint32_t(counts.vertexCount));
				for (float value : transform)
					Util::AppendFnv1a64LittleEndian(signature, std::bit_cast<uint32_t>(value));
				uint64_t indices = 0;
				for (const auto slice : slices) {
					indices += slice.count;
					Util::AppendFnv1a64LittleEndian(signature, slice.first);
					Util::AppendFnv1a64LittleEndian(signature, slice.count);
				}
				const auto geometryBytes = sizeof(DX12::Shape) + counts.vertexCount * sizeof(float3) + indices * sizeof(uint32_t);
				if (indices > uint64_t(counts.triangleCount) * 3u || !seen.insert(key).second)
					return;
				const auto match = [&](const Snapshots& shapes) -> ShapePtr {
					const auto found = shapes.find(key);
					return found != shapes.end() && found->second->identity == signature ? found->second : nullptr;
				};
				auto ready = match(cached);
				if (!ready && decodedBatch) {
					ready = match(decodedBatch->results);
					changed |= bool(ready);
				}
				if (ready) {
					const auto bytes = geometryBytes + ready->ShadingBytes();
					if (decoded + bytes <= kDecodedBytes) {
						live.emplace(key, std::move(ready));
						decoded += bytes;
					} else {
						++deferred;
					}
					return;
				}
				const size_t vertexBytes = size_t(stride) * counts.vertexCount;
				const auto cost = vertexBytes + indices * sizeof(uint16_t);
				if ((copied && copied + cost > kCaptureBytes) || (readback && readbacks >= kReadbacksPerBatch)) {
					++deferred;
					return;
				}
				auto material = DX12::CaptureIlluminationSource(property, desc, runtime.alphaProperty.get(), &geometry);
				const auto bytes = geometryBytes + material.DecodedBytes(counts.vertexCount);
				const auto staging = (mesh->rawVertexData ? 0 : vertexBytes) + (mesh->rawIndexData ? 0 : indices * sizeof(uint16_t));
				DX12::PreparationMemoryReservation memory(cost + staging);
				if (!memory || decoded + bytes > kDecodedBytes) {
					++deferred;
					return;
				}
				auto& capture = batch->captures.emplace_back();
				capture.caster = { key, DX12::CasterStreamIdentity(mesh->rawVertexData, mesh->vertexBuffer),
					DX12::CasterStreamIdentity(mesh->rawIndexData, mesh->indexBuffer), counts.vertexCount, uint32_t(indices),
					stride, slices.size() == 1 ? slices.front().first : UINT32_MAX };
				capture.identity = signature;
				capture.transform = transform;
				capture.material = std::move(material);
				capture.vertices.resize(vertexBytes);
				capture.indices.resize(indices);
				const auto checkpoint = batch->readback.Size();
				if (!batch->Snapshot(*mesh, slices)) {
					batch->readback.Rollback(checkpoint);
					batch->captures.pop_back();
					++rejected;
					return;
				}
				readbacks += readback;
				copied += cost;
				decoded += bytes;
			}

			struct Candidate
			{
				double distance;
				RE::ObjectRefHandle handle;
			};

			std::vector<Candidate> owners;
			std::unordered_set<uint32_t> resolved;
			size_t nextTile = 0, nextReference = 0, nextOwner = 0;
			bool sorted = false;
			uint32_t nextLand = 0;
			bool lodLandDone = false;

			struct LodCursor
			{
				uintptr_t node = 0;
				uint32_t child = 0;
			};
			std::array<LodCursor, DX12::kMaxSceneGraphDepth> path{};

			// Reacquire every node from the live root. No engine pointer survives a slice.
			bool VisitLod(RE::NiAVObject* root, const auto& spent, uint32_t depth = 0, bool readbackOnly = false)
			{
				if (!root || root->GetAppCulled() || (readbackOnly && root->GetControllers()) || seen.size() >= kWorldShapeLimit)
					return true;
				auto* node = root->AsNode();
				if (!node || depth >= path.size()) {
					if (spent())
						return false;
					Visit(root, depth, readbackOnly);
					return true;
				}
				auto& cursor = path[depth];
				const auto id = reinterpret_cast<uintptr_t>(node);
				if (cursor.node != id) {
					if (spent())
						return false;
					if (cursor.node)
						std::fill(path.begin() + depth, path.end(), LodCursor{});
					cursor = { id, 0 };
				}
				uint32_t index = 0;
				bool done = true;
				DX12::ForEachDrawnChild(*node, [&](RE::NiAVObject* child, bool) {
					if (!done || index++ < cursor.child)
						return;
					done = VisitLod(child, spent, depth + 1, readbackOnly);
					if (done)
						++cursor.child;
				});
				if (done)
					cursor = {};
				return done;
			}

			bool GatherOwners(const Util::PlayerSpatialLocation& location, int64_t start, int64_t frequency)
			{
				constexpr size_t kOwnersPerSliceCheck = 32;
				size_t taken = 0;
				while (nextTile < grid.resident.size()) {
					const auto& tile = grid.resident[nextTile];
					if (tile && tile->worldReadbacks) {
						const auto& items = *tile->worldReadbacks;
						while (nextReference < items.size()) {
							if (taken && taken % kOwnersPerSliceCheck == 0 &&
							    Util::QpcElapsedUs(start, Util::GetQpcTicks(), frequency) >= kScanSliceUs)
								return false;
							const auto& [handle, bound] = items[nextReference++];
							++taken;
							if (!resolved.insert(handle.native_handle()).second)
								continue;
							const auto delta = bound.center - location.position;
							const Candidate candidate{ DX12::LightInfluenceDistance(delta.x, delta.y, delta.z, bound.radius), handle };
							if (owners.size() >= kMaxWorldReadbackOwners) {
								if (candidate.distance >= owners.front().distance)
									continue;
								std::ranges::pop_heap(owners, {}, &Candidate::distance);
								owners.pop_back();
							}
							owners.push_back(candidate);
							std::ranges::push_heap(owners, {}, &Candidate::distance);
						}
					}
					++nextTile;
					nextReference = 0;
				}
				TracyPlot("DX12.Illumination.WorldOwners", int64_t(resolved.size()));
				TracyPlot("DX12.Illumination.WorldOwnersOverLimit", int64_t(resolved.size() - owners.size()));
				std::ranges::sort_heap(owners, {}, &Candidate::distance);
				sorted = true;
				return true;
			}

			bool Advance(const Util::PlayerSpatialLocation& location, uint32_t currentFrame, int64_t start)
			{
				frame = currentFrame;
				const auto initialBytes = copied;
				const auto frequency = Util::GetQpcFrequency();
				if (!sorted && !GatherOwners(location, start, frequency))
					return false;
				bool visited = false;
				const auto spent = [&] {
					if (!std::exchange(visited, true))
						return false;
					return copied - initialBytes >= kCopySlice ||
					       Util::QpcElapsedUs(start, Util::GetQpcTicks(), frequency) >= kScanSliceUs;
				};
				while (nextOwner < owners.size()) {
					if (seen.size() >= kWorldShapeLimit)
						return true;
					if (spent())
						return false;
					const auto& owner = owners[nextOwner++];
					if (ownerHandle != owner.handle.native_handle()) {
						path = {};
						ownerHandle = owner.handle.native_handle();
					}
					const auto ref = owner.handle.get();
					if (!ref || ref->IsDisabled() || ref->IsDeleted() || ref->IsDynamicForm() || !ref->Is3DLoaded() ||
						!ref->GetBaseObject() || IsPlacedMover(ref->GetBaseObject()))
						continue;
					const auto* cell = ref->GetParentCell();
					if (!cell || !cell->IsAttached() || (location.worldspace ? !cell->IsExteriorCell() || ref->GetWorldspace() != location.worldspace : cell != location.cell))
						continue;
					const RE::NiPointer<RE::NiAVObject> root(ref->Get3D());
					if (!VisitLod(root.get(), spent, 0, true)) {
						--nextOwner;
						return false;
					}
				}
				if (ownerHandle) {
					ownerHandle = 0;
					path = {};
				}
				if (!location.worldspace || seen.size() >= kWorldShapeLimit)
					return true;
				if (const auto exterior = Util::GetExteriorGrid()) {
					const auto side = uint32_t(exterior->width);
					while (nextLand < side * side) {
						if (spent())
							return false;
						const auto cell = nextLand++;
						if (const auto* land = Util::GetLoadedLand(*exterior, cell / side, cell % side)) {
							for (uint32_t q = 0; q < std::size(land->loadedData->mesh); ++q) {
								if (auto* node = land->loadedData->mesh[q])
									Visit(node);
								else
									Visit(land->loadedData->geom[q].get());
							}
						}
					}
				}
				if (!lodLandDone) {
					if (!VisitLod(RE::BGSTerrainManager::GetLODLandRoot().get(), spent))
						return false;
					lodLandDone = true;
					path = {};
				}
				return VisitLod(RE::BGSTerrainManager::GetLODObjectRoot().get(), spent);
			}
		};
	}

	struct IlluminationWorld::State
	{
		DX12::SubcellKey center;
		uint32_t lastScan = 0, lastVegetationScan = 0;
		bool scanned = false, exterior = false, grassNext = false;
		DX12::SubcellKey vegetationCenter;
		std::unique_ptr<Scan> scan;
		std::array<std::shared_ptr<const std::vector<DX12::WorldReadbackOwner>>, DX12::kGridCapacity> owners;
		uint64_t baseRevision = 0;
		Snapshots cached;
		IlluminationVegetation vegetation;
		std::shared_ptr<Batch> pending;
		std::shared_ptr<const DX12::Grid> augmented;
	};

	std::shared_ptr<const DX12::Grid> IlluminationWorld::Attach(std::shared_ptr<const DX12::Grid> grid)
	{
		pendingGrid = grid;
		if (!state || !grid || state->center.scope != grid->requested.front().scope)
			return grid;
		auto& world = *state;
		if (world.cached.empty() && world.vegetation.Empty())
			return grid;
		if (!world.augmented || world.baseRevision != grid->geometryRevision) {
			auto next = std::make_shared<DX12::Grid>(*grid);
			next->illuminationWorld.reserve(world.cached.size());
			for (const auto& [_, shape] : world.cached)
				next->illuminationWorld.push_back(shape);
			world.vegetation.Append(next->illuminationWorld);
			world.baseRevision = grid->geometryRevision;
			next->illuminationBaseRevision = world.baseRevision;
			next->geometryRevision = DX12::NextGeometryRevision();
			world.augmented = std::move(next);
		}
		return world.augmented;
	}

	void IlluminationWorld::Capture(uint32_t frame, const DX12::IlluminationSettings& settings)
	{
		const auto grid = std::move(pendingGrid);
		if (!grid)
			return;
		if (!grid->size || !grid->requested.front().scope ||
			!globals::state || !globals::d3d::device || !globals::d3d::context) {
			Reset();
			return;
		}
		const auto* manager = RE::BGSTerrainManager::GetActiveManager();
		if (globals::state->isMapMenuOpen || (manager && manager->mapMode))
			return;
		const auto active = DX12::IlluminationPlan(settings).active;
		const float distance = std::max({ float(grid->size), (active & kHitGI) ? settings.giDistance : 0.f,
			(active & kHitAO) ? settings.aoRadius : 0.f, (active & kHitReflection) ? settings.reflectionDistance : 0.f });
		if (!std::isfinite(distance) || distance <= 0.f) {
			Reset();
			return;
		}
		const auto center = grid->requested.front();
		if (!state || state->center.scope != center.scope) {
			state = std::make_shared<State>();
			state->center = center;
		}
		auto& world = *state;
		const auto changedOwners = !std::ranges::equal(grid->resident, world.owners, {}, [](const auto& tile) { return tile ? tile->worldReadbacks.get() : nullptr; }, [](const auto& owners) { return owners.get(); });
		const auto interval = world.pending || changedOwners ? kBacklogIntervalFrames : kScanIntervalFrames;
		const bool due = center != world.vegetationCenter || frame - world.lastVegetationScan >= kScanIntervalFrames / 2;
		const bool trees = (due || world.vegetation.Pending(!world.grassNext)) ? !world.grassNext : world.grassNext;
		if (world.exterior && (due || world.vegetation.Pending(trees))) {
			[[maybe_unused]] const auto start = Util::GetQpcTicks();
			if (world.vegetation.Update(*grid, distance, trees))
				world.augmented.reset();
			TracyPlot("DX12.Illumination.VegetationUs", Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()));
			world.grassNext = trees;
			if (due) {
				world.vegetationCenter = center;
				world.lastVegetationScan = frame;
			}
		}
		if (world.scan && (world.scan->grid.requested.front() != center || world.scan->grid.size != grid->size ||
			world.scan->grid.wholeCell != grid->wholeCell || world.scan->distance != distance))
			world.scan.reset();
		if ((!world.scanned || world.scan || center != world.center || frame - world.lastScan >= interval) &&
			(!world.pending || world.pending->complete.load(std::memory_order_acquire))) {
			ZoneScopedN("DX12.Illumination.GatherWorld");
			const auto start = Util::GetQpcTicks();
			const auto location = Util::GetPlayerSpatialLocation();
			if (!location || !location->cell->IsAttached() || (location->cell->IsExteriorCell() && !location->worldspace) ||
				center.scope != (location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID())) {
				Reset();
				return;
			}
			world.exterior = bool(location->worldspace);
			if (!world.scan) {
				world.scan = std::make_unique<Scan>(grid, world.cached, distance);
				if (world.pending)
					world.scan->decodedBatch = world.pending;
				world.lastScan = frame;
			}
			auto& scan = *world.scan;
			const bool finished = scan.Advance(*location, frame, start);
			TracyPlot("DX12.Illumination.WorldScanUs", Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()));
			TracyPlot("DX12.Illumination.OwnersRemaining", int64_t(scan.owners.size() - scan.nextOwner));
			if (!finished)
				return;
			if (scan.changed || world.cached.size() != scan.live.size())
				world.augmented.reset();
			for (size_t i = 0; i < scan.grid.resident.size(); ++i)
				world.owners[i] = scan.grid.resident[i] ? scan.grid.resident[i]->worldReadbacks : nullptr;
			world.cached = std::move(scan.live);
			world.center = center;
			world.scanned = true;
			TracyPlot("DX12.Illumination.WorldReadbacks", int64_t(scan.readbacks));
			TracyPlot("DX12.Illumination.WorldInstances", int64_t(world.cached.size()));
			TracyPlot("DX12.Illumination.WorldDeferred", int64_t(scan.deferred));
			TracyPlot("DX12.Illumination.WorldRejected", int64_t(scan.rejected));
			TracyPlot("DX12.Illumination.WorldBytes", int64_t(scan.copied));
			auto previous = std::move(world.pending);
			if (!scan.batch->captures.empty() &&
				scan.batch->readback.Stage(globals::d3d::device, globals::d3d::context, "RaytracedIllumination::WorldReadback", previous ? &previous->readback : nullptr))
				world.pending = std::move(scan.batch);
			world.scan.reset();
		}
		if (world.pending && !world.pending->submitted && world.pending->readback.Ready(globals::d3d::context, world.pending->captures)) {
			auto scheduler = DX12::GetTaskScheduler();
			world.pending->submitted = scheduler &&
			                           scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [batch = world.pending] { batch->Decode(); });
		}
	}
}
