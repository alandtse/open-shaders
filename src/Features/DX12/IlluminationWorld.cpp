#include "IlluminationWorld.h"

#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "IlluminationMaterialCapture.h"
#include "IlluminationSettings.h"
#include "IlluminationVegetation.h"
#include "NativeGeometryPolicy.h"
#include "ScenePrepEngineBridge.h"
#include "SystemMemoryBudget.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Hash.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <unordered_map>
#include <unordered_set>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kScanIntervalFrames = 12;
		constexpr uint32_t kWorldDepth = 32;
		constexpr size_t kWorldShapeLimit = 2048;
		constexpr uint64_t kCaptureBytes = 4ull << 20;
		constexpr uint64_t kDecodedBytes = 64ull << 20;
		constexpr size_t kReadbacksPerBatch = 16;

		using ShapePtr = std::shared_ptr<const DX12::Shape>;
		using Snapshots = std::unordered_map<uintptr_t, ShapePtr>;

		struct Capture
		{
			uintptr_t object;
			uint64_t identity;
			std::array<float, 12> transform;
			uint32_t stride;
			DX12::IlluminationSource material;
			std::vector<uint8_t> vertices;
			std::vector<uint16_t> indices;
		};

		struct Readback
		{
			size_t capture;
			winrt::com_ptr<ID3D11Buffer> buffer;
		};

		// Workers never traverse the game scene or retain pointers into streamed resources.
		struct Batch
		{
			std::vector<Capture> captures;
			std::vector<Readback> staged;
			bool submitted = false;

			// Some LOD blocks discard the CPU mesh after upload. Copy only their active
			// index ranges. All immediate-context operations stay on the render thread.
			bool Stage(const RE::BSGraphics::TriShape& mesh, std::span<const IlluminationSlice> slices)
			{
				auto* vertices = Util::AsReal(mesh.vertexBuffer);
				auto* indices = Util::AsReal(mesh.indexBuffer);
				if (!vertices || !indices || staged.size() >= kReadbacksPerBatch)
					return false;
				const auto& capture = captures.back();
				const auto vertexBytes = UINT(capture.vertices.size());
				D3D11_BUFFER_DESC desc{};
				vertices->GetDesc(&desc);
				if (vertexBytes > desc.ByteWidth)
					return false;
				indices->GetDesc(&desc);
				for (const auto slice : slices)
					if ((uint64_t(slice.first) + slice.count) * sizeof(uint16_t) > desc.ByteWidth)
						return false;
				D3D11_BUFFER_DESC staging{};
				staging.ByteWidth = vertexBytes + UINT(capture.indices.size() * sizeof(uint16_t));
				staging.Usage = D3D11_USAGE_STAGING;
				staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				winrt::com_ptr<ID3D11Buffer> buffer;
				if (FAILED(globals::d3d::device->CreateBuffer(&staging, nullptr, buffer.put())))
					return false;
				Util::SetResourceName(buffer.get(), "RaytracedIllumination::WorldReadback");
				auto* context = globals::d3d::context;
				D3D11_BOX box{ 0, 0, 0, vertexBytes, 1, 1 };
				context->CopySubresourceRegion(buffer.get(), 0, 0, 0, 0, vertices, 0, &box);
				UINT offset = vertexBytes;
				for (const auto slice : slices) {
					box.left = slice.first * UINT(sizeof(uint16_t));
					box.right = box.left + slice.count * UINT(sizeof(uint16_t));
					context->CopySubresourceRegion(buffer.get(), 0, offset, 0, 0, indices, 0, &box);
					offset += box.right - box.left;
				}
				staged.push_back({ captures.size() - 1, std::move(buffer) });
				return true;
			}

			bool Ready()
			{
				auto* context = globals::d3d::context;
				while (!staged.empty()) {
					const auto& readback = staged.back();
					auto& capture = captures[readback.capture];
					D3D11_MAPPED_SUBRESOURCE mapped{};
					const auto status = context->Map(readback.buffer.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
					if (status == DXGI_ERROR_WAS_STILL_DRAWING)
						return false;
					if (SUCCEEDED(status)) {
						std::memcpy(capture.vertices.data(), mapped.pData, capture.vertices.size());
						std::memcpy(capture.indices.data(), static_cast<const uint8_t*>(mapped.pData) + capture.vertices.size(),
							capture.indices.size() * sizeof(uint16_t));
						context->Unmap(readback.buffer.get(), 0);
					} else {
						capture.vertices.clear();
					}
					staged.pop_back();
				}
				return true;
			}

			Snapshots results;
			std::atomic<bool> complete = false;

			void Decode() noexcept
			{
				try {
					for (const auto& source : captures) {
						const auto count = uint32_t(source.vertices.size() / source.stride);
						DX12::PreparationMemoryReservation reservation(sizeof(DX12::Shape) + count * sizeof(float3) + source.material.DecodedBytes(count) +
							source.indices.size() * sizeof(uint32_t));
						if (!reservation)
							break;
						auto shape = std::make_shared<DX12::Shape>();
						if (!DX12::DecodeRawMeshBuffers(source.vertices.data(), count, source.stride, source.indices.data(), 0,
								uint32_t(source.indices.size()), shape->positions, shape->indices))
							continue;
						shape->identity = source.identity;
						shape->casterSource.geometry = source.object;
						shape->primaryReceiver = shape->shadowCaster = false;
						shape->transform = source.transform;
						shape->mesh = DX12::MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)));
						shape->illumination = source.material.Decode(source.vertices, source.stride);
						results.emplace(source.object, std::move(shape));
					}
				} catch (...) {
					results.clear();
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
			uint64_t decoded = 0, copied = 0;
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
					std::abs(bound.center.x - (double(center.x) + 0.5) * grid.size) > reach ||
					std::abs(bound.center.y - (double(center.y) + 0.5) * grid.size) > reach)
					return;
				auto* tri = geometry.AsTriShape();
				if (!tri || geometry.AsDynamicTriShape() || !IsSupportedRigidGeometryType(geometry.GetType().get()))
					return;
				const auto& runtime = geometry.GetGeometryRuntimeData();
				const auto* mesh = runtime.rendererData;
				const auto* property = runtime.shaderProperty.get();
				if (!mesh || runtime.skinInstance || !IsLightingProperty(property))
					return;
				const bool readback = !mesh->rawVertexData || !mesh->rawIndexData;
				if ((readbackOnly && !readback) || (readback && (!mesh->vertexBuffer || !mesh->indexBuffer)))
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
				const auto bytes = sizeof(DX12::Shape) + counts.vertexCount * (sizeof(float3) + sizeof(uint32_t)) + indices * sizeof(uint32_t);
				if (indices > uint64_t(counts.triangleCount) * 3u || decoded + bytes > kDecodedBytes || !seen.insert(key).second)
					return;
				decoded += bytes;
				if (const auto found = cached.find(key); found != cached.end() && found->second->identity == signature) {
					live.emplace(key, found->second);
					return;
				}
				const size_t vertexBytes = size_t(stride) * counts.vertexCount;
				const auto cost = vertexBytes + indices * sizeof(uint16_t);
				if ((copied && copied + cost > kCaptureBytes) || (readback && batch->staged.size() >= kReadbacksPerBatch))
					return;
				DX12::PreparationMemoryReservation memory(cost);
				if (!memory)
					return;
				auto& capture = batch->captures.emplace_back();
				capture.object = key;
				capture.identity = signature;
				capture.transform = transform;
				capture.stride = stride;
				capture.material = DX12::CaptureIlluminationSource(property, desc, runtime.alphaProperty.get(), &geometry);
				if (readback) {
					capture.vertices.resize(vertexBytes);
					capture.indices.resize(indices);
					if (!batch->Stage(*mesh, slices)) {
						batch->captures.pop_back();
						return;
					}
				} else {
					capture.vertices.assign(mesh->rawVertexData, mesh->rawVertexData + vertexBytes);
					capture.indices.reserve(indices);
					for (const auto slice : slices) {
						const auto* first = mesh->rawIndexData + slice.first;
						capture.indices.insert(capture.indices.end(), first, first + slice.count);
					}
				}
				copied += cost;
			}

			void Gather()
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

				// Scene preparation has already enumerated references. Revisit only
				// exterior foliage whose CPU buffers were discarded by the engine.
				std::unordered_set<uint32_t> resolved;
				for (const auto& tile : grid.resident) {
					if (!tile || !tile->foliageReadbacks)
						continue;
					for (const auto& handle : *tile->foliageReadbacks) {
						if (resolved.size() >= kMaxFoliageReadbacks || seen.size() >= kWorldShapeLimit)
							return;
						if (!resolved.insert(handle.native_handle()).second)
							continue;
						const auto ref = handle.get();
						if (!ref || ref->IsDisabled() || ref->IsDeleted() || ref->IsDynamicForm())
							continue;
						const auto* cell = ref->GetParentCell();
						if (!cell || !cell->IsAttached() || !cell->IsExteriorCell())
							continue;
						const RE::NiPointer<RE::NiAVObject> root(ref->Get3D());
						Visit(root.get(), 0, true);
					}
				}
			}
		};
	}

	struct IlluminationWorld::State
	{
		DX12::SubcellKey center;
		uint32_t lastScan = 0;
		uint64_t baseRevision = 0;
		Snapshots cached;
		IlluminationVegetation vegetation;
		std::shared_ptr<Batch> pending;
		std::shared_ptr<const DX12::Grid> augmented;
	};

	std::shared_ptr<const DX12::Grid> IlluminationWorld::Attach(std::shared_ptr<const DX12::Grid> grid)
	{
		pendingGrid = grid;
		if (!state || !grid || grid->wholeCell || state->center.scope != grid->requested.front().scope)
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
		if (!grid->size || !grid->requested.front().scope || grid->wholeCell ||
			!globals::state || !globals::d3d::device || !globals::d3d::context) {
			Reset();
			return;
		}
		const auto* manager = RE::BGSTerrainManager::GetActiveManager();
		if (globals::state->isMapMenuOpen || (manager && manager->mapMode))
			return;
		const auto active = DX12::IlluminationPlan(settings).active;
		const float distance = std::max({ (active & kHitGI) ? settings.giDistance : 0.f,
			(active & kHitAO) ? settings.aoRadius : 0.f, (active & kHitReflection) ? settings.reflectionDistance : 0.f });
		if (!std::isfinite(distance) || distance <= 0.f) {
			Reset();
			return;
		}
		const auto center = grid->requested.front();
		if (!state || state->center.scope != center.scope)
			state = std::make_shared<State>();
		auto& world = *state;
		if ((center != world.center || frame - world.lastScan >= kScanIntervalFrames) &&
			(!world.pending || world.pending->complete.load(std::memory_order_acquire))) {
			ZoneScopedN("DX12.Illumination.GatherWorld");
			if (world.pending) {
				if (!world.pending->results.empty()) {
					world.cached.merge(world.pending->results);
					world.augmented.reset();
				}
				world.pending.reset();
			}
			Scan scan{ *grid, world.cached, frame, distance };
			scan.Gather();
			if (world.vegetation.Update(*grid, distance) || world.cached.size() != scan.live.size())
				world.augmented.reset();
			world.cached = std::move(scan.live);
			world.center = center;
			world.lastScan = frame;
			TracyPlot("DX12.Illumination.WorldReadbacks", int64_t(scan.batch->staged.size()));
			TracyPlot("DX12.Illumination.WorldInstances", int64_t(world.cached.size()));
			if (!scan.batch->captures.empty())
				world.pending = std::move(scan.batch);
		}
		if (world.pending && !world.pending->submitted && world.pending->Ready()) {
			auto scheduler = DX12::GetTaskScheduler();
			world.pending->submitted = scheduler &&
				scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [batch = world.pending] { batch->Decode(); });
		}
	}
}
