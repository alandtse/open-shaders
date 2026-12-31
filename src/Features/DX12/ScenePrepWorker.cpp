#include "ScenePrepWorker.h"
#include "AlphaBakeCapture.h"
#include "DX12Control.h"
#include "DX12TaskScheduler.h"
#include "IlluminationMaterialCapture.h"
#include "NativeGeometryPolicy.h"
#include "SystemMemoryBudget.h"

#include "Globals.h"
#include "RE/B/BGSMovableStatic.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSMeshLODTriShape.h"
#include "RE/B/BSModelDB.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/B/BSTriShape.h"
#include "RE/G/GridCellArray.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiSwitchNode.h"
#include "RE/N/NiTimeController.h"
#include "RE/T/TES.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESModel.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectLAND.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESObjectSTAT.h"
#include "RE/T/TESWorldSpace.h"
#include "ScenePrepEngineBridge.h"
#include "ScenePrepText.h"
#include "TilePreparationPolicy.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <format>
#include <map>
#include <new>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace DX12
{
	namespace
	{
		constexpr size_t kMaxNifSources = 4096;
		constexpr size_t kMaxMissingShapes = 4096;
		constexpr size_t kMaxPlacedMoversPerTile = 2048;
		constexpr size_t kMaxRejectionReasons = 12;
		constexpr uint32_t kTerrainOrdinalBase = 0x10000u;

		void RecordRejection(
			std::vector<std::pair<std::string, uint32_t>>& a_reasons, uint32_t& a_failedCount,
			std::string_view a_reason, uint32_t a_count = 1)
		{
			a_failedCount += a_count;
			if (!a_count)
				return;
			const std::string key(a_reason.substr(0, 80));
			for (auto& [existing, total] : a_reasons) {
				if (existing == key) {
					total += a_count;
					return;
				}
			}
			if (a_reasons.size() + 1 < kMaxRejectionReasons) {
				a_reasons.emplace_back(key, a_count);
				return;
			}
			for (auto& [existing, total] : a_reasons) {
				if (existing == kRejectOther) {
					total += a_count;
					return;
				}
			}
			if (a_reasons.size() < kMaxRejectionReasons)
				a_reasons.emplace_back(kRejectOther, a_count);
		}

		void AddMissingShape(uint32_t& count, std::string_view nifPath)
		{
			if (!nifPath.empty() && nifPath.size() <= 260 && count < kMaxMissingShapes)
				++count;
		}

		void AddNifSource(ScenePrepRequest& request, std::string_view plugin, std::string_view nifPath)
		{
			if (!nifPath.empty() && nifPath.size() <= 260 && !plugin.empty() && request.nifSources < kMaxNifSources)
				++request.nifSources;
		}

		struct ExtractedShapeDesc
		{
			const RE::BSGraphics::TriShape* rendererData = nullptr;
			const uint8_t* rawVertices = nullptr;
			const uint16_t* rawIndices = nullptr;
			uint32_t vertexCount = 0;
			uint32_t firstIndex = 0;
			uint32_t indexCount = 0;
			uint32_t stride = 0;
			std::optional<AlphaBakeMaterial> alpha;
			std::shared_ptr<const IlluminationSource> illumination;
			bool primaryReceiver = true, shadowCaster = true;
			bool readback = false;
		};

		enum class GeometryInspectResult : uint8_t
		{
			Accepted,
			SkippedNonShadow,
			Rejected
		};

		GeometryInspectResult InspectGeometry(
			RE::BSGeometry& a_geom, ExtractedShapeDesc& a_out, std::string_view& a_outReason, bool illumination, bool interior,
			bool vegetation = false, const IlluminationPlacement* materials = nullptr, uint32_t ordinal = 0)
		{
			auto* tri = a_geom.AsTriShape();
			if (a_geom.AsDynamicTriShape()) {
				a_outReason = kRejectDynamicTriShape;
				return GeometryInspectResult::Rejected;
			}
			if (!tri || !DX12Native::IsSupportedRigidGeometryType(a_geom.GetType().get())) {
				a_outReason = kRejectUnsupportedGeometryType;
				return GeometryInspectResult::Rejected;
			}
			const auto& runtime = a_geom.GetGeometryRuntimeData();
			if (runtime.skinInstance) {
				a_outReason = kRejectSkinnedGeometry;
				return GeometryInspectResult::Rejected;
			}
			const auto* rendererData = runtime.rendererData;
			const bool needsReadback = illumination && rendererData && DX12Native::NeedsWorldReadback(rendererData->rawVertexData, rendererData->rawIndexData, rendererData->vertexBuffer, rendererData->indexBuffer);
			auto participation = DX12Native::ClassifyGeometry(a_geom, !vegetation && !needsReadback);
			if (illumination)
				participation = DX12Native::ExtendIlluminationCoverage(a_geom, participation, UINT32_MAX, interior);
			if (!participation)
				return GeometryInspectResult::SkippedNonShadow;
			if (needsReadback) {
				a_out.readback = true;
				a_outReason = kRejectMissingCpuMesh;
				return GeometryInspectResult::Rejected;
			}
			const bool supplemental = vegetation || participation.illuminationOnly;
			a_out.primaryReceiver = !supplemental && participation.receiver;
			a_out.shadowCaster = !supplemental && participation.caster;
			const auto* property = runtime.shaderProperty.get();
			const bool terrain = supplemental && IlluminationTerrain::IsTerrain(property);
			if (!supplemental && runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting()) {
				if (!property->material ||
					property->material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
					a_outReason = kRejectUnsupportedAlphaMaterial;
					return GeometryInspectResult::Rejected;
				}
				a_out.alpha = CaptureAlphaBakeMaterial(*runtime.alphaProperty, *property, runtime.vertexDesc);
				if (!a_out.alpha) {
					a_outReason = kRejectUnsupportedAlphaMaterial;
					return GeometryInspectResult::Rejected;
				}
			} else if (!terrain && !participation.translucent && runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending() && !runtime.alphaProperty->GetAlphaTesting()) {
				a_outReason = kRejectAlphaBlendedGeometry;
				return GeometryInspectResult::Rejected;
			}
			if (!rendererData || !rendererData->rawVertexData || !rendererData->rawIndexData) {
				a_outReason = kRejectMissingCpuMesh;
				return GeometryInspectResult::Rejected;
			}
			auto desc = runtime.vertexDesc;
			const uint32_t stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
				!counts.vertexCount || !counts.triangleCount) {
				a_outReason = kRejectInvalidVertexDescriptor;
				return GeometryInspectResult::Rejected;
			}
			uint32_t firstIndex = 0;
			uint32_t indexCount = uint32_t(counts.triangleCount) * 3u;
			if (a_geom.GetType() == RE::BSGeometry::Type::kMeshLODTriShape) {
				const auto& lodCounts = static_cast<const RE::BSMeshLODTriShape&>(a_geom)
				                            .GetMeshLODTriShapeRuntimeData()
				                            .lodTriangleCounts;
				const auto slice = ResolveMeshLODSlice(a_geom.GetLODMode(), lodCounts, counts.triangleCount);
				if (!slice) {
					a_outReason = kRejectInvalidLodSlice;
					return GeometryInspectResult::Rejected;
				}
				firstIndex = slice->first;
				indexCount = slice->second;
			}
			a_out.rendererData = rendererData;
			a_out.rawVertices = rendererData->rawVertexData;
			a_out.rawIndices = rendererData->rawIndexData;
			a_out.vertexCount = counts.vertexCount;
			a_out.firstIndex = firstIndex;
			a_out.indexCount = indexCount;
			a_out.stride = stride;
			if (illumination) {
				a_out.illumination = std::make_shared<const IlluminationSource>(CaptureIlluminationSource(property, desc,
					supplemental ? runtime.alphaProperty.get() : nullptr, &a_geom, materials, ordinal));
				if (a_out.alpha) {
					if (materials && !a_out.illumination->material.path.empty())
						a_out.alpha->path = a_out.illumination->material.path;
					a_out.alpha->scaleU = a_out.illumination->scale.x;
					a_out.alpha->scaleV = a_out.illumination->scale.y;
					a_out.alpha->offsetU = a_out.illumination->offset.x;
					a_out.alpha->offsetV = a_out.illumination->offset.y;
				}
			}
			return GeometryInspectResult::Accepted;
		}

		using CaptureCache = SceneCaptureMeshCache;

		using SwitchRoute = std::array<SwitchStep, kMaxSceneGraphDepth>;

		size_t ReadChildSlots(RE::NiAVObject* object, RE::NiAVObject*& root, uint32_t limit, SwitchRoute& path) noexcept
		{
			// A queued draw can lose its ancestors during detach. Only call node methods from the live root.
			__try {
				size_t start = path.size();
				for (uint32_t depth = 0; depth < limit && object != root; ++depth) {
					if (!object || !object->parent || object->parentIndex > UINT16_MAX || !start)
						return path.size();
					path[--start] = { static_cast<uint16_t>(object->parentIndex), false };
					object = object->parent;
				}
				if (root && object != root)
					return path.size();
				root = object;
				return start;
			} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
				return path.size();
			}
		}

		SwitchPath CaptureSwitchPath(RE::NiAVObject* object, RE::NiAVObject* root, uint32_t limit)
		{
			SwitchRoute path;
			const auto start = ReadChildSlots(object, root, limit, path);
			size_t end = start;
			for (size_t i = start; i < path.size(); ++i) {
				auto* node = root ? root->AsNode() : nullptr;
				if (!node || path[i].slot >= node->GetChildren().free_idx())
					return {};
				if (node->AsSwitchNode()) {
					path[i].selector = true;
					end = i + 1;
				}
				root = node->GetChildren()[path[i].slot].get();
			}
			if (start == end || root != object)
				return {};
			return std::make_shared<const std::vector<SwitchStep>>(path.begin() + start, path.begin() + end);
		}

		template <class Visit>
		void VisitChildPaths(RE::NiNode& a_node, uint32_t depth, const SwitchPath& path, Visit&& a_visit)
		{
			DX12::ForEachDrawnChild(a_node, [&](RE::NiAVObject* child, bool selected) {
				if (selected)
					a_visit(child, CaptureSwitchPath(child, nullptr, depth + 1));
				else
					a_visit(child, path);
			});
		}

		struct AttachedSource
		{
			RE::TESObjectREFR* owner = nullptr;
			bool vegetation = false;
		};

		void CaptureAttachedSubtree(
			RE::NiAVObject* a_obj, uint32_t a_ownerFormID, std::string_view a_nifPath, uint32_t& a_shapeOrdinal, uint32_t a_depth, ScenePrepRequest& a_request, CaptureCache& a_cache, const ReferencePlacement& a_source = {},
			AttachedSource attached = {})
		{
			if (a_request.captureBudgetExceeded || !a_obj || a_obj->GetAppCulled())
				return;
			if (a_depth > kMaxSceneGraphDepth) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, kRejectSceneGraphDepth);
				AddMissingShape(a_request.missingShapes, a_nifPath);
				return;
			}
			if (a_obj->GetControllers() != nullptr) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, kRejectControlledSubtree);
				AddMissingShape(a_request.missingShapes, a_nifPath);
				return;
			}
			if (auto* node = a_obj->AsNode()) {
				VisitChildPaths(*node, a_depth, a_source.switchPath, [&](RE::NiAVObject* a_child, const SwitchPath& path) {
					CaptureAttachedSubtree(a_child, a_ownerFormID, a_nifPath, a_shapeOrdinal, a_depth + 1, a_request, a_cache, a_source.WithSwitchPath(path), attached);
				});
				return;
			}
			auto* geom = a_obj->AsGeometry();
			if (!geom)
				return;

			const uint32_t ordinal = a_shapeOrdinal++;
			ExtractedShapeDesc extracted{};
			std::string_view rejectReason;
			const auto status = InspectGeometry(*geom, extracted, rejectReason, a_request.illumination, !a_request.worldspace, attached.vegetation);
			if (status == GeometryInspectResult::SkippedNonShadow)
				return;
			if (status == GeometryInspectResult::Rejected) {
				// Defer GPU-only mesh reads to the render thread, where handles can be resolved again.
				auto& handles = a_request.worldReadbacks;
				if (attached.owner && extracted.readback && handles.size() < DX12Native::kMaxWorldReadbackOwners) {
					const auto handle = attached.owner->GetHandle();
					if (handle && (handles.empty() || handles.back().handle != handle))
						handles.push_back({ handle, geom->worldBound });
				}
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, rejectReason);
				AddMissingShape(a_request.missingShapes, a_nifPath);
				return;
			}
			const auto rows = TransformToRows3x4(FromNiTransform(geom->world));
			if (!IsInvertibleTransform3x4(rows)) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, kRejectInvalidNifTransform);
				AddMissingShape(a_request.missingShapes, a_nifPath);
				return;
			}
			if (extracted.vertexCount > 65535u || extracted.indexCount > 65535u * 3u) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, kRejectUnsupportedMeshCounts);
				AddMissingShape(a_request.missingShapes, a_nifPath);
				return;
			}
			const uint64_t shapeGrowth = a_request.attachedShapes.size() == a_request.attachedShapes.capacity() ?
			                                 uint64_t(std::max<size_t>(1, a_request.attachedShapes.capacity())) * sizeof(CapturedAttachedShape) * 2u :
			                                 0u;
			PreparationMemoryReservation shapeReservation(shapeGrowth);
			if (!shapeReservation) {
				a_request.captureBudgetExceeded = true;
				return;
			}
			const CaptureCache::Key key{ reinterpret_cast<uintptr_t>(extracted.rendererData),
				extracted.vertexCount, extracted.stride, extracted.firstIndex, extracted.indexCount };
			const auto vertexBytes = uint64_t(extracted.vertexCount) * extracted.stride;
			const auto* first = extracted.rawIndices + extracted.firstIndex;
			std::shared_ptr<const CapturedMeshSlice> mesh;
			const auto found = a_cache.meshes.find(key);
			if (found != a_cache.meshes.end())
				mesh = found->second.mesh.lock();
			// Engine buffers can be freed and reused between passes, never within one.
			const bool verify = mesh && a_cache.verifyBytes && found->second.verifiedPass != a_cache.pass;
			if (verify && (mesh->vertices.size() != vertexBytes || mesh->indices.size() != extracted.indexCount || std::memcmp(mesh->vertices.data(), extracted.rawVertices, size_t(vertexBytes)) != 0 || std::memcmp(mesh->indices.data(), first, size_t(extracted.indexCount) * sizeof(uint16_t)) != 0))
				mesh.reset();
			else if (verify)
				found->second.verifiedPass = a_cache.pass;
			if (!mesh) {
				const auto bytes = vertexBytes + uint64_t(extracted.indexCount) * sizeof(uint16_t);
				PreparationMemoryReservation meshReservation(bytes + sizeof(CapturedMeshSlice) + sizeof(CaptureCache::Key));
				if (!meshReservation) {
					a_request.captureBudgetExceeded = true;
					return;
				}
				auto owned = std::make_shared<CapturedMeshSlice>();
				owned->vertexCount = extracted.vertexCount;
				owned->stride = extracted.stride;
				owned->vertices.assign(extracted.rawVertices, extracted.rawVertices + size_t(vertexBytes));
				owned->indices.assign(first, first + extracted.indexCount);
				mesh = std::move(owned);
				a_cache.meshes.insert_or_assign(key, CaptureCache::Entry{ mesh, a_cache.pass });
			}
			const CasterSource source{ reinterpret_cast<uintptr_t>(geom), reinterpret_cast<uintptr_t>(extracted.rawVertices),
				reinterpret_cast<uintptr_t>(extracted.rawIndices), extracted.vertexCount, extracted.indexCount,
				extracted.stride, extracted.firstIndex };
			if (extracted.alpha) {
				PreparationMemoryReservation reservation(sizeof(AlphaBakeInput) * 2u + extracted.alpha->path.size());
				if (!reservation) {
					a_request.captureBudgetExceeded = true;
					return;
				}
				a_request.alphaShapes.push_back({ MakeShapeIdentity(a_ownerFormID, ordinal), std::move(mesh), rows, std::move(*extracted.alpha), extracted.primaryReceiver, extracted.shadowCaster,
					a_source, a_request.illumination ? source : CasterSource{}, std::move(extracted.illumination) });
				return;
			}
			a_request.attachedShapes.push_back({ MakeShapeIdentity(a_ownerFormID, ordinal), std::move(mesh), rows,
				source, extracted.primaryReceiver, extracted.shadowCaster, a_source, std::move(extracted.illumination) });
		}

		struct CachedDecodedMesh
		{
			std::vector<float3> positions;
			std::vector<uint32_t> indices;
			uint64_t bytes = 0;
		};

		struct ExtractedModelShape
		{
			uint32_t ordinal = 0;
			std::shared_ptr<const CachedDecodedMesh> mesh;
			AffineTransform toModel{};
			bool primaryReceiver = true, shadowCaster = true;
			SwitchPath switchPath;
			std::shared_ptr<const IlluminationCapture> illumination;
		};

		struct CachedModelExtraction
		{
			std::vector<ExtractedModelShape> shapes;
			struct AlphaModelShape
			{
				uint32_t ordinal;
				std::shared_ptr<const CapturedMeshSlice> mesh;
				AffineTransform toModel;
				AlphaBakeMaterial material;
				bool primaryReceiver, shadowCaster;
				SwitchPath switchPath;
				std::shared_ptr<const IlluminationSource> illumination;
			};
			std::vector<AlphaModelShape> alphaShapes;
			uint32_t missing = 0;
			std::vector<std::pair<std::string, uint32_t>> rejections;
			uint64_t bytes = 0;
		};

		void WalkDemandModelSubtree(
			RE::NiAVObject* a_obj, const AffineTransform& a_parentTransform, uint32_t& a_shapeOrdinal,
			uint32_t a_depth, CachedModelExtraction& a_out, bool illumination, bool interior,
			const IlluminationPlacement* materials, const SwitchPath& a_path = {})
		{
			if (!a_obj || a_obj->GetAppCulled())
				return;
			if (a_depth > kMaxSceneGraphDepth) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, kRejectSceneGraphDepth);
				++a_out.missing;
				return;
			}
			if (a_obj->GetControllers() != nullptr) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, kRejectControlledSubtree);
				++a_out.missing;
				return;
			}
			const auto currentTransform = ComposeAffine(a_parentTransform, FromNiTransform(a_obj->local));
			if (auto* node = a_obj->AsNode()) {
				VisitChildPaths(*node, a_depth, a_path, [&](RE::NiAVObject* a_child, const SwitchPath& path) {
					WalkDemandModelSubtree(a_child, currentTransform, a_shapeOrdinal, a_depth + 1, a_out, illumination, interior, materials, path);
				});
				return;
			}
			auto* geom = a_obj->AsGeometry();
			if (!geom)
				return;

			const uint32_t ordinal = a_shapeOrdinal++;
			ExtractedShapeDesc extracted{};
			std::string_view rejectReason;
			const auto status = InspectGeometry(*geom, extracted, rejectReason, illumination, interior, false, materials, ordinal);
			if (status == GeometryInspectResult::SkippedNonShadow)
				return;
			if (status == GeometryInspectResult::Rejected) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, rejectReason);
				++a_out.missing;
				return;
			}
			const auto rows = TransformToRows3x4(currentTransform);
			if (!IsInvertibleTransform3x4(rows)) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, kRejectInvalidNifTransform);
				++a_out.missing;
				return;
			}
			if (extracted.alpha) {
				const uint64_t vertexBytes = uint64_t(extracted.vertexCount) * extracted.stride;
				const uint64_t bytes = vertexBytes + uint64_t(extracted.indexCount) * sizeof(uint16_t);
				PreparationMemoryReservation reservation(bytes + sizeof(CapturedMeshSlice) + sizeof(CachedModelExtraction::AlphaModelShape) + extracted.alpha->path.size());
				if (!reservation)
					throw PreparationMemoryDeferred{};
				auto owned = std::make_shared<CapturedMeshSlice>();
				owned->vertexCount = extracted.vertexCount;
				owned->stride = extracted.stride;
				owned->vertices.assign(extracted.rawVertices, extracted.rawVertices + size_t(vertexBytes));
				const auto* first = extracted.rawIndices + extracted.firstIndex;
				owned->indices.assign(first, first + extracted.indexCount);
				a_out.bytes += bytes;
				a_out.alphaShapes.push_back({ ordinal, std::move(owned), currentTransform, std::move(*extracted.alpha), extracted.primaryReceiver, extracted.shadowCaster, a_path, std::move(extracted.illumination) });
				return;
			}
			PreparationMemoryReservation reservation(uint64_t(extracted.vertexCount) * sizeof(float3) +
													 (extracted.illumination ? extracted.illumination->DecodedBytes(extracted.vertexCount) : 0) +
													 uint64_t(extracted.indexCount) * sizeof(uint32_t) + sizeof(CachedDecodedMesh) + sizeof(ExtractedModelShape));
			if (!reservation)
				throw PreparationMemoryDeferred{};
			auto mesh = std::make_shared<CachedDecodedMesh>();
			if (!DecodeRawMeshBuffers(extracted.rawVertices, extracted.vertexCount, extracted.stride,
					extracted.rawIndices, extracted.firstIndex, extracted.indexCount,
					mesh->positions, mesh->indices)) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, kRejectInvalidDecodedMesh);
				++a_out.missing;
				return;
			}
			mesh->bytes = uint64_t(mesh->positions.size()) * sizeof(float3) +
			              uint64_t(mesh->indices.size()) * sizeof(uint32_t);
			auto capture = extracted.illumination ? extracted.illumination->Decode(
														{ extracted.rawVertices, size_t(extracted.vertexCount) * extracted.stride }, extracted.stride) :
			                                        nullptr;
			a_out.bytes += 128ull + mesh->bytes + (capture ? capture->Bytes() : 0);
			a_out.shapes.push_back({ ordinal, std::move(mesh), currentTransform, extracted.primaryReceiver, extracted.shadowCaster, a_path, std::move(capture) });
		}

		struct CaptureVisitContext
		{
			SubcellKey key;
			uint32_t size = 0;
			CaptureCache& cache;
			ankerl::unordered_dense::set<uint32_t>& visitedRefs;
			ScenePrepRequest& request;
		};

		RE::BSContainer::ForEachResult VisitCapturedReference(
			CaptureVisitContext& a_context, RE::TESObjectREFR* a_ref, uint32_t a_observedID = 0,
			const RE::NiPoint3* a_observedPosition = nullptr)
		{
			auto& request = a_context.request;
			auto& visitedRefs = a_context.visitedRefs;
			auto& captureCache = a_context.cache;
			const auto& a_key = a_context.key;
			const auto a_size = a_context.size;
			if (request.captureBudgetExceeded)
				return RE::BSContainer::ForEachResult::kStop;
			if (!a_ref || (!a_observedID && (a_ref->IsDeleted() || a_ref->IsDisabled() || a_ref->IsDynamicForm())))
				return RE::BSContainer::ForEachResult::kContinue;
			const uint32_t refID = a_observedID ? a_observedID : a_ref->GetFormID();
			if (!refID || visitedRefs.contains(refID))
				return RE::BSContainer::ForEachResult::kContinue;
			if (visitedRefs.size() % 256u == 0u && !HasAvailableSystemMemory(256u * (sizeof(uint32_t) + sizeof(UnattachedModelPlacement)))) {
				request.captureBudgetExceeded = true;
				return RE::BSContainer::ForEachResult::kStop;
			}
			if (!visitedRefs.insert(refID).second)
				return RE::BSContainer::ForEachResult::kContinue;

			const auto pos = a_observedPosition ? *a_observedPosition : a_ref->GetPosition();
			if (request.worldspace && !InCandidateHaloXY(pos.x, pos.y, a_key.x, a_key.y, a_size))
				return RE::BSContainer::ForEachResult::kContinue;

			const auto* base = a_ref->GetBaseObject();
			if (!base) {
				RecordRejection(request.rejectionReasons, request.failedShapes, kRejectUnresolvedBase);
				++request.unlocalizedRejections;
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) {
				RecordRejection(request.rejectionReasons, request.failedShapes, kRejectInvalidPlacement);
				++request.unlocalizedRejections;
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (const auto* light = base->As<RE::TESObjectLIGH>()) {
				if (request.consolidate || InsideSubcellXY(pos.x, pos.y, a_key.x, a_key.y, a_size)) {
					if (request.lights.size() < kMaxPreparedLights) {
						PreparedLight prepared;
						prepared.referenceID = refID;
						prepared.position = float3{ pos.x, pos.y, pos.z };
						prepared.color = float3{
							float(light->data.color.red) / 255.0f,
							float(light->data.color.green) / 255.0f,
							float(light->data.color.blue) / 255.0f
						};
						prepared.radius = float(light->data.radius);
						prepared.fade = light->fade;
						prepared.emitterRadius = 0.0f;
						prepared.falloffExponent = light->data.fallofExponent;
						prepared.flags = light->data.flags.underlying();
						if (std::isfinite(prepared.radius) && std::isfinite(prepared.fade) &&
							std::isfinite(prepared.falloffExponent))
							request.lights.push_back(prepared);
						else
							++request.rejectedLights;
					} else {
						request.lightCapacityExceeded = true;
						++request.rejectedLights;
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (request.illumination && DX12Native::IsPlacedMover(base)) {
				if (request.placedMovers.size() < kMaxPlacedMoversPerTile &&
					(request.consolidate || InsideSubcellXY(pos.x, pos.y, a_key.x, a_key.y, a_size))) {
					if (auto handle = a_ref->GetHandle())
						request.placedMovers.push_back(handle);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}

			const auto* refFile = a_ref->GetFile(0);
			const std::string_view plugin = refFile ? refFile->GetFilename() : std::string_view{};
			const auto* modeled = base->As<RE::TESModel>();
			const auto* modelPath = modeled ? modeled->GetModel() : nullptr;
			const bool hasModelPath = modelPath && modelPath[0] != '\0';
			const auto nifPath = hasModelPath ? NormalizeNifPath(modelPath) : std::nullopt;
			const std::string_view nifView = nifPath ? std::string_view(*nifPath) : std::string_view{};

			const auto* stat = base->As<RE::TESObjectSTAT>();
			if (stat && stat->IsSkyObject())
				return RE::BSContainer::ForEachResult::kContinue;
			auto* root = a_ref->Get3D();
			PreparationBounds bounds;
			const bool knownBounds = root && bounds.IncludeSphere(root->worldBound.center.x, root->worldBound.center.y, root->worldBound.radius);
			const auto beforeRejections = request.failedShapes;
			const SKSE::stl::scope_exit accountUnlocalized([&]() noexcept {
				if (!knownBounds)
					request.unlocalizedRejections += request.failedShapes - beforeRejections;
			});
			const bool vegetation = request.illumination && base->Is(RE::FormType::Tree, RE::FormType::Flora);
			// Streamed tree LOD covers vegetation outside the attached cells.
			if (vegetation && !root)
				return RE::BSContainer::ForEachResult::kContinue;
			const bool supportedStatic = vegetation || base->Is(
														   RE::FormType::Static, RE::FormType::StaticCollection,
														   RE::FormType::Furniture, RE::FormType::MovableStatic);
			if (!supportedStatic) {
				if (hasModelPath && (request.consolidate || (knownBounds ? bounds.MayOverlap(a_key.x, a_key.y, a_size) :
																		   !request.worldspace || InsideSubcellXY(pos.x, pos.y, a_key.x, a_key.y, a_size)))) {
					RecordRejection(request.rejectionReasons, request.failedShapes, kRejectUnsupportedModeledRecord);
					AddNifSource(request, plugin, nifView);
					AddMissingShape(request.missingShapes, nifView);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (!nifView.empty())
				AddNifSource(request, plugin, nifView);

			if (root) {
				if (!request.consolidate && knownBounds && !bounds.MayOverlap(a_key.x, a_key.y, a_size))
					return RE::BSContainer::ForEachResult::kContinue;
				uint32_t ordinal = 0;
				CaptureAttachedSubtree(root, refID, nifView, ordinal, 0, request, captureCache, ReadPlacement(*a_ref),
					{ request.illumination ? a_ref : nullptr, vegetation });
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (base->Is(RE::FormType::MovableStatic) || a_ref->HasVMAD()) {
				RecordRejection(request.rejectionReasons, request.failedShapes, kRejectRuntimeDependentPlacement);
				AddMissingShape(request.missingShapes, nifView);
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (!nifPath) {
				RecordRejection(request.rejectionReasons, request.failedShapes, kRejectMissingMeshPath);
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto placement = PlacementFromEulerXYZ(
				float3{ pos.x, pos.y, pos.z },
				float3{ a_ref->GetAngleX(), a_ref->GetAngleY(), a_ref->GetAngleZ() },
				a_ref->GetScale());
			if (!placement) {
				RecordRejection(request.rejectionReasons, request.failedShapes, kRejectInvalidPlacement);
				AddMissingShape(request.missingShapes, nifView);
				return RE::BSContainer::ForEachResult::kContinue;
			}
			request.unattachedPlacements.push_back({ refID,
				*nifPath,
				*placement,
				ReadPlacement(*a_ref),
				request.illumination && stat ? CaptureIlluminationPlacement(*stat, *nifPath) : nullptr });
			return RE::BSContainer::ForEachResult::kContinue;
		}

		template <class Elapsed, class Visit>
		bool CaptureInteriorSlices(
			CaptureVisitContext& a_context, SceneCaptureProgress* a_progress, const RE::TESObjectCELL* a_cell,
			double a_sliceUs, const Elapsed& a_elapsedUs, Visit&& a_visitRef)
		{
			auto& request = a_context.request;
			using Reference = SceneCaptureProgress::Reference;
			const auto enumerate = [&](std::vector<Reference>& refs, bool capturePrefix) {
				ankerl::unordered_dense::set<uint32_t> seen;
				a_cell->ForEachReference([&](RE::TESObjectREFR* ref) {
					if (!ref || ref->IsDynamicForm())
						return RE::BSContainer::ForEachResult::kContinue;
					const auto id = ref->GetFormID();
					if (!id || seen.contains(id))
						return RE::BSContainer::ForEachResult::kContinue;
					if (refs.size() % 256u == 0u &&
						!HasAvailableSystemMemory(256u * (sizeof(Reference) + 4u * sizeof(uint32_t)))) {
						request.captureBudgetExceeded = true;
						return RE::BSContainer::ForEachResult::kStop;
					}
					seen.insert(id);
					const bool eligible = !ref->IsDeleted() && !ref->IsDisabled();
					refs.push_back({ id, reinterpret_cast<uintptr_t>(ref), eligible });
					if (capturePrefix && a_progress->next + 1 == refs.size() &&
						(!a_progress->next || a_sliceUs <= 0.0 || a_elapsedUs() < a_sliceUs)) {
						++a_progress->next;
						if (eligible)
							a_visitRef(ref, id);
					}
					return request.captureBudgetExceeded ? RE::BSContainer::ForEachResult::kStop : RE::BSContainer::ForEachResult::kContinue;
				});
			};
			const bool firstSlice = !a_progress->initialized;
			if (firstSlice) {
				enumerate(a_progress->references, true);
				a_progress->initialized = true;
				if (!request.captureBudgetExceeded && a_progress->next < a_progress->references.size()) {
					request.captureMs += a_elapsedUs() / 1000.0;
					return false;
				}
			}
			const auto first = a_progress->next;
			while (!request.captureBudgetExceeded && a_progress->next < a_progress->references.size()) {
				if (a_progress->next != first && a_sliceUs > 0.0 && a_elapsedUs() >= a_sliceUs)
					break;
				const auto& entry = a_progress->references[a_progress->next++];
				if (!entry.eligible)
					continue;
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(entry.formID);
				if (reinterpret_cast<uintptr_t>(ref) != entry.identity || !ref ||
					ref->IsDeleted() || ref->IsDisabled() || ref->IsDynamicForm()) {
					*a_progress = {};
					return false;
				}
				a_visitRef(ref, entry.formID);
			}
			if (!request.captureBudgetExceeded && (a_progress->next < a_progress->references.size() ||
													  (!firstSlice && a_progress->next != first && a_sliceUs > 0.0 && a_elapsedUs() >= a_sliceUs))) {
				request.captureMs += a_elapsedUs() / 1000.0;
				return false;
			}
			if (!request.captureBudgetExceeded && !firstSlice) {
				std::vector<Reference> current;
				enumerate(current, false);
				std::ranges::sort(current, {}, &Reference::formID);
				std::ranges::sort(a_progress->references, {}, &Reference::formID);
				if (!request.captureBudgetExceeded && (current != a_progress->references || !a_cell->IsAttached())) {
					*a_progress = {};
					return false;
				}
			}
			request.enumerationComplete = !request.captureBudgetExceeded && a_cell->IsAttached();
			return true;
		}

		template <class Elapsed, class Visit>
		bool CaptureExteriorCells(
			CaptureVisitContext& a_context, SceneCaptureProgress* a_progress, const RE::TESWorldSpace* a_world,
			double a_sliceUs, const Elapsed& a_elapsedUs, Visit&& a_visitRef)
		{
			auto& request = a_context.request;
			auto& captureCache = a_context.cache;
			const auto& a_key = a_context.key;
			const auto a_size = a_context.size;
			request.enumerationComplete = false;
			const auto coreWindow = SubcellExteriorCellWindow(a_key.x, a_key.y, a_size, 0);
			const auto haloWindow = SubcellExteriorCellWindow(a_key.x, a_key.y, a_size, 1);

			const int64_t coreWidth = int64_t(coreWindow.maxCellX) - coreWindow.minCellX + 1;
			const int64_t coreHeight = int64_t(coreWindow.maxCellY) - coreWindow.minCellY + 1;
			std::vector<bool> coreAttached(
				coreWidth > 0 && coreHeight > 0 && coreWidth <= 32 && coreHeight <= 32 ?
					size_t(coreWidth * coreHeight) :
					0u,
				false);

			using CellIdentity = SceneCaptureProgress::ExteriorCell;
			using Reference = SceneCaptureProgress::Reference;
			struct LiveCell
			{
				CellIdentity identity;
				const RE::TESObjectCELL* cell;
			};
			std::vector<LiveCell> cells;
			if (const auto* gridCells = globals::game::tes->gridCells) {
				for (uint32_t gx = 0; gx < gridCells->length; ++gx) {
					for (uint32_t gy = 0; gy < gridCells->length; ++gy) {
						auto* extCell = gridCells->GetCell(gx, gy);
						if (!extCell || !extCell->IsAttached() || !extCell->IsExteriorCell())
							continue;
						const auto* coords = extCell->GetCoordinates();
						if (!coords)
							continue;
						const int32_t cx = coords->cellX, cy = coords->cellY;
						const bool inCore = cx >= coreWindow.minCellX && cx <= coreWindow.maxCellX &&
						                    cy >= coreWindow.minCellY && cy <= coreWindow.maxCellY;
						if (inCore && !coreAttached.empty())
							coreAttached[size_t(cx - coreWindow.minCellX) * size_t(coreHeight) + size_t(cy - coreWindow.minCellY)] = true;
						if (cx < haloWindow.minCellX || cx > haloWindow.maxCellX ||
							cy < haloWindow.minCellY || cy > haloWindow.maxCellY)
							continue;
						const auto* land = inCore ? extCell->GetRuntimeData().cellLand : nullptr;
						cells.push_back({ { extCell->GetFormID(), reinterpret_cast<uintptr_t>(extCell),
											  land && land->loadedData ? reinterpret_cast<uintptr_t>(std::addressof(*land->loadedData)) : 0, inCore, false },
							extCell });
					}
				}
			}
			if (a_world->persistentCell)
				cells.push_back({ { a_world->persistentCell->GetFormID(), reinterpret_cast<uintptr_t>(a_world->persistentCell),
									  0, false, true },
					a_world->persistentCell });
			request.hasUnattachedCells = coreAttached.empty() || !std::ranges::all_of(coreAttached, std::identity{});

			const auto captureTerrain = [&](const LiveCell& entry) {
				if (!entry.identity.core || request.captureBudgetExceeded)
					return;
				if (const auto* land = entry.cell->GetRuntimeData().cellLand; land && land->loadedData) {
					const uint32_t landID = land->GetFormID();
					const uint32_t landOwner = landID ? landID : entry.identity.formID;
					uint32_t landOrdinal = kTerrainOrdinalBase;
					for (uint32_t q = 0; q < 4; ++q) {
						if (auto* meshNode = land->loadedData->mesh[q])
							CaptureAttachedSubtree(meshNode, landOwner, {}, landOrdinal, 0, request, captureCache);
						else if (auto* geom = land->loadedData->geom[q].get())
							CaptureAttachedSubtree(geom, landOwner, {}, landOrdinal, 0, request, captureCache);
					}
				}
			};
			bool advanced = false;
			const auto sliceExpired = [&] { return advanced && a_sliceUs > 0.0 && a_elapsedUs() >= a_sliceUs; };
			const auto sortReferences = [](auto& refs) {
				std::ranges::sort(refs, [](const Reference& left, const Reference& right) {
					return std::tie(left.formID, left.identity, left.eligible) < std::tie(right.formID, right.identity, right.eligible);
				});
			};
			const auto enumerate = [&](const LiveCell& entry, std::vector<Reference>& refs, bool capturePrefix) {
				entry.cell->ForEachReference([&](RE::TESObjectREFR* ref) {
					if (request.captureBudgetExceeded)
						return RE::BSContainer::ForEachResult::kStop;
					if (!ref || ref->IsDynamicForm())
						return RE::BSContainer::ForEachResult::kContinue;
					const auto id = ref->GetFormID();
					if (!id)
						return RE::BSContainer::ForEachResult::kContinue;
					const auto pos = ref->GetPosition();
					if (!InCandidateHaloXY(pos.x, pos.y, a_key.x, a_key.y, a_size))
						return RE::BSContainer::ForEachResult::kContinue;
					if (refs.size() % 256u == 0u && !HasAvailableSystemMemory(256u * sizeof(Reference))) {
						request.captureBudgetExceeded = true;
						return RE::BSContainer::ForEachResult::kStop;
					}
					const bool eligible = !ref->IsDeleted() && !ref->IsDisabled();
					refs.push_back({ id, reinterpret_cast<uintptr_t>(ref), eligible });
					if (capturePrefix && a_progress->nextReference + 1 == refs.size() && !sliceExpired()) {
						++a_progress->nextReference;
						advanced = true;
						if (eligible)
							return a_visitRef(ref, id, &pos);
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			};
			if (!a_progress) {
				for (const auto& entry : cells) {
					if (request.captureBudgetExceeded)
						break;
					entry.cell->ForEachReference(a_visitRef);
					captureTerrain(entry);
				}
			} else {
				if (!a_progress->initialized) {
					a_progress->exteriorCells.reserve(cells.size());
					for (const auto& entry : cells)
						a_progress->exteriorCells.push_back(entry.identity);
					a_progress->exteriorReferences.resize(cells.size());
					a_progress->initialized = true;
				} else if (cells.size() != a_progress->exteriorCells.size() ||
						   !std::ranges::equal(cells, a_progress->exteriorCells, {}, &LiveCell::identity)) {
					*a_progress = {};
					return false;
				}
				while (!request.captureBudgetExceeded && a_progress->next < cells.size() && !sliceExpired()) {
					const auto i = a_progress->next;
					auto& refs = a_progress->exteriorReferences[i];
					if (!a_progress->cellEnumerated) {
						enumerate(cells[i], refs, true);
						a_progress->cellEnumerated = true;
						advanced = true;
					}
					while (!request.captureBudgetExceeded && a_progress->nextReference < refs.size() && !sliceExpired()) {
						const auto& observed = refs[a_progress->nextReference++];
						advanced = true;
						if (!observed.eligible)
							continue;
						auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(observed.formID);
						if (!ref || reinterpret_cast<uintptr_t>(ref) != observed.identity ||
							ref->IsDeleted() || ref->IsDisabled() || ref->IsDynamicForm()) {
							*a_progress = {};
							return false;
						}
						a_visitRef(ref, observed.formID);
					}
					if (a_progress->nextReference < refs.size() || (cells[i].identity.core && sliceExpired()))
						break;
					captureTerrain(cells[i]);
					sortReferences(refs);
					++a_progress->next;
					a_progress->nextReference = 0;
					a_progress->cellEnumerated = false;
					advanced = true;
				}
				if (!request.captureBudgetExceeded && (a_progress->next < cells.size() ||
														  (a_progress->sliced && sliceExpired()))) {
					a_progress->sliced = true;
					request.captureMs += a_elapsedUs() / 1000.0;
					return false;
				}
				if (a_progress->sliced && !request.captureBudgetExceeded) {
					for (size_t i = 0; i < cells.size() && !request.captureBudgetExceeded; ++i) {
						std::vector<Reference> current;
						enumerate(cells[i], current, false);
						sortReferences(current);
						if (!request.captureBudgetExceeded && current != a_progress->exteriorReferences[i]) {
							*a_progress = {};
							return false;
						}
					}
				}
			}
			return true;
		}
	}

	std::optional<ScenePrepRequest> CaptureScenePrepRequest(
		SubcellKey a_key, uint32_t a_size, const RE::TESObjectCELL* a_cell,
		const RE::TESWorldSpace* a_world, bool a_predictive, bool a_corner, bool a_consolidate, bool a_loading,
		SceneCaptureProgress* a_progress, double a_sliceUs, SceneCaptureMeshCache* a_sharedCache)
	{
		if (!a_key.scope || !std::ranges::contains(kSubcellSizes, a_size) || !a_cell)
			return std::nullopt;
		if (!a_world && (!a_cell->IsInteriorCell() || a_cell->GetFormID() != a_key.scope))
			return std::nullopt;
		if (a_world && (!globals::game::tes || a_world->GetFormID() != a_key.scope))
			return std::nullopt;

		ZoneScopedN("DX12::Preparation::Capture");
		const auto captureStarted = Util::GetQpcTicks();
		if (a_progress && !a_cell->IsAttached()) {
			*a_progress = {};
			return std::nullopt;
		}
		const bool illumination = globals::features::dx12Control.ExecutesRaytracedIllumination();
		ScenePrepRequest local;
		auto& request = a_progress ? a_progress->request : local;
		CaptureCache localCache;
		auto& captureCache = a_sharedCache ? *a_sharedCache : (a_progress ? a_progress->meshCache : localCache);
		captureCache.verifyBytes = a_sharedCache || a_progress;
		++captureCache.pass;
		if (a_progress && a_progress->initialized) {
			if (request.illumination != illumination || request.key != a_key || request.size != a_size || request.loading != a_loading ||
				request.worldspace != bool(a_world) || request.consolidate != a_consolidate) {
				*a_progress = {};
				return std::nullopt;
			}
		} else {
			request.illumination = illumination;
			request.key = a_key;
			request.size = a_size;
			request.worldspace = a_world != nullptr;
			request.predictive = a_predictive;
			request.corner = a_corner;
			request.consolidate = a_consolidate && !a_world;
			request.loading = a_loading;
		}
		const auto elapsedUs = [&] { return Util::QpcElapsedUs(captureStarted, Util::GetQpcTicks(), Util::GetQpcFrequency()); };
		ankerl::unordered_dense::set<uint32_t> localVisitedRefs;
		auto& visitedRefs = a_progress ? a_progress->visitedRefs : localVisitedRefs;

		CaptureVisitContext visitContext{ a_key, a_size, captureCache, visitedRefs, request };
		const auto visitRef = [&](RE::TESObjectREFR* a_ref, uint32_t observedID = 0,
								  const RE::NiPoint3* observedPosition = nullptr) -> RE::BSContainer::ForEachResult {
			return VisitCapturedReference(visitContext, a_ref, observedID, observedPosition);
		};

		if (a_progress && !request.worldspace) {
			if (!CaptureInteriorSlices(visitContext, a_progress, a_cell, a_sliceUs, elapsedUs, visitRef))
				return std::nullopt;
		} else if (!request.worldspace) {
			request.enumerationComplete = a_cell->IsAttached();
			a_cell->ForEachReference(visitRef);
		} else {
			if (!CaptureExteriorCells(visitContext, a_progress, a_world, a_sliceUs, elapsedUs, visitRef))
				return std::nullopt;
		}

		if (request.lightCapacityExceeded && request.rejectionReasons.size() < kMaxRejectionReasons)
			request.rejectionReasons.emplace_back(kRejectTileLightCapacity, 1u);

		request.captureMs += elapsedUs() / 1000.0;
		return std::move(request);
	}

	struct ScenePrepWorker::State
	{
		explicit State(std::shared_ptr<TaskScheduler> executor) : scheduler(std::move(executor)),
																  engineOwner(nextEngineOwner.fetch_add(1, std::memory_order_relaxed)) {}
		std::shared_ptr<TaskScheduler> scheduler;
		inline static std::atomic<uint64_t> nextEngineOwner{ 1 };
		const uint64_t engineOwner;
		std::atomic<bool> retirementPending{ false }, publicationPending{ false };

		void RequestEngine(std::atomic<bool>& pending, EngineOperation operation)
		{
			if (pending.exchange(true, std::memory_order_acq_rel))
				return;
			const EngineRequest request{ { .owner = engineOwner, .phase = EnginePhase::Game, .operation = operation } };
			scheduler->EngineRequests().Request(request);
		}

		void RequestRetirement() { RequestEngine(retirementPending, EngineOperation::RetireSceneModels); }
		void RequestPublication() { RequestEngine(publicationPending, EngineOperation::PublishPreparedScene); }

		bool TakeRetirement()
		{
			if (!retirementPending.load(std::memory_order_acquire))
				return false;
			std::scoped_lock lock(mutex);
			if (!retirementPending.exchange(false, std::memory_order_acq_rel))
				return false;
			scheduler->EngineRequests().Take(engineOwner, EnginePhase::Game, EngineOperation::RetireSceneModels);
			return true;
		}

		// Called under mutex, serialized with completion so clearing the latch cannot lose a publication.
		void ClearPublication()
		{
			publicationPending.store(false, std::memory_order_release);
			scheduler->EngineRequests().Take(engineOwner, EnginePhase::Game, EngineOperation::PublishPreparedScene);
		}
		mutable std::mutex mutex;
		std::condition_variable finished;
		std::vector<std::shared_ptr<Work>> jobs;
		std::atomic<uint64_t> generation{ 1 };
	};

	struct ScenePrepWorker::Work : std::enable_shared_from_this<Work>
	{
		struct DecodeInput
		{
			std::shared_ptr<const CapturedMeshSlice> mesh;
			std::shared_ptr<const CachedDecodedMesh> decoded;
		};

		std::shared_ptr<State> owner;
		ScenePrepRequest request;
		ScenePrepResult result;
		const uint64_t epoch;
		const int64_t started = Util::GetQpcTicks();
		std::atomic<bool> canceled{ false };
		bool done = false;  // owner->mutex
		std::vector<RE::NiPointer<RE::NiObject>> retired;
		std::vector<DecodeInput> decodeInputs;
		std::atomic<size_t> decodeRemaining{ 0 };
		std::atomic<bool> decodeFailed{ false }, decodeMemoryDeferred{ false };

		std::unordered_set<uint64_t> emittedIdentities;
		uint64_t cacheAllowance = 0;
		std::unordered_map<std::string, std::shared_ptr<const CachedModelExtraction>> modelCache;
		uint64_t modelCacheBytes = 0;
		size_t nextPlacement = 0;

		Work(std::shared_ptr<State> state, ScenePrepRequest input) :
			owner(std::move(state)), request(std::move(input)), epoch(owner->generation.load(std::memory_order_acquire))
		{
			result.publication.key = request.key;
		}

		bool Canceled() const
		{
			return globals::game::quitGame || canceled.load(std::memory_order_acquire) || epoch != owner->generation.load(std::memory_order_acquire);
		}

		void Finish() noexcept
		{
			result.consolidationAttempt = request.consolidate;
			result.predictive = request.predictive;
			result.corner = request.corner;
			result.captureMs = request.captureMs;
			result.preparationMs = Util::QpcElapsedUs(started, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
			request.attachedShapes.clear();
			request.unattachedPlacements.clear();
			decodeInputs.clear();
			modelCache.clear();
			emittedIdentities.clear();
			if (Canceled())
				owner->scheduler->RecordCancellation(TaskLane::ScenePrepare);
			{
				std::scoped_lock lock(owner->mutex);
				done = true;
				const bool wasCanceled = Canceled();
				if (!retired.empty() || wasCanceled)
					owner->RequestRetirement();
				if (!wasCanceled)
					owner->RequestPublication();
			}
			owner->finished.notify_all();
		}

		void Fail(std::string_view reason, bool memoryDeferred = false) noexcept
		{
			try {
				result = {};
				result.publication.key = request.key;
				result.publication.memoryDeferred = memoryDeferred;
				result.failure.assign(reason.substr(0, 240));
			} catch (...) {
				result.publication.validated = false;
			}
			Finish();
		}

		template <class Function>
		bool Schedule(TaskLane lane, Function fn) noexcept
		{
			try {
				return owner->scheduler->TrySubmit(lane, [self = shared_from_this(), fn = std::move(fn)]() mutable {
					if (self->Canceled()) {
						self->Finish();
						return;
					}
					try {
						fn(*self);
					} catch (const PreparationMemoryDeferred&) {
						self->Fail(kFailureSystemMemoryBudgetDeferred, true);
					} catch (const std::bad_alloc&) {
						self->Fail(kFailureSystemMemoryAllocationDeferred, true);
					} catch (const std::exception& error) {
						self->Fail(error.what());
					} catch (...) {
						self->Fail(kFailureUnknown);
					}
				});
			} catch (...) {
				return false;
			}
		}

		void EmitShape(
			uint64_t a_identity, const std::vector<float3>& a_positions,
			const std::vector<uint32_t>& a_indices, const std::array<float, 12>& a_transform,
			std::string_view a_nifPath, CasterSource a_source = {}, bool primaryReceiver = true, bool shadowCaster = true,
			const ReferencePlacement& a_placement = {}, std::shared_ptr<const IlluminationCapture> illumination = {},
			const CapturedAttachedShape* attached = nullptr)
		{
			const auto& a_request = request;
			auto& pub = result.publication;
			const auto overlaps = OverlapsSubcellXY(a_positions, a_transform, a_request.key.x, a_request.key.y, a_request.size);
			if (!overlaps) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectInvalidPlacedBounds);
				AddMissingShape(pub.missingShapes, a_nifPath);
				return;
			}
			if (!*overlaps && !a_request.consolidate)
				return;
			++pub.eligibleShapes;
			const uint64_t bytes = uint64_t(a_positions.size()) * sizeof(float3) +
			                       uint64_t(a_indices.size()) * sizeof(uint32_t) + (illumination ? illumination->Bytes() : 0);
			if (!a_identity || !emittedIdentities.insert(a_identity).second) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectDuplicateShapeIdentity);
				return;
			}

			if (bytes > UINT64_MAX - pub.geometryBytes)
				throw std::overflow_error(std::string(kFailureGeometryBytesOverflow));
			const uint64_t hitBytes = attached && attached->illumination ? attached->illumination->DecodedBytes(a_positions.size()) : 0;
			PreparationMemoryReservation reservation(bytes + hitBytes + sizeof(Shape));
			if (!reservation)
				throw PreparationMemoryDeferred{};
			auto shape = std::make_shared<Shape>();
			shape->identity = a_identity;
			shape->casterSource = a_source;
			shape->primaryReceiver = primaryReceiver;
			shape->shadowCaster = shadowCaster;
			shape->source = a_placement;
			shape->illumination = attached && attached->illumination ?
			                          attached->illumination->Decode(attached->mesh->vertices, attached->mesh->stride) :
			                          std::move(illumination);
			shape->positions = a_positions;
			shape->indices = a_indices;
			shape->mesh = MeshKey(std::as_bytes(std::span(shape->positions)), std::as_bytes(std::span(shape->indices)));
			shape->transform = a_transform;
			pub.geometryBytes += bytes + (attached ? shape->ShadingBytes() : 0);
			pub.shapes.push_back(std::move(shape));
		}

		void Start()
		{
			ZoneScopedN("DX12::Preparation::Start");
			auto& a_request = request;
			result.predictive = a_request.predictive;
			result.corner = a_request.corner;
			auto& pub = result.publication;
			pub.key = a_request.key;
			pub.lights = std::move(a_request.lights);
			pub.nifSources = a_request.nifSources;
			pub.missingShapes = a_request.missingShapes;
			pub.rejectionReasons = std::move(a_request.rejectionReasons);
			pub.failedShapes = a_request.failedShapes;
			pub.unlocalizedRejections = a_request.unlocalizedRejections;
			pub.rejectedLights = a_request.rejectedLights;
			pub.hasUnattachedCells = a_request.hasUnattachedCells;

			if (a_request.captureBudgetExceeded) {
				Fail(kFailureCaptureMemoryBudgetDeferred, true);
				return;
			}
			cacheAllowance = AvailablePreparationMemory() / std::max<uint64_t>(1u, owner->scheduler->Capacity()) / 2u;

			std::unordered_set<const CapturedMeshSlice*> seen;
			uint64_t reserved = 0;
			for (const auto& attached : request.attachedShapes) {
				if (!attached.mesh || !seen.insert(attached.mesh.get()).second)
					continue;
				const auto& mesh = *attached.mesh;
				const uint64_t bytes = uint64_t(mesh.vertexCount) * sizeof(float3) + uint64_t(mesh.indices.size()) * sizeof(uint32_t);
				if (reserved > cacheAllowance || bytes > cacheAllowance - reserved)
					continue;
				reserved += bytes;
				decodeInputs.push_back({ attached.mesh, {} });
			}
			if (decodeInputs.empty()) {
				PrepareAttached();
				return;
			}
			constexpr size_t kMeshesPerBatch = 16;
			constexpr uint64_t kDecodeBytesPerBatch = 512ull * 1024;
			const size_t suggested = std::max((decodeInputs.size() + kMeshesPerBatch - 1) / kMeshesPerBatch,
				size_t((reserved + kDecodeBytesPerBatch - 1) / kDecodeBytesPerBatch));
			const size_t batches = std::min({ size_t(owner->scheduler->Capacity()), decodeInputs.size(), std::max<size_t>(1, suggested) });
			const auto self = shared_from_this();
			decodeRemaining.store(batches + 1, std::memory_order_relaxed);
			for (size_t batch = 0; batch < batches; ++batch) {
				const size_t first = decodeInputs.size() * batch / batches;
				const size_t last = decodeInputs.size() * (batch + 1) / batches;
				bool queued = false;
				try {
					queued = owner->scheduler->TrySubmit(TaskLane::SceneDecode, [self, first, last] { self->DecodeBatch(first, last); });
				} catch (...) {}
				if (!queued)
					DecodeBatch(first, last);
			}
			DecodeDone();
		}

		void DecodeBatch(size_t first, size_t last) noexcept
		{
			try {
				ZoneScopedN("DX12::Preparation::DecodeBatch");
				for (size_t i = first; i < last && !Canceled(); ++i) {
					auto& input = decodeInputs[i];
					const auto& mesh = *input.mesh;
					PreparationMemoryReservation reservation(uint64_t(mesh.vertexCount) * sizeof(float3) +
															 uint64_t(mesh.indices.size()) * sizeof(uint32_t) + sizeof(CachedDecodedMesh));
					if (!reservation)
						continue;
					auto fresh = std::make_shared<CachedDecodedMesh>();
					if (!DecodeRawMeshBuffers(mesh.vertices.data(), mesh.vertexCount, mesh.stride,
							mesh.indices.data(), 0, static_cast<uint32_t>(mesh.indices.size()), fresh->positions, fresh->indices))
						continue;
					fresh->bytes = uint64_t(fresh->positions.size()) * sizeof(float3) + uint64_t(fresh->indices.size()) * sizeof(uint32_t);
					input.decoded = std::move(fresh);
				}
			} catch (const std::bad_alloc&) {
				decodeMemoryDeferred.store(true, std::memory_order_relaxed);
			} catch (...) {
				decodeFailed.store(true, std::memory_order_relaxed);
			}
			DecodeDone();
		}

		void DecodeDone() noexcept
		{
			if (decodeRemaining.fetch_sub(1, std::memory_order_acq_rel) != 1)
				return;
			if (Canceled()) {
				Finish();
				return;
			}
			if (decodeMemoryDeferred.load(std::memory_order_relaxed)) {
				Fail(kFailureDecodeMemoryAllocationDeferred, true);
				return;
			}
			if (decodeFailed.load(std::memory_order_relaxed)) {
				Fail(kFailureDecodeFailed);
				return;
			}
			if (!Schedule(TaskLane::ScenePrepare, [](Work& work) { work.PrepareAttached(); }))
				Fail(kFailurePrepareContinuationUnavailable);
		}

		void PrepareAttached()
		{
			ZoneScopedN("DX12::Preparation::PrepareAttached");
			auto& a_request = request;
			auto& pub = result.publication;
			std::unordered_map<const CapturedMeshSlice*, std::shared_ptr<const CachedDecodedMesh>> rawCache;
			uint64_t rawCacheBytes = 0;
			for (auto& input : decodeInputs) {
				if (input.decoded) {
					rawCacheBytes += input.decoded->bytes;
					rawCache.emplace(input.mesh.get(), std::move(input.decoded));
				}
			}
			decodeInputs.clear();

			for (const auto& attached : a_request.attachedShapes) {
				if (Canceled()) {
					result.failure.assign(kFailureCanceledByScene);
					Finish();
					return;
				}
				if (!attached.mesh) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectMissingCapturedMesh);
					continue;
				}
				const auto* sliceKey = attached.mesh.get();
				std::shared_ptr<const CachedDecodedMesh> decoded;
				if (const auto it = rawCache.find(sliceKey); it != rawCache.end()) {
					decoded = it->second;
				} else {
					const uint64_t bytes = uint64_t(attached.mesh->vertexCount) * sizeof(float3) +
					                       uint64_t(attached.mesh->indices.size()) * sizeof(uint32_t) + sizeof(CachedDecodedMesh);
					if (!HasAvailableSystemMemory(bytes)) {
						rawCache.clear();
						rawCacheBytes = 0;
					}
					PreparationMemoryReservation reservation(bytes);
					if (!reservation)
						throw PreparationMemoryDeferred{};
					auto fresh = std::make_shared<CachedDecodedMesh>();
					if (!DecodeRawMeshBuffers(
							attached.mesh->vertices.data(), attached.mesh->vertexCount, attached.mesh->stride,
							attached.mesh->indices.data(), 0, static_cast<uint32_t>(attached.mesh->indices.size()),
							fresh->positions, fresh->indices)) {
						RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectInvalidDecodedMesh);
						continue;
					}
					fresh->bytes = uint64_t(fresh->positions.size()) * sizeof(float3) +
					               uint64_t(fresh->indices.size()) * sizeof(uint32_t);
					decoded = fresh;
					if (rawCacheBytes <= cacheAllowance && fresh->bytes <= cacheAllowance - rawCacheBytes) {
						rawCacheBytes += fresh->bytes;
						rawCache.emplace(sliceKey, decoded);
					}
				}
				if (!decoded) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectInvalidDecodedMesh);
					continue;
				}
				if (!HasAvailableSystemMemory(decoded->bytes + sizeof(Shape))) {
					rawCache.clear();
					rawCacheBytes = 0;
				}
				EmitShape(attached.identity, decoded->positions, decoded->indices, attached.transform, {}, attached.casterSource, attached.primaryReceiver, attached.shadowCaster, attached.source, {}, &attached);
			}
			rawCache.clear();
			a_request.attachedShapes.clear();
			ContinueModels();
		}

		void ContinueModels()
		{
			ZoneScopedN("DX12::Preparation::PlaceModels");
			constexpr size_t kPlacementsPerStep = 32;
			size_t processed = 0;
			while (nextPlacement < request.unattachedPlacements.size() && processed < kPlacementsPerStep) {
				if (Canceled()) {
					Finish();
					return;
				}
				const auto& placement = request.unattachedPlacements[nextPlacement];
				const auto cached = modelCache.find(placement.materials ? IlluminationPlacementKey(*placement.materials) : placement.nifPath);
				if (cached == modelCache.end()) {
					if (!Schedule(TaskLane::SceneModel, [](Work& work) { work.ExtractModel(); }))
						Fail(kFailureModelAcquisitionUnavailable);
					return;
				}
				const auto extraction = cached->second;
				IntegrateModel(placement, extraction);
				++nextPlacement;
				++processed;
			}
			if (nextPlacement == request.unattachedPlacements.size()) {
				Finalize();
				return;
			}
			if (!Schedule(TaskLane::ScenePrepare, [](Work& work) { work.ContinueModels(); }))
				Fail(kFailureModelPlacementUnavailable);
		}

		void ExtractModel()
		{
			const auto& placement = request.unattachedPlacements[nextPlacement];
			std::shared_ptr<const CachedModelExtraction> extraction;
			{
				auto fresh = std::make_shared<CachedModelExtraction>();
				RE::BSModelDB::DBTraits::ArgsType args{};
				args.LODmult = 0;
				args.texLoadLevel = 0;
				args.unk8 = false;
				args.unk9 = false;
				args.unkA = false;
				args.postProcess = false;
				if (retired.size() == retired.capacity())
					retired.reserve(std::max<size_t>(16, retired.capacity() * 2));
				RE::NiPointer<RE::NiNode> modelRoot;
				ZoneScopedN("DX12::Preparation::DemandModel");
				const auto err = RE::BSModelDB::Demand(placement.nifPath.c_str(), modelRoot, args);
				if (modelRoot)
					retired.emplace_back(modelRoot.get());
				if (err != RE::BSResource::ErrorCode::kNone || !modelRoot) {
					uint32_t ignored = 0;
					RecordRejection(fresh->rejections, ignored, kRejectNifUnavailable);
					++fresh->missing;
				} else {
					uint32_t ordinal = 0;
					WalkDemandModelSubtree(modelRoot.get(), AffineTransform{}, ordinal, 0, *fresh, request.illumination, !request.worldspace, placement.materials.get());
					if (fresh->shapes.empty() && fresh->alphaShapes.empty() && !fresh->missing) {
						uint32_t ignored = 0;
						RecordRejection(fresh->rejections, ignored, kRejectNoOpaqueTriangles);
						++fresh->missing;
					}
				}
				extraction = fresh;
				fresh->bytes += 256ull + placement.nifPath.size();
				if (modelCacheBytes <= cacheAllowance && fresh->bytes <= cacheAllowance - modelCacheBytes && HasAvailableSystemMemory(fresh->bytes)) {
					modelCacheBytes += fresh->bytes;
					modelCache.emplace(placement.materials ? IlluminationPlacementKey(*placement.materials) : placement.nifPath, extraction);
				}
			}
			// Destroy local engine references before allowing the continuation to complete and the owning thread to drain retained references.
			if (!Schedule(TaskLane::ScenePrepare, [extraction = std::move(extraction)](Work& work) {
					work.IntegrateModel(work.request.unattachedPlacements[work.nextPlacement], extraction);
					++work.nextPlacement;
					work.ContinueModels();
				}))
				Fail(kFailureModelIntegrationUnavailable);
		}

		void IntegrateModel(const UnattachedModelPlacement& placement, const std::shared_ptr<const CachedModelExtraction>& extraction)
		{
			auto& pub = result.publication;
			for (const auto& [reason, count] : extraction->rejections) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, reason, count);
				pub.unlocalizedRejections += count;
			}
			pub.missingShapes = uint32_t(std::min<size_t>(kMaxMissingShapes, size_t(pub.missingShapes) + extraction->missing));

			for (const auto& alpha : extraction->alphaShapes) {
				const auto rows = TransformToRows3x4(ComposeAffine(placement.transform, alpha.toModel));
				if (!IsInvertibleTransform3x4(rows)) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectInvalidAlphaPlacement);
					continue;
				}
				PreparationMemoryReservation reservation(sizeof(AlphaBakeInput) * 2u + alpha.material.path.size());
				if (!reservation)
					throw PreparationMemoryDeferred{};
				request.alphaShapes.push_back({ MakeShapeIdentity(placement.refFormID, alpha.ordinal), alpha.mesh, rows, alpha.material, alpha.primaryReceiver, alpha.shadowCaster, placement.source.WithSwitchPath(alpha.switchPath), {}, alpha.illumination });
			}
			for (const auto& modelShape : extraction->shapes) {
				const auto worldAffine = ComposeAffine(placement.transform, modelShape.toModel);
				const auto rows = TransformToRows3x4(worldAffine);
				if (!IsInvertibleTransform3x4(rows)) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, kRejectInvalidPlacedBounds);
					continue;
				}
				if (!HasAvailableSystemMemory(modelShape.mesh->bytes + sizeof(Shape))) {
					modelCache.clear();
					modelCacheBytes = 0;
				}
				EmitShape(
					MakeShapeIdentity(placement.refFormID, modelShape.ordinal),
					modelShape.mesh->positions, modelShape.mesh->indices, rows,
					placement.nifPath, {}, modelShape.primaryReceiver, modelShape.shadowCaster, placement.source.WithSwitchPath(modelShape.switchPath), modelShape.illumination);
			}
		}

		void Finalize()
		{
			auto& a_request = request;
			auto& pub = result.publication;
			pub.validated = true;
			if (!a_request.placedMovers.empty())
				pub.placedMovers = std::make_shared<const std::vector<RE::ObjectRefHandle>>(std::move(a_request.placedMovers));
			if (!a_request.worldReadbacks.empty())
				pub.worldReadbacks = std::make_shared<const std::vector<WorldReadbackOwner>>(std::move(a_request.worldReadbacks));
			if (!a_request.alphaShapes.empty())
				pub.alphaInputs = std::make_shared<const std::vector<AlphaBakeInput>>(std::move(a_request.alphaShapes));
			pub.enumerationComplete = a_request.enumerationComplete;
			if (a_request.consolidate)
				pub.wholeCell = CanConsolidateInterior(a_request.consolidate, pub.enumerationComplete, a_request.captureBudgetExceeded);
			pub.failedShapes -= std::min(pub.failedShapes, pub.unlocalizedRejections);
			if (!pub.enumerationComplete || pub.failedShapes || pub.unlocalizedRejections || pub.rejectedLights || pub.eligibleShapes != pub.shapes.size()) {
				result.failure = std::format(
					kFailureRequestSummaryFormat,
					pub.eligibleShapes, pub.shapes.size(), pub.failedShapes, pub.unlocalizedRejections, pub.rejectedLights,
					pub.enumerationComplete ? kEnumerationCompleteYes : kEnumerationCompleteNo);
			}
			if (a_request.consolidate && !pub.wholeCell)
				result.failure.assign(kFailureInteriorIncomplete);
			Finish();
		}
	};

	ReferencePlacement ReadPlacement(const RE::TESObjectREFR& reference, RE::NiAVObject* geometry)
	{
		const auto position = reference.GetPosition();
		const auto angle = reference.GetAngle();
		ReferencePlacement placement{ reference.GetFormID(), { position.x, position.y, position.z, angle.x, angle.y, angle.z, reference.GetScale() } };
		if (geometry) {
			if (auto* root = reference.Get3D())
				placement.switchPath = CaptureSwitchPath(geometry, root, kMaxSceneGraphDepth);
		}
		return placement;
	}

	bool PlacementCurrent(const ReferencePlacement& placement)
	{
		const auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(placement.formID);
		if (!reference || reference->IsDisabled() || reference->IsDeleted() || !placement.MatchesPose(ReadPlacement(*reference)))
			return false;
		if (!placement.switchPath)
			return true;
		// Demand-loaded models have no live root until attachment, so an absent root cannot disprove a selection.
		auto* object = reference->Get3D();
		if (!object)
			return true;
		for (const auto& step : *placement.switchPath) {
			auto* node = object->AsNode();
			if (!node)
				return false;
			const auto& children = node->GetChildren();
			auto* selector = node->AsSwitchNode();
			if (!step.Matches(children.free_idx(), selector ? std::optional{ selector->GetSwitchRuntimeData().index } : std::nullopt))
				return false;
			object = children[step.slot].get();
			if (!object)
				return false;
		}
		return true;
	}

	ScenePrepWorker::ScenePrepWorker()
	{
		auto scheduler = GetTaskScheduler();
		if (!scheduler)
			throw std::runtime_error("Independent DX12 executor unavailable");
		state = std::make_shared<State>(std::move(scheduler));
		state->jobs.reserve(Capacity());
	}

	ScenePrepWorker::~ScenePrepWorker()
	{
		Cancel();
		{
			std::unique_lock lock(state->mutex);
			state->finished.wait(lock, [&] {
				return std::ranges::all_of(state->jobs, [](const auto& work) { return work->done; });
			});
		}
		DrainRetiredObjects();
		state->scheduler->EngineRequests().CancelOwner(state->engineOwner);
	}

	unsigned ScenePrepWorker::Capacity() const
	{
		return static_cast<unsigned>(std::min<size_t>(state->scheduler->Capacity(), kGridCapacity + kPredictiveCapacity));
	}

	bool ScenePrepWorker::Failed() const
	{
		return !state->scheduler->Snapshot().accepting;
	}

	bool ScenePrepWorker::CanAccept() const
	{
		{
			std::scoped_lock lock(state->mutex);
			if (!PreparationWorkerAcceptsRequest(Capacity(), state->jobs.size()))
				return false;
		}
		return AvailablePreparationMemory() > 0;
	}

	bool ScenePrepWorker::Enqueue(ScenePrepRequest a_request)
	{
		std::scoped_lock lock(state->mutex);
		if (!PreparationWorkerAcceptsRequest(Capacity(), state->jobs.size()))
			return false;
		auto work = std::make_shared<Work>(state, std::move(a_request));
		state->jobs.push_back(work);
		if (work->Schedule(TaskLane::ScenePrepare, [](Work& job) { job.Start(); }))
			return true;
		state->jobs.pop_back();
		return false;
	}

	std::optional<ScenePrepResult> ScenePrepWorker::Take()
	{
		if (!state->publicationPending.load(std::memory_order_acquire))
			return {};
		std::vector<RE::NiPointer<RE::NiObject>> release;
		std::optional<ScenePrepResult> result;
		{
			std::scoped_lock lock(state->mutex);
			const auto found = std::ranges::find_if(state->jobs, [](const auto& work) { return work->done && !work->Canceled(); });
			if (found == state->jobs.end()) {
				state->ClearPublication();
				return {};
			}
			release.swap((*found)->retired);
			result = std::move((*found)->result);
			state->jobs.erase(found);
		}
		return result;
	}

	void ScenePrepWorker::Cancel()
	{
		std::scoped_lock lock(state->mutex);
		state->generation.fetch_add(1, std::memory_order_acq_rel);
		state->RequestRetirement();
	}

	void ScenePrepWorker::Cancel(SubcellKey key)
	{
		std::scoped_lock lock(state->mutex);
		for (const auto& work : state->jobs)
			if (work->request.key == key)
				work->canceled.store(true, std::memory_order_release);
		state->RequestRetirement();
	}

	void ScenePrepWorker::DrainRetiredObjects()
	{
		if (!state->TakeRetirement())
			return;
		ZoneScopedN("DX12::Preparation::EngineRetirement");
		for (;;) {
			std::vector<RE::NiPointer<RE::NiObject>> release;
			{
				std::scoped_lock lock(state->mutex);
				const auto found = std::ranges::find_if(state->jobs, [](const auto& work) {
					return work->done && (work->Canceled() || !work->retired.empty());
				});
				if (found == state->jobs.end())
					return;
				release.swap((*found)->retired);
				if ((*found)->Canceled())
					state->jobs.erase(found);
			}
		}
	}
}
