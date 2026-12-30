#include "IlluminationVegetation.h"

#include "../GrassLighting.h"
#include "../Wind/Trees/TreeWindPatcher.h"
#include "../Wind/Wind.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "IlluminationMaterialCapture.h"
#include "IlluminationReadback.h"
#include "IlluminationVegetationPolicy.h"
#include "RE/B/BSGrassShaderProperty.h"
#include "ScenePrepEngineBridge.h"
#include "SystemMemoryBudget.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/Hash.h"
#include "Utils/InstanceGroupLock.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <functional>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace DX12
{
	std::shared_ptr<const VegetationMotion> CaptureTreeMotion(const RE::BSGeometry* geometry)
	{
		if (!globals::features::wind.loaded || !Wind::IsTreeBendGeometry(geometry))
			return {};
		const auto model = TreeWindPatcher::GetSensitivities(geometry);
		if (!model.bendEnabled || !model.hasBounds || !(model.boundHeight > 0))
			return {};
		return std::make_shared<const VegetationMotion>(VegetationMotion{
			model.probeBase, VegetationMotion::Trunk, model.probeTop, model.bend,
			{ model.maximumDisplacementPercent, model.upperBendRange, model.transientWindInfluence, model.transientMaximumBendMultiplier } });
	}
}

namespace DX12Native
{
	namespace
	{
		using Mesh = RE::BSMultiStreamInstanceTriShape;
		using ShapePtr = std::shared_ptr<const DX12::Shape>;
		using Snapshots = std::unordered_map<uint64_t, ShapePtr>;
		constexpr uint32_t kMaxGrass = 32768, kMaxTrees = 16384;
		constexpr size_t kMaxModels = 512, kMaxGroups = 16384, kMaxCopies = 256;
		constexpr size_t kMeshBudget = 8u << 20;
		constexpr size_t kResidentMeshBytesPerKind = 32u << 20;
		constexpr double kScanBudgetUs = 300.0;
		constexpr size_t kSelectionChunk = 64;
		constexpr uint32_t kDefaultCutoff = 128;
		constexpr uint32_t kIndicesPerTriangle = 3;

		struct Group
		{
			float distance;
			size_t model;
			uint32_t index, count;
			uintptr_t identity;
		};

		struct Model
		{
			RE::NiPointer<Mesh> mesh;
			bool tree;
			std::vector<Group> groups;
			size_t placements = 0;
		};

		struct Source
		{
			DX12::AffineTransform world;
			DX12::IlluminationSource material;
			uint64_t identity;
			bool tree, uniform;
			uint32_t vertexStride, instanceStride;
			float period = 0;
			uint32_t colorOffset = UINT32_MAX;
			std::vector<uint8_t> vertices, records;
			std::vector<uint16_t> indices;

			uint64_t DecodedBytes() const
			{
				const auto count = vertices.size() / vertexStride;
				return sizeof(DX12::Shape) + count * sizeof(float3) + material.DecodedBytes(count) +
				       indices.size() * sizeof(uint32_t) + records.size() / instanceStride * sizeof(VegetationTransform);
			}

			ShapePtr Decode() const
			{
				const auto vertexCount = uint32_t(vertices.size() / vertexStride);
				auto shape = std::make_shared<DX12::Shape>();
				if (!DX12::DecodeRawMeshBuffers(vertices.data(), vertexCount, vertexStride, indices.data(), 0, uint32_t(indices.size()),
						shape->positions, shape->indices))
					return {};
				auto capture = material.Decode(vertices, vertexStride);
				if (!capture->parts.front().hasUV || (tree && !CropTreeBillboard(*capture)))
					return {};
				capture->motion = CaptureVegetationMotion(shape->positions, vertices, vertexStride, colorOffset, world, tree, period);
				bool placed = false;
				capture->extraPlacements.reserve(records.size() / instanceStride - 1);
				for (size_t offset = 0; offset < records.size(); offset += instanceStride) {
					const auto transform = VegetationPlacement(std::span(records).subspan(offset, instanceStride), tree, uniform, world);
					if (!transform)
						continue;
					if (!placed) {
						shape->transform = *transform;
						placed = true;
					} else {
						capture->extraPlacements.push_back(*transform);
					}
				}
				if (!placed)
					return {};
				shape->identity = identity;
				shape->primaryReceiver = shape->shadowCaster = false;
				shape->mesh = DX12::MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)));
				shape->illumination = std::move(capture);
				return shape;
			}
		};

		struct Batch
		{
			static_assert(std::is_nothrow_move_constructible_v<Source>);
			std::vector<Source> sources;
			IlluminationReadback readback{ kMaxCopies };
			Snapshots results;
			std::atomic<bool> complete = false;
			bool submitted = false;

			void Decode() noexcept
			{
				try {
					for (const auto& source : sources) {
						DX12::PreparationMemoryReservation memory(source.DecodedBytes());
						if (memory)
							results.emplace(source.identity, source.Decode());
					}
				} catch (...) {
					ReportDecodeFailure("vegetation");
				}
				complete.store(true, std::memory_order_release);
			}
		};

		struct Scan
		{
			double x, y, reach;
			std::vector<Model> models;
			std::vector<Group> candidates;
			std::shared_ptr<Batch> batch = std::make_shared<Batch>();
			Snapshots live;
			size_t meshBytes = 0, depthRejected = 0;
			bool busy = false;
			int64_t start = 0;
			bool paused = false, gathered = false, selected = false, done = false;
			uintptr_t rootID = 0;
			struct Cursor
			{
				uintptr_t object = 0;
				size_t next = 0;
			};
			std::array<Cursor, DX12::kMaxSceneGraphDepth + 1> path{};
			size_t nextModel = 0, remainingBytes = kResidentMeshBytesPerKind;
			uint32_t placementsLeft = 0;

			bool Spent() const
			{
				return Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()) >= kScanBudgetUs;
			}

			void Visit(RE::NiAVObject* object, bool tree, uint32_t depth = 0)
			{
				if (paused || busy || !object || object->GetAppCulled() || models.size() >= kMaxModels || candidates.size() >= kMaxGroups)
					return;
				if (depth > DX12::kMaxSceneGraphDepth) {
					++depthRejected;
					return;
				}
				if (auto* node = object->AsNode()) {
					auto& cursor = path[depth];
					if (cursor.object && cursor.object != reinterpret_cast<uintptr_t>(node)) {
						busy = true;
						return;
					}
					cursor.object = reinterpret_cast<uintptr_t>(node);
					size_t ordinal = 0;
					DX12::ForEachDrawnChild(*node, [&](RE::NiAVObject* child, bool) {
						if (busy || paused || ordinal++ < cursor.next)
							return;
						Visit(child, tree, depth + 1);
						if (!busy && !paused) {
							++cursor.next;
							paused = Spent();
						}
					});
					if (!paused && !busy)
						cursor = {};
					return;
				}
				auto* geometry = object->AsGeometry();
				if (!geometry || geometry->GetType() != RE::BSGeometry::Type::kMultiStreamInstanceTriShape)
					return;
				auto* mesh = static_cast<Mesh*>(geometry);
				const auto& runtime = mesh->GetGeometryRuntimeData();
				if (!runtime.shaderProperty || !runtime.rendererData || runtime.skinInstance ||
					(!tree && runtime.shaderProperty->GetRTTI() != globals::rtti::BSGrassShaderPropertyRTTI.get()))
					return;
				const auto index = models.size();
				models.push_back({ RE::NiPointer<Mesh>(mesh), tree });
				Util::InstanceGroupLock lock(std::try_to_lock);
				if (!lock) {
					busy = true;
					return;
				}
				const auto& groups = mesh->GetMultiStreamTrishapeRuntimeData().instanceGroups;
				for (uint32_t i = 0; i < groups.size() && candidates.size() < kMaxGroups; ++i) {
					auto* group = groups[i];
					if (!group || !group->instanceCount || !group->vertexBuffer)
						continue;
					RE::NiBound bound;
					group->GetNiBound(&bound);
					const double dx = bound.center.x - x, dy = bound.center.y - y;
					const auto distance = dx * dx + dy * dy;
					const auto range = reach + bound.radius;
					if (std::isfinite(distance) && std::isfinite(range) && bound.radius >= 0 && distance <= range * range)
						candidates.push_back({ float(distance), index, i, group->instanceCount, reinterpret_cast<uintptr_t>(group) });
				}
			}

			void Select()
			{
				while (placementsLeft && !candidates.empty()) {
					std::ranges::pop_heap(candidates, std::ranges::greater{}, &Group::distance);
					auto group = candidates.back();
					candidates.pop_back();
					auto& model = models[group.model];
					group.count = std::min(group.count, placementsLeft);
					model.placements += group.count;
					model.groups.push_back(group);
					placementsLeft -= group.count;
					if (candidates.size() % kSelectionChunk == 0 && Spent())
						return;
				}
				candidates.clear();
				std::erase_if(models, [](const Model& model) { return !model.placements; });
				std::ranges::sort(models, {}, [](const Model& model) { return model.groups.front().distance; });
				selected = true;
			}

			bool Capture(const Model& model, const Snapshots& cached)
			{
				const auto& runtime = model.mesh->GetGeometryRuntimeData();
				const auto* mesh = runtime.rendererData;
				if (!mesh || !runtime.shaderProperty || model.mesh->GetAppCulled() ||
				    (!model.tree && runtime.shaderProperty->GetRTTI() != globals::rtti::BSGrassShaderPropertyRTTI.get()))
					return false;
				const auto desc = runtime.vertexDesc;
				const auto counts = model.mesh->GetTrishapeRuntimeData();
				const auto descriptor = std::bit_cast<uint64_t>(desc);
				const auto stride = Util::VertexStrideFromDesc(descriptor);
				constexpr size_t kSecondStreamShift = 4;
				const auto instanceStride = model.tree ? Util::VertexStrideFromDesc(descriptor >> kSecondStreamShift) : uint32_t(kGrassRecordBytes);
				if (!counts.vertexCount || !counts.triangleCount || counts.vertexCount > UINT16_MAX || counts.triangleCount > UINT16_MAX ||
					stride < sizeof(float4) || !desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || !desc.HasFlag(RE::BSGraphics::Vertex::VF_UV) ||
					instanceStride < kTreeRecordBytes)
					return false;
				const auto world = DX12::FromNiTransform(model.mesh->world);
				const auto rows = DX12::TransformToRows3x4(world);
				if (!DX12::IsInvertibleTransform3x4(rows))
					return false;
				auto* property = runtime.shaderProperty.get();
				const bool pbr = !model.tree && property->material && globals::features::truePBR.loaded &&
				                 property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen) &&
				                 IsMaterialOfType<BSLightingShaderMaterialPBR>(property->material);
				const float threshold = !model.tree && !pbr && globals::features::grassLighting.loaded ?
				                            globals::features::grassLighting.settings.ComplexGrassThreshold :
				                            0.f;
				const auto period = model.tree ? 0.f : static_cast<RE::BSGrassShaderProperty*>(property)->GetGrassRuntimeData().wavePeriod;
				uint64_t signature = Util::Fnv1a64(model.tree ? "illumination-tree" : "illumination-grass");
				const auto add = [&](auto value) { Util::AppendFnv1a64LittleEndian(signature, value); };
				add(reinterpret_cast<uintptr_t>(model.mesh.get()));
				add(reinterpret_cast<uintptr_t>(mesh->vertexBuffer));
				add(reinterpret_cast<uintptr_t>(mesh->indexBuffer));
				add(reinterpret_cast<uintptr_t>(property->material));
				add(descriptor);
				add(std::bit_cast<uint32_t>(threshold));
				add(std::bit_cast<uint32_t>(period));
				add(uint32_t(counts.vertexCount));
				add(uint32_t(counts.triangleCount));
				for (auto value : rows)
					add(std::bit_cast<uint32_t>(value));

				Source source{};
				{
					const auto& groups = model.mesh->GetMultiStreamTrishapeRuntimeData().instanceGroups;
					Util::InstanceGroupLock lock(std::try_to_lock);
					if (!lock) {
						busy = true;
						return false;
					}
					for (const auto& entry : model.groups) {
						const auto* group = entry.index < groups.size() ? groups[entry.index] : nullptr;
						if (!group || reinterpret_cast<uintptr_t>(group) != entry.identity || entry.count > group->instanceCount ||
							!group->vertexBuffer) {
							busy = true;
							return false;
						}
						const auto* stream = group->vertexBuffer;
						if (uint32_t(stream->byteWidth) < size_t(group->instanceCount) * instanceStride)
							return false;
						add(entry.identity);
						add(entry.count);
						add(reinterpret_cast<uintptr_t>(stream->buffer));
						if (stream->m_data)
							add(Util::ContentHash::HashBytes(stream->m_data, size_t(entry.count) * instanceStride).low);
					}
					if (const auto previous = cached.find(signature); previous != cached.end()) {
						live.emplace(*previous);
						return true;
					}
					const size_t cost = size_t(counts.vertexCount) * stride + size_t(counts.triangleCount) * kIndicesPerTriangle * sizeof(uint16_t);
					if (meshBytes + cost > kMeshBudget)
						return false;
					meshBytes += cost;
					source.records.resize(model.placements * instanceStride);
					size_t offset = 0;
					for (const auto& entry : model.groups) {
						const auto* stream = groups[entry.index]->vertexBuffer;
						const size_t bytes = size_t(entry.count) * instanceStride;
						if (!batch->readback.Snapshot(Util::AsReal(stream->buffer), stream->m_data, source.records.data() + offset, bytes))
							return false;
						offset += bytes;
					}
				}

				source.identity = signature;
				source.tree = model.tree;
				source.period = period;
				source.colorOffset = DX12::IlluminationTerrain::CaptureLayout(desc).color;
				source.uniform = property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);
				source.world = world;
				source.vertexStride = stride;
				source.instanceStride = instanceStride;
				if (model.tree) {
					source.material.uvOffset = DX12::IlluminationTerrain::CaptureLayout(desc).uv;
					const auto& atlas = RE::BGSDistantTreeBlock::GetAtlasTexture();
					if (atlas && atlas->name.c_str())
						source.material.material.path = Util::NormalizeTexturePath(atlas->name.c_str());
					const auto& alpha = RE::BGSDistantTreeBlock::GetSharedAlpha();
					if (alpha && alpha->GetAlphaTesting())
						source.material.material.alphaCutoff = alpha->alphaThreshold;
				} else {
					source.material = DX12::CaptureIlluminationSource(property, desc);
					const auto* alpha = runtime.alphaProperty.get();
					if (alpha && alpha->GetAlphaTesting())
						source.material.material.alphaCutoff = alpha->alphaThreshold;
				}
				auto& part = source.material.material;
				if (!Util::IsValidTexturePath(part.path)) {
					if (auto* texture = property->GetBaseTexture(); texture && texture->name.c_str())
						part.path = Util::NormalizeTexturePath(texture->name.c_str());
					if (!Util::IsValidTexturePath(part.path))
						return false;
				}
				if (!part.alphaCutoff)
					part.alphaCutoff = kDefaultCutoff;
				if (threshold > 0)
					part.path = DX12::IlluminationGrassKey(part.path, threshold);
				source.vertices.resize(size_t(counts.vertexCount) * stride);
				source.indices.resize(size_t(counts.triangleCount) * kIndicesPerTriangle);
				if (!batch->readback.Snapshot(Util::AsReal(mesh->vertexBuffer), mesh->rawVertexData, source.vertices.data(), source.vertices.size()) ||
					!batch->readback.Snapshot(Util::AsReal(mesh->indexBuffer), mesh->rawIndexData, source.indices.data(), source.indices.size() * sizeof(uint16_t)))
					return false;
				batch->sources.push_back(std::move(source));
				return true;
			}

			void Gather(RE::NiAVObject* root, bool tree, const Snapshots& cached)
			{
				start = Util::GetQpcTicks();
				if (!gathered) {
					paused = false;
					Visit(root, tree);
					if (busy || paused)
						return;
					std::ranges::make_heap(candidates, std::ranges::greater{}, &Group::distance);
					gathered = true;
					placementsLeft = tree ? kMaxTrees : kMaxGrass;
					if (Spent())
						return;
				}
				if (!selected) {
					Select();
					if (!selected || Spent())
						return;
				}
				const auto first = nextModel;
				while (nextModel < models.size()) {
					if (busy || (nextModel != first && Spent()))
						return;
					auto& model = models[nextModel++];
					const auto counts = model.mesh->GetTrishapeRuntimeData();
					const size_t cost = sizeof(DX12::Shape) + counts.vertexCount * (sizeof(float3) + sizeof(uint32_t)) +
					                    counts.triangleCount * kIndicesPerTriangle * sizeof(uint32_t);
					if (cost > remainingBytes)
						continue;
					remainingBytes -= cost;
					// Crossing a cell boundary may reorder distances without changing the selected groups.
					std::ranges::sort(model.groups, {}, &Group::index);
					const auto before = batch->readback.Size();
					if (!Capture(model, cached))
						batch->readback.Rollback(before);
				}
				done = true;
			}
		};
	}

	struct IlluminationVegetation::State
	{
		struct GroupState
		{
			std::shared_ptr<Batch> pending;
			Snapshots cached;
			std::unique_ptr<Scan> active;
			std::shared_ptr<Batch> previous;
			size_t ready = 0;

			void Submit()
			{
				if (pending && !pending->submitted && pending->readback.Ready(globals::d3d::context, pending->sources)) {
					auto scheduler = DX12::GetTaskScheduler();
					pending->submitted = scheduler &&
					                     scheduler->TrySubmit(DX12::TaskLane::RuntimeGeometry, [batch = pending] { batch->Decode(); });
				}
			}
		} trees, grass;
	};

	bool IlluminationVegetation::Update(const DX12::Grid& grid, float distance, bool trees)
	{
		ZoneScopedN("DX12.Illumination.GatherVegetation");
		if (!state)
			state = std::make_shared<State>();
		auto& data = trees ? state->trees : state->grass;
		if (data.pending && !data.pending->complete.load(std::memory_order_acquire)) {
			data.Submit();
			return false;
		}
		const auto& center = grid.requested.front();
		const double x = (double(center.x) + 0.5) * grid.size, y = (double(center.y) + 0.5) * grid.size;
		const double reach = distance + 1.5 * grid.size;
		RE::NiPointer<RE::NiAVObject> root;
		if (trees)
			root = RE::NiPointer<RE::NiAVObject>{ RE::BGSTerrainManager::GetTreeNode().get() };
		else if (auto* manager = RE::BGSGrassManager::GetSingleton(); manager && manager->enableGrass)
			root = RE::NiPointer<RE::NiAVObject>{ manager->grassNode.get() };
		const auto id = reinterpret_cast<uintptr_t>(root.get());
		if (data.active && (data.active->x != x || data.active->y != y || data.active->reach != reach || data.active->rootID != id)) {
			data.active.reset();
			data.pending.reset();
		}
		if (!data.active) {
			data.active = std::make_unique<Scan>(Scan{ x, y, reach });
			data.active->rootID = id;
		}
		auto& scan = *data.active;
		if (data.pending) {
			scan.live.merge(data.pending->results);
			data.pending->sources.clear();
			data.previous = std::move(data.pending);
		}
		if (!scan.done) {
			scan.Gather(root.get(), trees, data.cached);
			TracyPlot("DX12.Illumination.VegetationDepthRejected", int64_t(scan.depthRejected));
			if (scan.busy) {
				data.active.reset();
				return false;
			}
			if (!scan.batch->sources.empty()) {
				if (!scan.batch->readback.Stage(globals::d3d::device, globals::d3d::context, "RaytracedIllumination::VegetationReadback",
						data.previous ? &data.previous->readback : nullptr)) {
					data.active.reset();
					return false;
				}
				data.previous.reset();
				data.pending = std::exchange(scan.batch, std::make_shared<Batch>());
				data.Submit();
				return false;
			}
		}
		if (!scan.done)
			return false;
		auto finished = std::move(data.active);
		if (finished->live == data.cached)
			return false;
		data.cached = std::move(finished->live);
		data.ready = 0;
		size_t placements = 0;
		for (const auto& [_, shape] : data.cached) {
			if (shape) {
				++data.ready;
				placements += 1 + shape->illumination->extraPlacements.size();
			}
		}
		TracyPlot("DX12.Illumination.VegetationPlacements", int64_t(placements));
		return true;
	}

	bool IlluminationVegetation::Pending(bool trees) const
	{
		return state && (trees ? state->trees : state->grass).active != nullptr;
	}

	bool IlluminationVegetation::Empty() const
	{
		return !state || (!state->trees.ready && !state->grass.ready);
	}

	void IlluminationVegetation::Append(std::vector<ShapePtr>& shapes) const
	{
		if (state)
			for (const auto* group : { &state->trees, &state->grass })
				for (const auto& [_, shape] : group->cached)
					if (shape)
						shapes.push_back(shape);
	}
}
