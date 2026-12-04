#include "ScenePrepWorker.h"
#include "NativeShadowMaterialCapture.h"
#include "DX12TaskScheduler.h"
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
#include "TilePreparationPolicy.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <condition_variable>
#include <stdexcept>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace DX12
{
	namespace
	{
		constexpr size_t kMaxCandidateRefs = 150'000;
		constexpr size_t kMaxTileShapes = 384;
		constexpr size_t kMaxNifSources = 4096;
		constexpr size_t kMaxMissingShapes = 4096;
		constexpr size_t kMaxRejectionReasons = 12;
		constexpr uint64_t kMaxTileGeometryBytes = 48ull * 1024 * 1024;
		constexpr uint64_t kMaxDecodedCacheBytes = 48ull * 1024 * 1024;
		constexpr uint64_t kMaxCapturedMeshBytes = 96ull * 1024 * 1024;
		constexpr size_t kMaxCapturedShapes = 8192;
		constexpr uint32_t kInteriorReuseLifetimeMs = 2000;
		constexpr uint32_t kMaxSceneGraphDepth = 32;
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
				if (existing == "other") {
					total += a_count;
					return;
				}
			}
			if (a_reasons.size() < kMaxRejectionReasons)
				a_reasons.emplace_back("other", a_count);
		}

		void AddMissingShapeEntry(
			std::vector<MissingNifShapeDescriptor>& a_missing,
			std::string_view a_plugin, uint32_t a_localID,
			std::string_view a_nifPath, int32_t a_blockIndex, std::string_view a_reason)
		{
			if (a_nifPath.empty() || a_nifPath.size() > 260)
				return;
			if (a_missing.size() >= kMaxMissingShapes)
				return;
			MissingNifShapeDescriptor entry;
			entry.referencePlugin = std::string(a_plugin.substr(0, 128));
			entry.referenceLocal = a_localID;
			entry.nifPath = std::string(a_nifPath);
			entry.blockIndex = a_blockIndex;
			entry.reason = std::string(a_reason.substr(0, 80));
			a_missing.push_back(std::move(entry));
		}

		void AddMissingShape(
			ScenePrepRequest& a_request, std::string_view a_plugin, uint32_t a_localID,
			std::string_view a_nifPath, int32_t a_blockIndex, std::string_view a_reason)
		{
			AddMissingShapeEntry(
				a_request.missingShapes,
				a_plugin, a_localID, a_nifPath, a_blockIndex, a_reason);
		}

		void AddNifSource(
			ScenePrepRequest& a_request, std::string_view a_plugin, uint32_t a_localID,
			std::string_view a_nifPath)
		{
			if (a_nifPath.empty() || a_nifPath.size() > 260 || a_plugin.empty())
				return;
			if (a_request.nifSources.size() >= kMaxNifSources)
				return;
			NifSourceDescriptor entry;
			entry.referencePlugin = std::string(a_plugin.substr(0, 128));
			entry.referenceLocal = a_localID;
			entry.nifPath = std::string(a_nifPath);
			a_request.nifSources.push_back(std::move(entry));
		}

		bool IsSupportedRigidGeometryType(RE::BSGeometry::Type a_type) noexcept
		{
			switch (a_type) {
			case RE::BSGeometry::Type::kTriShape:
			case RE::BSGeometry::Type::kMeshLODTriShape:
			case RE::BSGeometry::Type::kLODMultiIndexTriShape:
			case RE::BSGeometry::Type::kMultiIndexTriShape:
			case RE::BSGeometry::Type::kSubIndexTriShape:
			case RE::BSGeometry::Type::kSubIndexLandTriShape:
				return true;
			default:
				return false;
			}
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
			DX12Native::ReceiverGeometry::MaterialSource material;
		};

		enum class GeometryInspectResult : uint8_t
		{
			Accepted,
			SkippedNonShadow,
			Rejected
		};

		GeometryInspectResult InspectGeometry(
			RE::BSGeometry& a_geom, ExtractedShapeDesc& a_out, std::string_view& a_outReason)
		{
			auto* tri = a_geom.AsTriShape();
			if (a_geom.AsDynamicTriShape()) {
				a_outReason = "dynamic triangle shape";
				return GeometryInspectResult::Rejected;
			}
			if (!tri || !IsSupportedRigidGeometryType(a_geom.GetType().get())) {
				a_outReason = "unsupported geometry type";
				return GeometryInspectResult::Rejected;
			}
			const auto& runtime = a_geom.GetGeometryRuntimeData();
			if (runtime.skinInstance) {
				a_outReason = "skinned geometry";
				return GeometryInspectResult::Rejected;
			}
			const auto* property = runtime.shaderProperty.get();
			if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() ||
				property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kRefraction,
					RE::BSShaderProperty::EShaderPropertyFlag::kTempRefraction)) {
				return GeometryInspectResult::SkippedNonShadow;
			}
			const auto* rendererData = runtime.rendererData;
			if (!rendererData || !rendererData->rawVertexData || !rendererData->rawIndexData) {
				a_outReason = "missing CPU mesh buffers";
				return GeometryInspectResult::Rejected;
			}
			auto desc = runtime.vertexDesc;
			const uint32_t stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
				!counts.vertexCount || !counts.triangleCount) {
				a_outReason = "invalid vertex descriptor or counts";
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
					a_outReason = "invalid LOD index slice";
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
			auto material = DX12Native::ReceiverGeometry::CaptureMaterial(a_geom, desc);
			if (!material) {
				a_outReason = "unsupported native receiver material";
				return GeometryInspectResult::Rejected;
			}
			a_out.material = std::move(*material);
			return GeometryInspectResult::Accepted;
		}

		struct CaptureCache
		{
			using Key = std::tuple<uintptr_t, uint32_t, uint32_t, uint32_t, uint32_t>;
			std::map<Key, std::shared_ptr<const CapturedMeshSlice>> meshes;
			uint64_t bytes = 0;
		};

		void CaptureAttachedSubtree(
			RE::NiAVObject* a_obj, uint32_t a_ownerFormID, std::string_view a_plugin, uint32_t a_localID,
			std::string_view a_nifPath, uint32_t& a_shapeOrdinal, uint32_t a_depth, ScenePrepRequest& a_request, CaptureCache& a_cache)
		{
			if (!a_obj || a_depth > kMaxSceneGraphDepth || a_obj->GetAppCulled())
				return;
			if (a_obj->GetControllers() != nullptr) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, "controlled scene subtree");
				AddMissingShape(a_request, a_plugin, a_localID, a_nifPath, -1, "controlled scene subtree");
				return;
			}
			if (auto* node = a_obj->AsNode()) {
				for (const auto& child : node->GetChildren())
					CaptureAttachedSubtree(child.get(), a_ownerFormID, a_plugin, a_localID, a_nifPath, a_shapeOrdinal, a_depth + 1, a_request, a_cache);
				return;
			}
			auto* geom = a_obj->AsGeometry();
			if (!geom)
				return;

			const uint32_t ordinal = a_shapeOrdinal++;
			ExtractedShapeDesc extracted{};
			std::string_view rejectReason;
			const auto status = InspectGeometry(*geom, extracted, rejectReason);
			if (status == GeometryInspectResult::SkippedNonShadow)
				return;
			if (status == GeometryInspectResult::Rejected) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, rejectReason);
				AddMissingShape(a_request, a_plugin, a_localID, a_nifPath, int32_t(ordinal), rejectReason);
				return;
			}
			const auto rows = TransformToRows3x4(FromNiTransform(geom->world));
			if (!IsInvertibleTransform3x4(rows)) {
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, "invalid NIF transform");
				AddMissingShape(a_request, a_plugin, a_localID, a_nifPath, int32_t(ordinal), "invalid NIF transform");
				return;
			}
			if (a_request.attachedShapes.size() >= kMaxCapturedShapes ||
				extracted.vertexCount > 65535u || extracted.indexCount > 65535u * 3u) {
				a_request.captureBudgetExceeded = true;
				RecordRejection(a_request.rejectionReasons, a_request.failedShapes, "capture shape limit");
				AddMissingShape(a_request, a_plugin, a_localID, a_nifPath, int32_t(ordinal), "capture shape limit");
				return;
			}
			const CaptureCache::Key key{ reinterpret_cast<uintptr_t>(extracted.rendererData),
				extracted.vertexCount, extracted.stride, extracted.firstIndex, extracted.indexCount };
			std::shared_ptr<const CapturedMeshSlice> mesh;
			if (const auto found = a_cache.meshes.find(key); found != a_cache.meshes.end()) {
				mesh = found->second;
			} else {
				const auto vertexBytes = uint64_t(extracted.vertexCount) * extracted.stride;
				const auto bytes = vertexBytes + uint64_t(extracted.indexCount) * sizeof(uint16_t);
				if (bytes > kMaxCapturedMeshBytes - a_cache.bytes) {
					a_request.captureBudgetExceeded = true;
					RecordRejection(a_request.rejectionReasons, a_request.failedShapes, "capture byte budget");
					AddMissingShape(a_request, a_plugin, a_localID, a_nifPath, int32_t(ordinal), "capture byte budget");
					return;
				}
				auto owned = std::make_shared<CapturedMeshSlice>();
				owned->vertexCount = extracted.vertexCount;
				owned->stride = extracted.stride;
				owned->vertices.assign(extracted.rawVertices, extracted.rawVertices + size_t(vertexBytes));
				const auto* first = extracted.rawIndices + extracted.firstIndex;
				owned->indices.assign(first, first + extracted.indexCount);
				mesh = std::move(owned);
				a_cache.bytes += bytes;
				a_cache.meshes.emplace(key, mesh);
			}
			// Only owned bytes cross the worker boundary.
			a_request.attachedShapes.push_back({ MakeShapeIdentity(a_ownerFormID, ordinal), std::move(mesh), rows,
				{ reinterpret_cast<uintptr_t>(geom), reinterpret_cast<uintptr_t>(extracted.rawVertices),
					reinterpret_cast<uintptr_t>(extracted.rawIndices), extracted.vertexCount, extracted.indexCount,
					extracted.stride, extracted.firstIndex }, std::move(extracted.material) });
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
			std::shared_ptr<const DX12Native::ReceiverGeometry::Surface> receiver;
		};

		struct CachedModelExtraction
		{
			std::vector<ExtractedModelShape> shapes;
			std::vector<std::tuple<int32_t, std::string>> missing;
			std::vector<std::pair<std::string, uint32_t>> rejections;
			uint64_t bytes = 0;
		};

		void WalkDemandModelSubtree(
			RE::NiAVObject* a_obj, const AffineTransform& a_parentTransform, uint32_t& a_shapeOrdinal,
			uint32_t a_depth, CachedModelExtraction& a_out)
		{
			if (!a_obj || a_depth > kMaxSceneGraphDepth || a_obj->GetAppCulled())
				return;
			if (a_obj->GetControllers() != nullptr) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, "controlled scene subtree");
				a_out.missing.emplace_back(-1, "controlled scene subtree");
				return;
			}
			const auto currentTransform = ComposeAffine(a_parentTransform, FromNiTransform(a_obj->local));
			if (auto* node = a_obj->AsNode()) {
				for (const auto& child : node->GetChildren())
					WalkDemandModelSubtree(child.get(), currentTransform, a_shapeOrdinal, a_depth + 1, a_out);
				return;
			}
			auto* geom = a_obj->AsGeometry();
			if (!geom)
				return;

			const uint32_t ordinal = a_shapeOrdinal++;
			ExtractedShapeDesc extracted{};
			std::string_view rejectReason;
			const auto status = InspectGeometry(*geom, extracted, rejectReason);
			if (status == GeometryInspectResult::SkippedNonShadow)
				return;
			if (status == GeometryInspectResult::Rejected) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, rejectReason);
				a_out.missing.emplace_back(int32_t(ordinal), std::string(rejectReason));
				return;
			}
			const auto rows = TransformToRows3x4(currentTransform);
			if (!IsInvertibleTransform3x4(rows)) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, "invalid NIF transform");
				a_out.missing.emplace_back(int32_t(ordinal), "invalid NIF transform");
				return;
			}
			auto mesh = std::make_shared<CachedDecodedMesh>();
			if (!DecodeRawMeshBuffers(extracted.rawVertices, extracted.vertexCount, extracted.stride,
					extracted.rawIndices, extracted.firstIndex, extracted.indexCount,
					mesh->positions, mesh->indices)) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, "invalid decoded mesh data");
				a_out.missing.emplace_back(int32_t(ordinal), "invalid decoded mesh data");
				return;
			}
			mesh->bytes = uint64_t(mesh->positions.size()) * sizeof(float3) +
			              uint64_t(mesh->indices.size()) * sizeof(uint32_t);
			auto receiver = DX12Native::ReceiverGeometry::ResolveSurface(extracted.material, extracted.rawVertices, extracted.vertexCount, extracted.stride);
			if (!receiver) {
				uint32_t ignored = 0;
				RecordRejection(a_out.rejections, ignored, "native opacity unavailable");
				a_out.missing.emplace_back(int32_t(ordinal), "native opacity unavailable");
				return;
			}
			a_out.bytes += 128ull + mesh->bytes + receiver->ByteSize();
			a_out.shapes.push_back({ ordinal, std::move(mesh), currentTransform, std::move(receiver) });
		}
	}

	std::optional<ScenePrepRequest> CaptureScenePrepRequest(
		SubcellKey a_key, uint32_t a_size, const RE::TESObjectCELL* a_cell,
		const RE::TESWorldSpace* a_world, bool a_predictive, bool a_corner, bool a_consolidate, bool a_loading)
	{
		if (!a_key.scope || !std::ranges::contains(kSubcellSizes, a_size) || !a_cell)
			return std::nullopt;
		if (!a_world && (!a_cell->IsInteriorCell() || a_cell->GetFormID() != a_key.scope))
			return std::nullopt;
		if (a_world && (!globals::game::tes || a_world->GetFormID() != a_key.scope))
			return std::nullopt;

		ZoneScopedN("DX12::Preparation::Capture");
		const auto captureStarted = Util::GetQpcTicks();
		ScenePrepRequest request;
		CaptureCache captureCache;
		request.key = a_key;
		request.size = a_size;
		request.worldspace = a_world != nullptr;
		request.predictive = a_predictive;
		request.corner = a_corner;
		request.consolidate = a_consolidate && !a_world;
		request.loading = a_loading;

		ankerl::unordered_dense::set<uint32_t> visitedRefs;
		size_t candidateCount = 0;

		const auto visitRef = [&](RE::TESObjectREFR* a_ref) -> RE::BSContainer::ForEachResult {
			if (!a_ref || a_ref->IsDeleted() || a_ref->IsDisabled() || a_ref->IsDynamicForm())
				return RE::BSContainer::ForEachResult::kContinue;
			const uint32_t refID = a_ref->GetFormID();
			if (!refID || !visitedRefs.insert(refID).second)
				return RE::BSContainer::ForEachResult::kContinue;

			const auto pos = a_ref->GetPosition();
			if (request.worldspace && !InCandidateHaloXY(pos.x, pos.y, a_key.x, a_key.y, a_size))
				return RE::BSContainer::ForEachResult::kContinue;

			if (++candidateCount > kMaxCandidateRefs) {
				request.candidateOverflow = true;
				return RE::BSContainer::ForEachResult::kStop;
			}

			const auto* base = a_ref->GetBaseObject();
			if (!base) {
				RecordRejection(request.rejectionReasons, request.failedShapes, "unresolved base record");
				++request.unlocalizedRejections;
				request.spatialBoundsKnown = false;
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) {
				RecordRejection(request.rejectionReasons, request.failedShapes, "invalid placement");
				++request.unlocalizedRejections;
				request.spatialBoundsKnown = false;
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (const auto* light = base->As<RE::TESObjectLIGH>()) {
				if (request.consolidate)
					request.spatialBounds.Include(pos.x, pos.y);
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
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}

			const auto* refFile = a_ref->GetFile(0);
			const std::string_view plugin = refFile ? refFile->GetFilename() : std::string_view{};
			const uint32_t localID = a_ref->GetLocalFormID();
			const auto* modeled = base->As<RE::TESModel>();
			const bool hasModelPath = modeled && modeled->GetModel() && modeled->GetModel()[0] != '\0';
			const auto nifPath = hasModelPath ? NormalizeNifPath(modeled->GetModel()) : std::nullopt;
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
			const bool supportedStatic = base->Is(
				RE::FormType::Static, RE::FormType::StaticCollection,
				RE::FormType::Furniture, RE::FormType::MovableStatic);
			if (request.consolidate && (supportedStatic || hasModelPath)) {
				if (knownBounds) {
					request.spatialBounds.Include(bounds.minX, bounds.minY);
					request.spatialBounds.Include(bounds.maxX, bounds.maxY);
				} else {
					request.spatialBoundsKnown = false;
				}
			}
			if (!supportedStatic) {
				if (hasModelPath && (request.consolidate || (knownBounds ? bounds.MayOverlap(a_key.x, a_key.y, a_size) :
																		   !request.worldspace || InsideSubcellXY(pos.x, pos.y, a_key.x, a_key.y, a_size)))) {
					RecordRejection(request.rejectionReasons, request.failedShapes, "unsupported modeled record");
					AddNifSource(request, plugin, localID, nifView);
					AddMissingShape(request, plugin, localID, nifView, -1, "unsupported modeled record");
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (!nifView.empty())
				AddNifSource(request, plugin, localID, nifView);

			if (root) {
				if (!request.consolidate && knownBounds && !bounds.MayOverlap(a_key.x, a_key.y, a_size))
					return RE::BSContainer::ForEachResult::kContinue;
				uint32_t ordinal = 0;
				CaptureAttachedSubtree(root, refID, plugin, localID, nifView, ordinal, 0, request, captureCache);
				return RE::BSContainer::ForEachResult::kContinue;
			}

			if (base->Is(RE::FormType::MovableStatic) || a_ref->HasVMAD()) {
				RecordRejection(request.rejectionReasons, request.failedShapes, "runtime-dependent placement");
				AddMissingShape(request, plugin, localID, nifView, -1, "runtime-dependent placement");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (!nifPath) {
				RecordRejection(request.rejectionReasons, request.failedShapes, "missing mesh path");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto placement = PlacementFromEulerXYZ(
				float3{ pos.x, pos.y, pos.z },
				float3{ a_ref->GetAngleX(), a_ref->GetAngleY(), a_ref->GetAngleZ() },
				a_ref->GetScale());
			if (!placement) {
				RecordRejection(request.rejectionReasons, request.failedShapes, "invalid placement");
				AddMissingShape(request, plugin, localID, nifView, -1, "invalid placement");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			request.unattachedPlacements.push_back({ refID,
				localID,
				std::string(plugin),
				*nifPath,
				*placement });
			return RE::BSContainer::ForEachResult::kContinue;
		};

		if (!request.worldspace) {
			request.enumerationComplete = a_cell->IsAttached();
			a_cell->ForEachReference(visitRef);
		} else {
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

			if (const auto* gridCells = globals::game::tes->gridCells) {
				for (uint32_t gx = 0; gx < gridCells->length && !request.candidateOverflow; ++gx) {
					for (uint32_t gy = 0; gy < gridCells->length && !request.candidateOverflow; ++gy) {
						auto* extCell = gridCells->GetCell(gx, gy);
						if (!extCell || !extCell->IsAttached() || !extCell->IsExteriorCell())
							continue;
						const auto* coords = extCell->GetCoordinates();
						if (!coords)
							continue;
						const int32_t cx = coords->cellX;
						const int32_t cy = coords->cellY;
						const bool inCore = cx >= coreWindow.minCellX && cx <= coreWindow.maxCellX &&
						                    cy >= coreWindow.minCellY && cy <= coreWindow.maxCellY;
						if (inCore && !coreAttached.empty()) {
							const size_t idx = size_t(cx - coreWindow.minCellX) * size_t(coreHeight) +
							                   size_t(cy - coreWindow.minCellY);
							coreAttached[idx] = true;
						}
						if (cx < haloWindow.minCellX || cx > haloWindow.maxCellX ||
							cy < haloWindow.minCellY || cy > haloWindow.maxCellY)
							continue;

						extCell->ForEachReference(visitRef);

						if (inCore && !request.candidateOverflow) {
							if (const auto* land = extCell->GetRuntimeData().cellLand; land && land->loadedData) {
								const uint32_t landOwner = land->GetFormID() ? land->GetFormID() : extCell->GetFormID();
								uint32_t landOrdinal = kTerrainOrdinalBase;
								for (uint32_t q = 0; q < 4; ++q) {
									if (auto* meshNode = land->loadedData->mesh[q])
										CaptureAttachedSubtree(meshNode, landOwner, {}, 0, {}, landOrdinal, 0, request, captureCache);
									else if (auto* geom = land->loadedData->geom[q].get())
										CaptureAttachedSubtree(geom, landOwner, {}, 0, {}, landOrdinal, 0, request, captureCache);
								}
							}
						}
					}
				}
			}

			request.hasUnattachedCells = coreAttached.empty() || !std::ranges::all_of(coreAttached, std::identity{});
			if (!request.candidateOverflow && a_world->persistentCell)
				a_world->persistentCell->ForEachReference(visitRef);
		}

		if (request.lightCapacityExceeded && request.rejectionReasons.size() < kMaxRejectionReasons)
			request.rejectionReasons.emplace_back("tile light capacity", 1u);

		request.captureMs = Util::QpcElapsedUs(captureStarted, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
		return request;
	}

	struct ScenePrepWorker::State
	{
		explicit State(std::shared_ptr<TaskScheduler> executor) : scheduler(std::move(executor)) {}
		std::shared_ptr<TaskScheduler> scheduler;
		mutable std::mutex mutex;
		std::condition_variable finished;
		std::vector<std::shared_ptr<Work>> jobs;
		std::atomic<uint64_t> generation{ 1 };
	};

	// Frozen input, parallel immutable decoding, single-owner reductions.
	// Engine model acquisition is admitted through the serial SceneModel lane.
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
		std::atomic<bool> decodeFailed{ false };

		std::unordered_set<uint64_t> emittedIdentities;
		double lowX = std::numeric_limits<double>::infinity(), lowY = lowX;
		double highX = -lowX, highY = -lowY;
		bool budgetExceeded = false;
		std::vector<InteriorPreparationBatch::BoundedShape> batchShapes;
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

		// Terminal continuation only; no concurrent decode writes remain.
		void Finish() noexcept
		{
			result.consolidationAttempt = request.consolidate;
			result.reusedInterior = bool(request.interiorBatch);
			result.predictive = request.predictive;
			result.corner = request.corner;
			result.captureMs = request.captureMs;
			result.preparationMs = Util::QpcElapsedUs(started, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
			// Dispose of temporary CPU allocations on a worker; only the
			// completed publication and retained engine objects reach the owner.
			request.attachedShapes.clear();
			request.unattachedPlacements.clear();
			request.interiorBatch.reset();
			decodeInputs.clear();
			modelCache.clear();
			batchShapes.clear();
			emittedIdentities.clear();
			if (Canceled())
				owner->scheduler->RecordCancellation(TaskLane::ScenePrepare);
			{
				std::scoped_lock lock(owner->mutex);
				done = true;
			}
			owner->finished.notify_all();
		}

		void Fail(std::string_view reason) noexcept
		{
			try {
				result = {};
				result.publication.key = request.key;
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
					} catch (const std::exception& error) {
						self->Fail(error.what());
					} catch (...) {
						self->Fail("Unknown scene preparation failure");
					}
				});
			} catch (...) {
				return false;
			}
		}

		void Include(double x, double y)
		{
			lowX = std::min(lowX, x);
			lowY = std::min(lowY, y);
			highX = std::max(highX, x);
			highY = std::max(highY, y);
		}

		void EmitShape(
								   uint64_t a_identity, const std::vector<float3>& a_positions,
								   const std::vector<uint32_t>& a_indices, const std::array<float, 12>& a_transform,
								   std::string_view a_plugin, uint32_t a_localID, std::string_view a_nifPath,
								   int32_t a_blockIndex, CasterSource a_source = {}, std::shared_ptr<const DX12Native::ReceiverGeometry::Surface> a_receiver = {})
		{
			const auto& a_request = request;
			auto& pub = result.publication;
			const auto overlaps = OverlapsSubcellXY(a_positions, a_transform, a_request.key.x, a_request.key.y, a_request.size);
			if (!overlaps) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, "invalid placed bounds");
				AddMissingShapeEntry(
					pub.missingShapes,
					a_plugin, a_localID, a_nifPath, a_blockIndex, "invalid placed bounds");
				return;
			}
			if (!*overlaps && !a_request.consolidate)
				return;
			PreparationBounds shapeBounds;
			if (a_request.consolidate) {
				for (const auto& p : a_positions)
					shapeBounds.Include(double(a_transform[0]) * p.x + double(a_transform[1]) * p.y + double(a_transform[2]) * p.z + a_transform[3],
						double(a_transform[4]) * p.x + double(a_transform[5]) * p.y + double(a_transform[6]) * p.z + a_transform[7]);
				Include(shapeBounds.minX, shapeBounds.minY);
				Include(shapeBounds.maxX, shapeBounds.maxY);
			}

			++pub.eligibleShapes;
			const uint64_t bytes = uint64_t(a_positions.size()) * sizeof(float3) +
			                       uint64_t(a_indices.size()) * sizeof(uint32_t) + (a_receiver ? a_receiver->ByteSize() : 0);
			if (pub.shapes.size() >= kMaxTileShapes || bytes > kMaxTileGeometryBytes - pub.geometryBytes) {
				budgetExceeded = true;
				RecordRejection(pub.rejectionReasons, pub.failedShapes, "tile shape or byte budget exceeded");
				return;
			}
			if (!a_identity || !emittedIdentities.insert(a_identity).second) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, "duplicate shape identity");
				return;
			}

			auto shape = std::make_shared<Shape>();
			shape->identity = a_identity;
			shape->casterSource = a_source;
			shape->positions = a_positions;
			shape->indices = a_indices;
			shape->transform = a_transform;
			shape->receiver = std::move(a_receiver);
			pub.geometryBytes += bytes;
			if (a_request.consolidate)
				batchShapes.push_back({ shape, shapeBounds, bytes });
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
			pub.nifSources = std::move(a_request.nifSources);
			pub.missingShapes = std::move(a_request.missingShapes);
			pub.rejectionReasons = std::move(a_request.rejectionReasons);
			pub.failedShapes = a_request.failedShapes;
			pub.unlocalizedRejections = a_request.unlocalizedRejections;
			pub.rejectedLights = a_request.rejectedLights;
			pub.hasUnattachedCells = a_request.hasUnattachedCells;

			if (a_request.interiorBatch) {
				const auto& batch = *a_request.interiorBatch;
				if (batch.center.scope != a_request.key.scope || batch.size != a_request.size || batch.loading != a_request.loading ||
					a_request.worldspace || Canceled()) {
					Finish();
					return;
				}
				for (const auto& item : batch.shapes) {
					if (Canceled()) {
						Finish();
						return;
					}
					if (!item.bounds.MayOverlap(pub.key.x, pub.key.y, a_request.size))
						continue;
					pub.shapes.push_back(item.shape);
					pub.geometryBytes += item.bytes;
				}
				for (const auto& light : batch.lights)
					if (InsideSubcellXY(light.position.x, light.position.y, pub.key.x, pub.key.y, a_request.size))
						pub.lights.push_back(light);
				pub.eligibleShapes = static_cast<uint32_t>(pub.shapes.size());
				pub.unlocalizedRejections = batch.scopeRejections;
				pub.rejectionReasons = batch.rejectionReasons;
				pub.enumerationComplete = true;
				pub.validated = true;
				result.failure = std::format("Reused interior: {} extracted; {} scope-level rejection events (not tile-local)",
					pub.shapes.size(), pub.unlocalizedRejections);
				Finish();
				return;
			}

			if (a_request.candidateOverflow) {
				result.failure = "Candidate reference limit exceeded";
				Finish();
				return;
			}
			if (a_request.consolidate)
				for (const auto& light : pub.lights)
					Include(light.position.x, light.position.y);

			// Predecode unique immutable meshes in independent batches. Keep the
			// original decoded-cache byte ceiling and deterministic emission order.
			std::unordered_set<const CapturedMeshSlice*> seen;
			uint64_t reserved = 0;
			for (const auto& attached : request.attachedShapes) {
				if (!attached.mesh || !seen.insert(attached.mesh.get()).second)
					continue;
				const auto& mesh = *attached.mesh;
				const uint64_t bytes = uint64_t(mesh.vertexCount) * sizeof(float3) + uint64_t(mesh.indices.size()) * sizeof(uint32_t);
				if (bytes > kMaxDecodedCacheBytes - reserved)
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
			// Sentinel prevents the last worker publishing before all batches
			// have been submitted. No pool worker waits for its children.
			decodeRemaining.store(batches + 1, std::memory_order_relaxed);
			for (size_t batch = 0; batch < batches; ++batch) {
				const size_t first = decodeInputs.size() * batch / batches;
				const size_t last = decodeInputs.size() * (batch + 1) / batches;
				bool queued = false;
				try {
					queued = owner->scheduler->TrySubmit(TaskLane::SceneDecode, [self, first, last] { self->DecodeBatch(first, last); });
				} catch (...) {}
				// Backpressure never returns decoding to an engine thread.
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
					auto fresh = std::make_shared<CachedDecodedMesh>();
					if (!DecodeRawMeshBuffers(mesh.vertices.data(), mesh.vertexCount, mesh.stride,
							mesh.indices.data(), 0, static_cast<uint32_t>(mesh.indices.size()), fresh->positions, fresh->indices))
						continue;
					fresh->bytes = uint64_t(fresh->positions.size()) * sizeof(float3) + uint64_t(fresh->indices.size()) * sizeof(uint32_t);
					input.decoded = std::move(fresh);
				}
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
			if (decodeFailed.load(std::memory_order_relaxed)) {
				Fail("Scene mesh decode batch failed");
				return;
			}
			if (!Schedule(TaskLane::ScenePrepare, [](Work& work) { work.PrepareAttached(); }))
				Fail("Scene preparation continuation unavailable");
		}

		void PrepareAttached()
		{
			ZoneScopedN("DX12::Preparation::PrepareAttached");
			auto& a_request = request;
			auto& pub = result.publication;
			std::unordered_map<const CapturedMeshSlice*, std::shared_ptr<const CachedDecodedMesh>> rawCache;
			uint64_t rawCacheBytes = 0;
			for (auto& input : decodeInputs) {
				if (input.decoded)
					rawCacheBytes += input.decoded->bytes;
				rawCache.emplace(input.mesh.get(), std::move(input.decoded));
			}
			decodeInputs.clear();

			for (const auto& attached : a_request.attachedShapes) {
				if (Canceled()) {
					result.failure = "Preparation canceled by scene change";
					Finish();
					return;
				}
				if (!attached.mesh) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, "missing captured mesh");
					continue;
				}
				const auto* sliceKey = attached.mesh.get();
				std::shared_ptr<const CachedDecodedMesh> decoded;
				if (const auto it = rawCache.find(sliceKey); it != rawCache.end()) {
					decoded = it->second;
				} else {
					auto fresh = std::make_shared<CachedDecodedMesh>();
					if (!DecodeRawMeshBuffers(
							attached.mesh->vertices.data(), attached.mesh->vertexCount, attached.mesh->stride,
							attached.mesh->indices.data(), 0, static_cast<uint32_t>(attached.mesh->indices.size()),
							fresh->positions, fresh->indices)) {
						RecordRejection(pub.rejectionReasons, pub.failedShapes, "invalid decoded mesh data");
						continue;
					}
					fresh->bytes = uint64_t(fresh->positions.size()) * sizeof(float3) +
					               uint64_t(fresh->indices.size()) * sizeof(uint32_t);
					decoded = fresh;
					if (fresh->bytes <= kMaxDecodedCacheBytes - rawCacheBytes) {
						rawCacheBytes += fresh->bytes;
						rawCache.emplace(sliceKey, decoded);
					}
				}
				if (!decoded) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, "invalid decoded mesh data");
					continue;
				}
				auto receiver = DX12Native::ReceiverGeometry::ResolveSurface(attached.material, attached.mesh->vertices.data(),
					attached.mesh->vertexCount, attached.mesh->stride);
				if (!receiver) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, "native opacity unavailable");
					continue;
				}
				EmitShape(attached.identity, decoded->positions, decoded->indices, attached.transform, {}, 0, {}, -1, attached.casterSource, std::move(receiver));
			}
			rawCache.clear();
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
				const auto cached = modelCache.find(placement.nifPath);
				if (cached == modelCache.end()) {
					if (!Schedule(TaskLane::SceneModel, [](Work& work) { work.ExtractModel(); }))
						Fail("Scene model acquisition continuation unavailable");
					return;
				}
				IntegrateModel(placement, cached->second);
				++nextPlacement;
				++processed;
			}
			if (nextPlacement == request.unattachedPlacements.size()) {
				Finalize();
				return;
			}
			if (!Schedule(TaskLane::ScenePrepare, [](Work& work) { work.ContinueModels(); }))
				Fail("Scene model placement continuation unavailable");
		}

		void ExtractModel()
		{
			// Only this lane touches the model database or retained scene graph.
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
				// Reserve before obtaining the retained engine object.
				if (retired.size() == retired.capacity())
					retired.reserve(std::max<size_t>(16, retired.capacity() * 2));
				RE::NiPointer<RE::NiNode> modelRoot;
				ZoneScopedN("DX12::Preparation::DemandModel");
				const auto err = RE::BSModelDB::Demand(placement.nifPath.c_str(), modelRoot, args);
				if (modelRoot)
					retired.emplace_back(modelRoot.get());
				if (err != RE::BSResource::ErrorCode::kNone || !modelRoot) {
					uint32_t ignored = 0;
					RecordRejection(fresh->rejections, ignored, "NIF unavailable or unsupported");
					fresh->missing.emplace_back(-1, "NIF unavailable or unsupported");
				} else {
					uint32_t ordinal = 0;
					WalkDemandModelSubtree(modelRoot.get(), AffineTransform{}, ordinal, 0, *fresh);
					if (fresh->shapes.empty() && fresh->missing.empty()) {
						uint32_t ignored = 0;
						RecordRejection(fresh->rejections, ignored, "no supported opaque rigid triangles");
						fresh->missing.emplace_back(-1, "no supported opaque rigid triangles");
					}
				}
				extraction = fresh;
				fresh->bytes += 256ull + placement.nifPath.size() + fresh->missing.size() * 96ull;
				if (fresh->bytes <= kMaxDecodedCacheBytes - modelCacheBytes) {
					modelCacheBytes += fresh->bytes;
					modelCache.emplace(placement.nifPath, extraction);
				}
			}
			// Destroy local engine references before allowing the continuation
			// to complete and the owning thread to drain retained references.
			if (!Schedule(TaskLane::ScenePrepare, [extraction = std::move(extraction)](Work& work) {
					work.IntegrateModel(work.request.unattachedPlacements[work.nextPlacement], extraction);
					++work.nextPlacement;
					work.ContinueModels();
				}))
				Fail("Scene model integration continuation unavailable");
		}

		void IntegrateModel(const UnattachedModelPlacement& placement, const std::shared_ptr<const CachedModelExtraction>& extraction)
		{
			auto& pub = result.publication;
			for (const auto& [reason, count] : extraction->rejections) {
				RecordRejection(pub.rejectionReasons, pub.failedShapes, reason, count);
				pub.unlocalizedRejections += count;
			}
			for (const auto& [blockIdx, reason] : extraction->missing) {
				if (pub.missingShapes.size() >= kMaxMissingShapes)
					break;
				MissingNifShapeDescriptor entry;
				entry.referencePlugin = placement.refPlugin.substr(0, 128);
				entry.referenceLocal = placement.refLocal;
				entry.nifPath = placement.nifPath;
				entry.blockIndex = blockIdx;
				entry.reason = reason.substr(0, 80);
				pub.missingShapes.push_back(std::move(entry));
			}

			for (const auto& modelShape : extraction->shapes) {
				const auto worldAffine = ComposeAffine(placement.transform, modelShape.toModel);
				const auto rows = TransformToRows3x4(worldAffine);
				if (!IsInvertibleTransform3x4(rows)) {
					RecordRejection(pub.rejectionReasons, pub.failedShapes, "invalid placed bounds");
					continue;
				}
				EmitShape(
					MakeShapeIdentity(placement.refFormID, modelShape.ordinal),
					modelShape.mesh->positions, modelShape.mesh->indices, rows,
					placement.refPlugin, placement.refLocal, placement.nifPath, int32_t(modelShape.ordinal), {}, modelShape.receiver);
			}
		}

		void Finalize()
		{
			auto& a_request = request;
			auto& pub = result.publication;
			pub.validated = true;
			pub.enumerationComplete = a_request.enumerationComplete && !a_request.lightCapacityExceeded && !a_request.candidateOverflow;
			pub.spatialBoundsComplete = pub.enumerationComplete && a_request.spatialBoundsKnown &&
			                            !a_request.captureBudgetExceeded && !budgetExceeded && !pub.rejectedLights;
			if (a_request.consolidate) {
				if (std::isfinite(lowX) && std::isfinite(lowY)) {
					a_request.spatialBounds.Include(lowX, lowY);
					a_request.spatialBounds.Include(highX, highY);
				}
				pub.wholeCell = pub.spatialBoundsComplete && a_request.spatialBounds.FitsNeighborhood(a_request.size, kPredictiveRadius);
			}
			pub.failedShapes -= std::min(pub.failedShapes, pub.unlocalizedRejections);
			if (CanReuseWholeInterior(a_request.consolidate, pub.wholeCell, pub.validated, pub.enumerationComplete,
					budgetExceeded, a_request.captureBudgetExceeded, pub.rejectedLights != 0, pub.eligibleShapes == pub.shapes.size())) {
				auto batch = std::make_shared<InteriorPreparationBatch>();
				batch->center = a_request.key;
				batch->size = a_request.size;
				batch->loading = a_request.loading;
				batch->expiresQpc = Util::QpcDeadlineAfterMs(Util::GetQpcTicks(), Util::GetQpcFrequency(), kInteriorReuseLifetimeMs);
				batch->shapes = std::move(batchShapes);
				batch->lights = pub.lights;
				batch->rejectionReasons = pub.rejectionReasons;
				batch->scopeRejections = pub.failedShapes + pub.unlocalizedRejections;
				result.interiorBatch = std::move(batch);
			}
			if (!pub.enumerationComplete || pub.failedShapes || pub.unlocalizedRejections || pub.rejectedLights || pub.eligibleShapes != pub.shapes.size()) {
				result.failure = std::format(
					"Request: {} eligible shapes, {} extracted; {} tile-local rejection events, {} unlocalized, {} rejected lights; enumeration complete: {}",
					pub.eligibleShapes, pub.shapes.size(), pub.failedShapes, pub.unlocalizedRejections, pub.rejectedLights,
					pub.enumerationComplete ? "yes" : "no");
			}
			Finish();
		}
	};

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
		return HasAvailableSystemMemory(kMaxCapturedMeshBytes + 2 * kMaxDecodedCacheBytes + kMaxTileGeometryBytes);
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
		std::vector<RE::NiPointer<RE::NiObject>> release;
		std::optional<ScenePrepResult> result;
		{
			std::scoped_lock lock(state->mutex);
			const auto found = std::ranges::find_if(state->jobs, [](const auto& work) { return work->done && !work->Canceled(); });
			if (found == state->jobs.end())
				return {};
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
	}

	void ScenePrepWorker::Cancel(SubcellKey key)
	{
		std::scoped_lock lock(state->mutex);
		for (const auto& work : state->jobs)
			if (work->request.key == key)
				work->canceled.store(true, std::memory_order_release);
	}

	void ScenePrepWorker::DrainRetiredObjects()
	{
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
