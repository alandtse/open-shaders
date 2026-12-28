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
#include "Utils/TracyZones.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kScanIntervalFrames = 12;
		constexpr uint32_t kBacklogIntervalFrames = 3;
		constexpr uint32_t kWorldDepth = 32;
		constexpr size_t kWorldShapeLimit = 2048;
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
					static Util::OnceFlag reported;
					if (reported.First())
						logger::warn("DX12 world geometry decode interrupted, retrying missing meshes on the next scan");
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
			const DX12::Grid& grid;
			const Snapshots& cached;
			uint32_t frame;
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
				if (!object || depth >= kWorldDepth || object->GetAppCulled() || seen.size() >= kWorldShapeLimit)
					return;
				if (readbackOnly && object->GetControllers())
					return;
				if (auto* node = object->AsNode()) {
					if (auto* selector = node->AsSwitchNode()) {
						const auto active = selector->GetSwitchRuntimeData().index;
						if (active >= 0 && size_t(active) < node->GetChildren().free_idx())
							Visit(node->GetChildren()[uint16_t(active)].get(), depth + 1, readbackOnly);
						return;
					}
					for (const auto& child : node->GetChildren())
						Visit(child.get(), depth + 1, readbackOnly);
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
				if (const auto found = cached.find(key); found != cached.end() && found->second->identity == signature) {
					const auto bytes = geometryBytes + found->second->ShadingBytes();
					if (decoded + bytes <= kDecodedBytes) {
						live.emplace(key, found->second);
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

			void GatherOwners(const Util::PlayerSpatialLocation& location)
			{
				struct Candidate
				{
					double distance;
					RE::ObjectRefHandle handle;
				};
				std::vector<Candidate> owners;
				std::unordered_set<uint32_t> resolved;
				for (const auto& tile : grid.resident) {
					if (!tile || !tile->worldReadbacks)
						continue;
					for (const auto& [handle, bound] : *tile->worldReadbacks) {
						if (!resolved.insert(handle.native_handle()).second)
							continue;
						const auto delta = bound.center - location.position;
						owners.push_back({ DX12::LightInfluenceDistance(delta.x, delta.y, delta.z, bound.radius), handle });
					}
				}
				TracyPlot("DX12.Illumination.WorldOwners", int64_t(owners.size()));
				const auto limit = std::min(owners.size(), kMaxWorldReadbackOwners);
				TracyPlot("DX12.Illumination.WorldOwnersOverLimit", int64_t(owners.size() - limit));
				std::ranges::partial_sort(owners, owners.begin() + limit, {}, &Candidate::distance);
				for (const auto& owner : std::span(owners).first(limit)) {
					if (seen.size() >= kWorldShapeLimit)
						break;
					const auto ref = owner.handle.get();
					if (!ref || ref->IsDisabled() || ref->IsDeleted() || ref->IsDynamicForm() || !ref->Is3DLoaded() ||
						!ref->GetBaseObject() || IsPlacedMover(ref->GetBaseObject()))
						continue;
					const auto* cell = ref->GetParentCell();
					if (!cell || !cell->IsAttached() || (location.worldspace ? !cell->IsExteriorCell() || ref->GetWorldspace() != location.worldspace : cell != location.cell))
						continue;
					const RE::NiPointer<RE::NiAVObject> root(ref->Get3D());
					ownerHandle = owner.handle.native_handle();
					Visit(root.get(), 0, true);
				}
				ownerHandle = 0;
			}

			void GatherExterior()
			{
				if (const auto exterior = Util::GetExteriorGrid()) {
					for (uint32_t x = 0; x < exterior->width; ++x) {
						for (uint32_t y = 0; y < exterior->width; ++y) {
							if (const auto* land = Util::GetLoadedLand(*exterior, x, y)) {
								for (uint32_t q = 0; q < std::size(land->loadedData->mesh); ++q) {
									if (auto* node = land->loadedData->mesh[q])
										Visit(node);
									else
										Visit(land->loadedData->geom[q].get());
								}
							}
						}
					}
				}
				Visit(RE::BGSTerrainManager::GetLODLandRoot().get());
				Visit(RE::BGSTerrainManager::GetLODObjectRoot().get());
			}
		};
	}

	struct IlluminationWorld::State
	{
		DX12::SubcellKey center;
		uint32_t lastScan = 0, lastVegetationScan = 0;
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
		const float distance = std::max({ float(grid->size), (active & (kHitGI | kHitSpecularGI)) ? settings.giDistance : 0.f,
			(active & kHitAO) ? settings.aoRadius : 0.f, (active & kHitReflection) ? settings.reflectionDistance : 0.f });
		if (!std::isfinite(distance) || distance <= 0.f) {
			Reset();
			return;
		}
		const auto center = grid->requested.front();
		if (!state || state->center.scope != center.scope)
			state = std::make_shared<State>();
		auto& world = *state;
		const auto changedOwners = !std::ranges::equal(grid->resident, world.owners, {}, [](const auto& tile) { return tile ? tile->worldReadbacks.get() : nullptr; }, [](const auto& owners) { return owners.get(); });
		const auto interval = world.pending || changedOwners ? kBacklogIntervalFrames : kScanIntervalFrames;
		if ((center != world.center || frame - world.lastScan >= interval) &&
			(!world.pending || world.pending->complete.load(std::memory_order_acquire))) {
			ZoneScopedN("DX12.Illumination.GatherWorld");
			const auto location = Util::GetPlayerSpatialLocation();
			if (!location || !location->cell->IsAttached() || (location->cell->IsExteriorCell() && !location->worldspace) ||
				center.scope != (location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID())) {
				Reset();
				return;
			}
			if (world.pending) {
				if (!world.pending->results.empty()) {
					world.cached.merge(world.pending->results);
					world.augmented.reset();
				}
				world.pending.reset();
			}
			Scan scan{ *grid, world.cached, frame, distance };
			scan.GatherOwners(*location);
			if (location->worldspace)
				scan.GatherExterior();
			if (location->worldspace && (center != world.center || frame - world.lastVegetationScan >= kScanIntervalFrames)) {
				if (world.vegetation.Update(*grid, distance))
					world.augmented.reset();
				world.lastVegetationScan = frame;
			}
			if (world.cached.size() != scan.live.size())
				world.augmented.reset();
			for (size_t i = 0; i < grid->resident.size(); ++i)
				world.owners[i] = grid->resident[i] ? grid->resident[i]->worldReadbacks : nullptr;
			world.cached = std::move(scan.live);
			world.center = center;
			world.lastScan = frame;
			TracyPlot("DX12.Illumination.WorldReadbacks", int64_t(scan.readbacks));
			TracyPlot("DX12.Illumination.WorldInstances", int64_t(world.cached.size()));
			TracyPlot("DX12.Illumination.WorldDeferred", int64_t(scan.deferred));
			TracyPlot("DX12.Illumination.WorldRejected", int64_t(scan.rejected));
			TracyPlot("DX12.Illumination.WorldBytes", int64_t(scan.copied));
			if (!scan.batch->captures.empty() &&
				scan.batch->readback.Stage(globals::d3d::device, globals::d3d::context, "RaytracedIllumination::WorldReadback"))
				world.pending = std::move(scan.batch);
		}
		if (world.pending && !world.pending->submitted && world.pending->readback.Ready(globals::d3d::context, world.pending->captures)) {
			auto scheduler = DX12::GetTaskScheduler();
			world.pending->submitted = scheduler &&
			                           scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [batch = world.pending] { batch->Decode(); });
		}
	}
}
