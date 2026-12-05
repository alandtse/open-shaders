#pragma once

#include "DX12GpuRetirement.h"
#include "NativeAlphaCoverage.h"
#include "NativeCasterBounds.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "RE/B/BSAtomic.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/SkinnedMesh.h"
#include "Utils/Game.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"
#include "VideoMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	// Frame-local world-space geometry for native primary receivers and secondary occlusion.
	struct CharacterCasterFrame
	{
		uint32_t frame = UINT32_MAX, scope = 0, parts = 0, vertices = 0, triangles = 0;
		uint64_t allocationBytes = 0, readyValue = 0;
		uint32_t allowedAge = 0, rigidInstances = 0, actorRefits = 0, opaqueIndexCount = 0, alphaGroup = UINT32_MAX;
		std::vector<uint32_t> topologyIndices;
		Util::ContentHash::Hash128 alphaCoverageKey{};
		CasterBounds bounds;
		std::shared_ptr<const CharacterCasterFrame> actorSource, playerSource, deformingSource;
		std::vector<winrt::com_ptr<ID3D12Resource>> rigidResources;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D12Resource> acceleration, bottom, positions, scratch, bind, palette, indices, instance, alphaCoverage;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		ID3D12Resource* AlphaCoverage(uint32_t group) const
		{
			const auto& source = group == 0u ? actorSource : group == 1u ? playerSource : deformingSource;
			return source ? source->alphaCoverage.get() : alphaGroup == group ? alphaCoverage.get() : nullptr;
		}
		bool Submitted(uint32_t expectedFrame, uint32_t expectedScope) const
		{
			return expectedFrame - frame <= allowedAge && scope == expectedScope && acceleration && readyFence &&
			       readyValue != 0 && readyValue != UINT64_MAX && readyFence->GetCompletedValue() != UINT64_MAX;
		}
	};

	class NativeCharacterCasters
	{
		static winrt::com_ptr<ID3D12Resource> Buffer(ID3D12Device* device, uint64_t bytes,
			D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags)
		{
			const auto properties = CD3DX12_HEAP_PROPERTIES(heap);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
			winrt::com_ptr<ID3D12Resource> result;
			DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
				&desc, state, nullptr, IID_PPV_ARGS(result.put())));
			return result;
		}
		template <class T>
		static winrt::com_ptr<ID3D12Resource> Table(ID3D12Device* device, const std::vector<T>& values)
		{
			auto result = Buffer(device, values.size() * sizeof(T), D3D12_HEAP_TYPE_UPLOAD,
				D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
			UpdateTable(result.get(), values);
			return result;
		}
		static constexpr uint32_t kMaxActors = 24, kMaxParts = 128, kMaxVertices = 262144,
								  kMaxIndices = 786432, kMaxBones = 8192, kMaxPartitions = 64;
		struct Vertex
		{
			std::array<float, 3> position;
			std::array<uint32_t, 4> bones;
			std::array<float, 4> weights;
		};
		using Bone = std::array<float, 12>;
		static_assert(sizeof(Vertex) == 44 && sizeof(Bone) == 48);

		struct Snapshot
		{
			std::vector<Vertex> vertices;
			std::vector<Bone> bones;
			std::vector<uint32_t> indices, coverage;
			std::vector<std::shared_ptr<const AlphaImage>> alphaImages;
			uint64_t alphaImageWords = 0;
			Util::ContentHash::Hash128 alphaCoverageKey{};
			uint64_t CoverageBytes() const { return (coverage.size() + alphaImageWords) * sizeof(uint32_t); }
			uint32_t opaqueIndexCount = 0;
			uint32_t parts = 0, rejected = 0;
			CasterBounds bounds;
		};

		static Bone Rows(const RE::NiTransform& transform)
		{
			Bone result{};
			for (uint32_t row = 0; row < 3; ++row)
				for (uint32_t col = 0; col < 3; ++col)
					result[row * 4 + col] = transform.rotate.entry[row][col] * transform.scale;
			result[3] = transform.translate.x;
			result[7] = transform.translate.y;
			result[11] = transform.translate.z;
			return result;
		}

		template <class T>
		static void UpdateTable(ID3D12Resource* resource, const std::vector<T>& values)
		{
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			DX::ThrowIfFailed(resource->Map(0, &noRead, &mapped));
			std::memcpy(mapped, values.data(), values.size() * sizeof(T));
			resource->Unmap(0, nullptr);
		}

		static bool Finite(const auto& values)
		{
			return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
		}

		static bool InsideBound(const RE::NiBound& bound, const std::array<float, 3>& p)
		{
			if (!std::isfinite(bound.radius) || bound.radius <= 0 || !Finite(p) ||
				!Finite(std::array{ bound.center.x, bound.center.y, bound.center.z }))
				return false;
			const float tolerance = bound.radius * 1.25f + 2.0f;
			const float x = p[0] - bound.center.x, y = p[1] - bound.center.y, z = p[2] - bound.center.z;
			return std::isfinite(tolerance) && x * x + y * y + z * z <= tolerance * tolerance;
		}

		static bool CaptureRigid(RE::BSGeometry& geometry, Snapshot& out,
			const AlphaMaterial* alpha = nullptr, std::vector<AlphaVertex>* alphaVertices = nullptr)
		{
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			auto* dynamic = geometry.AsDynamicTriShape();
			if (!tri || !runtime.rendererData || (!dynamic && !runtime.rendererData->rawVertexData) ||
				!runtime.rendererData->rawIndexData || out.bones.size() >= kMaxBones)
				return false;
			auto desc = runtime.vertexDesc;
			const auto stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			const size_t count = counts.vertexCount, indexCount = size_t(counts.triangleCount) * 3;
			if ((!dynamic && (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256)) ||
				!count || !indexCount || count > 65535 || out.vertices.size() + count > kMaxVertices ||
				out.indices.size() + indexCount > kMaxIndices)
				return false;
			const auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return false;
			if (alpha && !DecodeAlphaVertices(runtime.rendererData->rawVertexData, uint32_t(count), desc, *alpha, *alphaVertices))
				return false;
			std::vector<std::array<float, 3>> dynamicPositions;
			if (dynamic) {
				auto& data = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard lock(data.lock);
				if (!data.dynamicData || data.dataSize < count * 16u)
					return false;
				dynamicPositions.resize(count);
				const auto* positions = static_cast<const uint8_t*>(data.dynamicData);
				for (size_t i = 0; i < count; ++i)
					std::memcpy(dynamicPositions[i].data(), positions + i * 16u, sizeof(dynamicPositions[i]));
			}
			std::vector<Vertex> vertices;
			vertices.reserve(count);
			CasterBounds localBounds;
			const uint32_t bone = uint32_t(out.bones.size()), base = uint32_t(out.vertices.size());
			for (size_t i = 0; i < count; ++i) {
				Vertex v{ {}, { bone, bone, bone, bone }, { 1, 0, 0, 0 } };
				if (dynamic)
					v.position = dynamicPositions[i];
				else
					std::memcpy(v.position.data(), runtime.rendererData->rawVertexData + i * stride, sizeof(v.position));
				if (!Finite(v.position))
					return false;
				vertices.push_back(v);
				localBounds.IncludePoint(v.position);
			}
			const size_t step = std::max<size_t>(1, count / 32);
			for (size_t i = 0; i < count; i += step) {
				const auto& v = vertices[i].position;
				std::array<float, 3> p{};
				for (uint32_t row = 0; row < 3; ++row)
					p[row] = transform[row * 4] * v[0] + transform[row * 4 + 1] * v[1] + transform[row * 4 + 2] * v[2] + transform[row * 4 + 3];
				if (!InsideBound(geometry.worldBound, p))
					return false;
			}
			std::vector<uint32_t> indices;
			indices.reserve(indexCount);
			for (size_t i = 0; i < indexCount; ++i) {
				const auto index = runtime.rendererData->rawIndexData[i];
				if (index >= count)
					return false;
				indices.push_back(base + index);
			}
			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.push_back(transform);
			out.bounds.Include(CasterBounds::Transform(localBounds, transform));
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			++out.parts;
			return true;
		}

		static bool CapturePart(RE::BSGeometry* geometry, Snapshot& out, bool allowUnskinnedDynamic = false,
			const AlphaMaterial* alpha = nullptr, std::vector<AlphaVertex>* alphaVertices = nullptr)
		{
			if (!geometry || geometry->GetAppCulled())
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const auto* property = runtime.shaderProperty.get();
			if ((runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending() && !alpha) || !property ||
				property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
				return false;
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if ((!allowUnskinnedDynamic && !runtime.skinInstance && !property->flags.any(Flag::kCastShadows)) ||
				property->flags.any(Flag::kScreendoorAlphaFade) || property->flags.any(Flag::kRefraction) ||
				property->flags.any(Flag::kTreeAnim) || property->flags.any(Flag::kDecal) ||
				property->flags.any(Flag::kDynamicDecal))
				return false;
			if (!runtime.skinInstance)
				return (allowUnskinnedDynamic || !geometry->AsDynamicTriShape()) && CaptureRigid(*geometry, out, alpha, alphaVertices);
			const auto* skin = runtime.skinInstance.get();
			const auto* partitions = skin->skinPartition.get();
			if (!partitions || !skin->skinData || !skin->bones || !skin->skinData->GetBoneCount() ||
				!skin->skinData->GetBoneDataAddress(0) || !partitions->numPartitions ||
				partitions->numPartitions > kMaxPartitions || partitions->partitions.size() < partitions->numPartitions)
				return false;
			// Use the authored bone table for packed byte indices; numMatrices is runtime allocation, not an admission limit.
			const uint32_t boneCount = std::min<uint32_t>(uint32_t(skin->skinData->GetBoneCount()), 256u);
			if (out.bones.size() + boneCount > kMaxBones)
				return false;

			// Partition indices address the shared full vertex stream; partition counts are not buffer lengths.
			const size_t count = partitions->vertexCount;
			if (!count || count > 65535 || out.vertices.size() + count > kMaxVertices)
				return false;
			const RE::NiSkinPartition::Partition* stream = nullptr;
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto& part = partitions->partitions[i];
				auto desc = part.vertexDesc;
				const auto stride = desc.GetSize();
				const auto offset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
				if (part.buffData && part.buffData->rawVertexData &&
					desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED) &&
					stride >= 12 && stride <= 256 && offset <= stride - 12) {
					stream = &part;
					break;
				}
			}
			if (!stream)
				return false;
			auto desc = stream->vertexDesc;
			const auto stride = desc.GetSize();
			const auto offset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
			const auto* raw = stream->buffData->rawVertexData;
			if (alpha && !DecodeAlphaVertices(raw, uint32_t(count), desc, *alpha, *alphaVertices))
				return false;
			std::vector<std::array<float, 3>> dynamicPositions;
			if (auto* dynamic = geometry->AsDynamicTriShape()) {
				auto& data = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard lock(data.lock);
				if (!data.dynamicData || data.dataSize < count * 16u)
					return false;
				dynamicPositions.resize(count);
				const auto* positions = static_cast<const uint8_t*>(data.dynamicData);
				for (size_t i = 0; i < count; ++i)
					std::memcpy(dynamicPositions[i].data(), positions + i * 16u, sizeof(dynamicPositions[i]));
			} else if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || offset < 16 || stride < 28) {
				return false;
			}

			std::vector<Bone> bones(boneCount);
			std::vector<bool> validBones(boneCount, false);
			for (uint32_t i = 0; i < boneCount; ++i) {
				if (!skin->bones[i])
					continue;
				const auto transform = skin->bones[i]->world * skin->skinData->GetBoneDataSkinToBone(i);
				bones[i] = Rows(transform);
				validBones[i] = Finite(bones[i]);
			}
			const uint32_t boneBase = uint32_t(out.bones.size()), vertexBase = uint32_t(out.vertices.size());
			std::vector<Vertex> vertices(count);
			std::vector<bool> validVertices(count, false);
			CasterBounds localBounds;
			for (size_t i = 0; i < count; ++i) {
				auto& vertex = vertices[i];
				const auto* data = raw + i * stride;
				if (!dynamicPositions.empty())
					vertex.position = dynamicPositions[i];
				else
					std::memcpy(vertex.position.data(), data, sizeof(vertex.position));
				if (!Finite(vertex.position))
					continue;
				std::array<uint16_t, 4> packedWeights{};
				std::memcpy(packedWeights.data(), data + offset, sizeof(packedWeights));
				const auto* indices = data + offset + sizeof(packedWeights);
				float total = 0;
				for (size_t lane = 0; lane < vertex.weights.size(); ++lane) {
					const auto bone = indices[lane];
					const float weight = DirectX::PackedVector::XMConvertHalfToFloat(packedWeights[lane]);
					if (!std::isfinite(weight) || weight <= 0 || bone >= validBones.size() || !validBones[bone])
						continue;
					vertex.bones[lane] = boneBase + bone;
					vertex.weights[lane] = weight;
					total += weight;
				}
				if (!std::isfinite(total) || total <= 1e-6f)
					continue;
				for (auto& weight : vertex.weights) weight /= total;
				validVertices[i] = true;
				localBounds.IncludePoint(vertex.position);
			}

			std::vector<uint32_t> indices;
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto& part = partitions->partitions[i];
				if (!part.triangles || part.strips)
					continue;
				const auto* triangles = part.triList ? part.triList :
				                                       (part.buffData ? part.buffData->rawIndexData : nullptr);
				if (!triangles)
					continue;
				const size_t indexCount = size_t(part.triangles) * 3u;
				if (out.indices.size() + indices.size() + indexCount > kMaxIndices)
					continue;
				for (size_t j = 0; j < indexCount; j += 3) {
					const uint32_t a = triangles[j], b = triangles[j + 1], c = triangles[j + 2];
					if (a >= count || b >= count || c >= count || a == b || b == c || a == c ||
						!validVertices[a] || !validVertices[b] || !validVertices[c])
						continue;
					indices.insert(indices.end(), { vertexBase + a, vertexBase + b, vertexBase + c });
				}
			}
			if (indices.empty())
				return false;
			// Validate referenced vertices and influences, not unused vertices or conservative engine bounds.

			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.insert(out.bones.end(), bones.begin(), bones.end());
			// Bound admitted bone transforms conservatively without repeating GPU skinning on the CPU.
			for (uint32_t bone = 0; bone < boneCount; ++bone)
				if (validBones[bone])
					out.bounds.Include(CasterBounds::Transform(localBounds, bones[bone]));
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			++out.parts;
			return true;
		}

		struct AlphaPart
		{
			size_t firstIndex, indexCount, firstVertex;
			AlphaMaterial material;
			std::shared_ptr<const AlphaImage> image;
			std::vector<AlphaVertex> vertices;
		};

		static bool CaptureSnapshotPart(RE::BSGeometry* geometry, Snapshot& result, std::vector<AlphaPart>& alphaParts,
			bool allowUnskinnedDynamic = false)
		{
			if (!geometry)
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const bool tested = runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting();
			if (!tested)
				return CapturePart(geometry, result, allowUnskinnedDynamic);
			const auto* property = runtime.shaderProperty.get();
			if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() ||
				!property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
				return false;
			auto material = CaptureAlphaMaterial(*runtime.alphaProperty,
				*static_cast<const RE::BSLightingShaderMaterialBase*>(property->material));
			if (!material)
				return false;
			auto image = AlphaTextureCache::Shared().Request(material->path);
			if (!image)
				return false;
			AlphaPart part{ result.indices.size(), 0, result.vertices.size(), std::move(*material), std::move(image), {} };
			if (!CapturePart(geometry, result, allowUnskinnedDynamic, &part.material, &part.vertices))
				return false;
			part.indexCount = result.indices.size() - part.firstIndex;
			alphaParts.push_back(std::move(part));
			return true;
		}

		static Snapshot FinishSnapshot(Snapshot result, const std::vector<AlphaPart>& alphaParts)
		{
			if (alphaParts.empty()) {
				result.opaqueIndexCount = uint32_t(result.indices.size());
				return result;
			}
			std::vector<uint32_t> opaque, tested;
			opaque.reserve(result.indices.size());
			tested.reserve(result.indices.size());
			std::vector<AlphaTriangle> records;
			std::map<const AlphaImage*, uint32_t> offsets;
			size_t cursor = 0;
			for (const auto& part : alphaParts) {
				opaque.insert(opaque.end(), result.indices.begin() + cursor, result.indices.begin() + part.firstIndex);
				cursor = part.firstIndex + part.indexCount;
				const auto [found, inserted] = offsets.try_emplace(part.image.get(), uint32_t(result.alphaImageWords));
				if (inserted) {
					result.alphaImages.push_back(part.image);
					result.alphaImageWords += part.image->words.size();
				}
				for (size_t i = part.firstIndex; i < cursor; i += 3u) {
					const auto a = result.indices[i], b = result.indices[i + 1u], c = result.indices[i + 2u];
					tested.insert(tested.end(), { a, b, c });
					records.push_back(PackAlphaTriangle(part.vertices[a - part.firstVertex], part.vertices[b - part.firstVertex],
						part.vertices[c - part.firstVertex], part.material, *part.image, found->second));
				}
			}
			opaque.insert(opaque.end(), result.indices.begin() + cursor, result.indices.end());
			result.opaqueIndexCount = uint32_t(opaque.size());
			opaque.insert(opaque.end(), tested.begin(), tested.end());
			result.indices = std::move(opaque);
			const auto recordWords = uint32_t(records.size() * AlphaTriangle{}.size());
			result.coverage.reserve(recordWords);
			for (auto& record : records) {
				record[13] += recordWords;
				result.coverage.insert(result.coverage.end(), record.begin(), record.end());
			}
			result.alphaCoverageKey = Util::ContentHash::HashBytes(result.coverage.data(), result.coverage.size() * sizeof(uint32_t));
			for (const auto& image : result.alphaImages)
				result.alphaCoverageKey = Util::ContentHash::CombineHashes(result.alphaCoverageKey, image->fingerprint);
			return result;
		}
		// Texture payloads remain shared until an immutable frame-slot table actually changes.
		static void WriteAlphaCoverage(ID3D12Resource* resource, const Snapshot& snapshot)
		{
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			DX::ThrowIfFailed(resource->Map(0, &noRead, &mapped));
			auto* cursor = static_cast<uint32_t*>(mapped);
			std::memcpy(cursor, snapshot.coverage.data(), snapshot.coverage.size() * sizeof(uint32_t));
			cursor += snapshot.coverage.size();
			for (const auto& image : snapshot.alphaImages) {
				std::memcpy(cursor, image->words.data(), image->words.size() * sizeof(uint32_t));
				cursor += image->words.size();
			}
			const D3D12_RANGE written{ 0, static_cast<SIZE_T>(snapshot.CoverageBytes()) };
			resource->Unmap(0, &written);
		}

		static Snapshot Capture(bool playerOnly)
		{
			Snapshot result;
			std::vector<AlphaPart> alphaParts;
			uint32_t actors = 0;
			Util::ForEachLoadedActor([&](RE::Actor* actor) {
				if (!actor || (actor == RE::PlayerCharacter::GetSingleton()) != playerOnly || !actor->Is3DLoaded() || actors >= kMaxActors || result.parts >= kMaxParts)
					return;
				RE::NiPointer<RE::NiAVObject> root{ actor->Get3D(false) };
				if (!root)
					return;
				++actors;
				Util::ForEachGeometry(root.get(), [&](RE::BSGeometry* geometry) {
					if (result.parts < kMaxParts && result.vertices.size() < kMaxVertices &&
						!CaptureSnapshotPart(geometry, result, alphaParts))
						++result.rejected;
				});
			});
			return FinishSnapshot(std::move(result), alphaParts);
		}

		// Non-actor deforming surfaces reuse the existing skinning/refit path with their own full-rate snapshot.
		Snapshot CaptureDeforming(uint32_t frame, uint32_t scope)
		{
			Snapshot result;
			std::vector<AlphaPart> alphaParts;
			if (deformingScope != scope)
				return result;
			std::erase_if(deformingMeshes, [frame](const auto& entry) { return frame - entry.second.second > 1u; });
			for (const auto& entry : deformingMeshes) {
				auto* geometry = entry.second.first.get();
				if (!geometry || geometry->GetAppCulled() || result.parts >= kMaxParts || result.vertices.size() >= kMaxVertices)
					continue;
				bool read = false;
				auto* reference = Util::FindSceneOwner(geometry, false, &read);
				if (!read || !reference || reference->IsActor() || !reference->Is3DLoaded())
					continue;
				const auto* cell = reference->GetParentCell();
				const auto* world = cell && cell->IsExteriorCell() ? reference->GetWorldspace() : nullptr;
				if (!cell || !cell->IsAttached() || (cell->IsExteriorCell() && !world) ||
					scope != (world ? world->GetFormID() : cell->GetFormID()))
					continue;
				const auto* referenceRoot = reference->Get3D(false);
				const RE::NiAVObject* ancestor = geometry;
				for (uint32_t depth = 0; ancestor && ancestor != referenceRoot && depth < 16u; ++depth)
					ancestor = ancestor->parent;
				if (!referenceRoot || ancestor != referenceRoot)
					continue;
				const auto& runtime = geometry->GetGeometryRuntimeData();
				const bool tested = runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting();
				if ((!runtime.skinInstance && !geometry->AsDynamicTriShape() && !tested) ||
					(runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending() && !tested))
					continue;
				if (!CaptureSnapshotPart(geometry, result, alphaParts, true))
					++result.rejected;
			}
			return FinishSnapshot(std::move(result), alphaParts);
		}

		void Initialize(const GraphicsBackend& backend)
		{
			if (pipeline) {
				if (owner.d3d12Device.get() != backend.d3d12Device.get() ||
					owner.commandQueue.get() != backend.commandQueue.get())
					throw std::runtime_error("Character caster device changed");
				return;
			}
			auto* device = backend.d3d12Device.get();
			const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "CharacterSkinning.dxil", 16 * VideoMemoryBudget::kMiB);
			CD3DX12_ROOT_PARAMETER params[4];
			params[0].InitAsShaderResourceView(0);
			params[1].InitAsShaderResourceView(1);
			params[2].InitAsUnorderedAccessView(0);
			params[3].InitAsConstants(1, 0);
			const CD3DX12_ROOT_SIGNATURE_DESC desc(4, params);
			winrt::com_ptr<ID3DBlob> blob, errors;
			winrt::com_ptr<ID3D12RootSignature> newRoot;
			winrt::com_ptr<ID3D12PipelineState> newPipeline;
			winrt::com_ptr<ID3D12Fence> newFence;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
			DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
			D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
			pso.pRootSignature = newRoot.get();
			pso.CS = { shader.data(), shader.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
			owner = backend;
			root = std::move(newRoot);
			pipeline = std::move(newPipeline);
			completion = std::move(newFence);
		}

	public:
		~NativeCharacterCasters()
		{
			combined.reset();
			for (auto& actor : actorFrames)
				actor.reset();
			for (auto& slot : moverSlots)
				if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
				}
			for (auto& group : actorSlots)
				for (auto& slot : group)
					if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
						const auto value = slot->readyValue;
						RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
					}
		}

		// Capture immutable local-space meshes before submission; update mover transforms per frame.
		void ObserveRigidMover(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope, bool observed = true)
		{
			BeginMoverFrame(frame, scope);
			if (movers.size() >= kMaxMovers && std::ranges::find(seenMovers, &geometry) == seenMovers.end())
				return;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || geometry.AsDynamicTriShape() || runtime.skinInstance || runtime.alphaProperty ||
				!runtime.rendererData || !runtime.rendererData->rawVertexData || !runtime.rendererData->rawIndexData)
				return;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			const MeshKey key{ reinterpret_cast<uintptr_t>(&geometry), reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData),
				uintptr_t(counts.vertexCount), uintptr_t(counts.triangleCount), uintptr_t(desc.GetSize()) };
			const auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return;
			auto found = moverMeshes.find(key);
			if (found == moverMeshes.end()) {
				if (!observed || moverMeshes.size() >= kMaxCachedMeshes || newMoverMeshes >= kMaxNewMovers)
					return;
				Snapshot snapshot;
				if (!CapturePart(&geometry, snapshot) || snapshot.parts != 1)
					return;
				auto mesh = std::make_shared<RigidMesh>();
				mesh->geometry = RE::NiPointer<RE::BSGeometry>(&geometry);
				mesh->positions.reserve(snapshot.vertices.size());
				for (const auto& vertex : snapshot.vertices) {
					mesh->positions.push_back(vertex.position);
					mesh->localBounds.IncludePoint(vertex.position);
				}
				mesh->indices = std::move(snapshot.indices);
				found = moverMeshes.emplace(key, std::move(mesh)).first;
				++newMoverMeshes;
			}
			if (observed)
				found->second->lastFrame = frame;
			const auto existing = std::ranges::find_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; });
			if (existing != movers.end()) {
				if (existing->mesh != found->second || existing->transform != transform) {
					*existing = { found->second, transform };
					++moverRevision;
				}
				return;
			}
			seenMovers.push_back(&geometry);
			movers.push_back({ found->second, transform });
			++moverRevision;
		}

		void ObserveDeforming(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope)
		{
			if (!scope || geometry.GetAppCulled())
				return;
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if ((!runtime.skinInstance && !geometry.AsDynamicTriShape() && !(runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting())) ||
				(runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending() && !runtime.alphaProperty->GetAlphaTesting()))
				return;
			const auto* property = runtime.shaderProperty.get();
			if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
				return;
			if (deformingScope != scope) {
				deformingMeshes.clear();
				deformingObserved.clear();
				deformingScope = scope;
				deformingObservedFrame = UINT32_MAX;
			}
			if (deformingObservedFrame != frame) {
				deformingObserved.clear();
				deformingObservedFrame = frame;
			}
			if (auto found = deformingMeshes.find(&geometry); found != deformingMeshes.end()) {
				found->second.second = frame;
				return;
			}
			if (deformingMeshes.size() >= kMaxParts || deformingObserved.contains(&geometry) || deformingObserved.size() >= 4096u)
				return;
			deformingObserved.insert(&geometry);
			bool read = false;
			const auto* reference = Util::FindSceneOwner(&geometry, false, &read);
			if (!read || !reference || reference->IsActor())
				return;
			deformingMeshes.emplace(&geometry, std::make_pair(RE::NiPointer<RE::BSGeometry>(&geometry), frame));
		}

		uint64_t MoverRevision() const { return moverRevision; }

		void Reset()
		{
			++moverRevision;
			refreshedMoverFrame = UINT32_MAX;
			combined.reset();
			for (auto& actor : actorFrames)
				actor.reset();
			attemptedFrame = attemptedActorFrame = UINT32_MAX;
			attemptedScope = attemptedActorScope = 0;
			moverFrame = UINT32_MAX;
			moverScope = 0;
			movers.clear();
			seenMovers.clear();
			moverMeshes.clear();
			deformingMeshes.clear();
			deformingObserved.clear();
			deformingScope = 0;
			deformingObservedFrame = UINT32_MAX;
		}
		std::shared_ptr<const CharacterCasterFrame> Get(uint32_t frame, uint32_t scope) const
		{
			if (combined && combined->Submitted(frame, scope))
				return combined;
			for (const auto& actor : actorFrames)
				if (actor && actor->Submitted(frame, scope))
					return actor;
			return nullptr;
		}
		const std::string& Failure() const { return failure; }
		uint32_t RejectedParts() const { return rejectedParts; }

		// Actor poses can submit at the early producer hook, independently of render-pass observation of rigid movers later in the same frame.
		void PrepareActors(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (!scope || (attemptedActorFrame == frame && attemptedActorScope == scope))
				return;
			attemptedActorFrame = frame;
			attemptedActorScope = scope;
			rejectedParts = 0;
			combined.reset();
			for (auto& slot : moverSlots)
				if (slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					slot->actorSource.reset();
					slot->playerSource.reset();
					slot->deformingSource.reset();
					slot->rigidResources.clear();
				}
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				if (group == 2u && (deformingScope != scope || deformingMeshes.empty())) {
					actorFrames[group].reset();
					continue;
				}
				const uint32_t interval = group == 0 ? npcInterval : (group == 1 ? playerInterval : 1u);
				const auto& actor = actorFrames[group];
				const bool reuseActor = interval == 2u && actor && actor->allowedAge == 1u &&
					frame - actor->frame == 1u && actor->Submitted(frame, scope);
				if (!reuseActor)
					PublishActor(backend, frame, scope, interval, group);
			}
		}

		void Publish(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			if (attemptedFrame == frame && attemptedScope == scope && attemptedMoverRevision == moverRevision)
				return;
			attemptedFrame = frame;
			attemptedScope = scope;
			attemptedMoverRevision = moverRevision;
			PrepareActors(backend, frame, scope, npcInterval, playerInterval);
			combined.reset();
			PublishMovers(backend, frame, scope);
			std::erase_if(moverMeshes, [&](const auto& entry) { return frame - entry.second->lastFrame > kMoverRetentionFrames; });
		}

	private:
		void BeginMoverFrame(uint32_t frame, uint32_t scope)
		{
			if (moverScope != scope) {
				moverMeshes.clear();
				moverScope = scope;
				moverFrame = refreshedMoverFrame = UINT32_MAX;
			}
			if (moverFrame != frame) {
				movers.clear();
				seenMovers.clear();
				moverFrame = frame;
				newMoverMeshes = 0;
				++moverRevision;
			}
		}

		void RefreshKnownMovers(uint32_t frame, uint32_t scope)
		{
			BeginMoverFrame(frame, scope);
			if (refreshedMoverFrame == frame)
				return;
			refreshedMoverFrame = frame;
			for (const auto& [key, mesh] : moverMeshes) {
				if (!mesh || frame - mesh->lastFrame != 1u || !mesh->geometry || mesh->geometry->GetAppCulled())
					continue;
				auto& geometry = *mesh->geometry.get();
				bool read = false;
				auto* reference = Util::FindSceneOwner(&geometry, false, &read);
				if (!read || !reference || !reference->IsDynamicForm() || reference->IsActor() || !reference->Is3DLoaded())
					continue;
				const auto* cell = reference->GetParentCell();
				const auto* world = cell && cell->IsExteriorCell() ? reference->GetWorldspace() : nullptr;
				if (!cell || !cell->IsAttached() || (cell->IsExteriorCell() && !world) ||
					scope != (world ? world->GetFormID() : cell->GetFormID()))
					continue;
				const auto* referenceRoot = reference->Get3D(false);
				const RE::NiAVObject* ancestor = &geometry;
				for (uint32_t depth = 0; ancestor && ancestor != referenceRoot && depth < 16u; ++depth)
					ancestor = ancestor->parent;
				if (!referenceRoot || ancestor != referenceRoot)
					continue;
				// Use the previous observation only for identity; read the live transform now.
				ObserveRigidMover(geometry, frame, scope, false);
			}
		}

		void PublishActor(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t interval, uint32_t group)
		{
			auto& current = actorFrames[group];
			auto& slots = actorSlots[group];
			current.reset();
			std::shared_ptr<CharacterCasterFrame>* selected = nullptr;
			bool reusedUnsubmitted = false;
			try {
				Initialize(backend);
				if (completion->GetCompletedValue() == UINT64_MAX)
					return;
				for (auto& slot : slots) {
					if (slot && slot->readyValue == UINT64_MAX) {
						const auto rescue = ++nextFence;
						if (SUCCEEDED(backend.commandQueue->Signal(completion.get(), rescue)))
							slot->readyValue = rescue;
					}
					if (!selected && (!slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue))))
						selected = &slot;
				}
				if (!selected) {
					failure = "Character caster frame pool busy";
					return;
				}
				auto snapshot = group == 2u ? CaptureDeforming(frame, scope) : Capture(group == 1u);
				rejectedParts += snapshot.rejected;
				if (snapshot.vertices.empty() || snapshot.indices.empty()) {
					if (group != 2u)
						failure = "No admitted character parts";
					return;
				}
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device)
					throw std::runtime_error("DXR device unavailable");
				D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
				geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
				geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
				geometry.Triangles.VertexCount = UINT(snapshot.vertices.size());
				geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
				geometry.Triangles.VertexBuffer.StrideInBytes = 12;
				geometry.Triangles.IndexCount = UINT(snapshot.indices.size());
				geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
				const bool hasAlpha = !snapshot.coverage.empty();
				const uint32_t opaqueCount = hasAlpha ? snapshot.opaqueIndexCount : UINT(snapshot.indices.size());
				std::array<D3D12_RAYTRACING_GEOMETRY_DESC, 2> geometries{ geometry, geometry };
				uint32_t geometryCount = 1;
				if (hasAlpha) {
					geometries[0].Triangles.IndexCount = opaqueCount;
					geometryCount = opaqueCount ? 2u : 1u;
					auto& tested = geometries[geometryCount - 1u];
					tested.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
					tested.Triangles.IndexCount = UINT(snapshot.indices.size()) - opaqueCount;
				}

				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottomInput{};
				bottomInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
				bottomInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				bottomInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
				bottomInput.NumDescs = geometryCount;
				bottomInput.pGeometryDescs = geometries.data();
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS topInput{};
				topInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				topInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				topInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
				topInput.NumDescs = 1;
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottomInfo{}, topInfo{};
				device->GetRaytracingAccelerationStructurePrebuildInfo(&bottomInput, &bottomInfo);
				device->GetRaytracingAccelerationStructurePrebuildInfo(&topInput, &topInfo);
				if (!bottomInfo.ResultDataMaxSizeInBytes || !topInfo.ResultDataMaxSizeInBytes ||
					!bottomInfo.ScratchDataSizeInBytes || !topInfo.ScratchDataSizeInBytes)
					throw std::runtime_error("Character caster AS unsupported");
				const uint64_t scratchBytes = std::max({ bottomInfo.ScratchDataSizeInBytes, topInfo.ScratchDataSizeInBytes,
					bottomInfo.UpdateScratchDataSizeInBytes, topInfo.UpdateScratchDataSizeInBytes });
				const uint64_t positionBytes = snapshot.vertices.size() * 12ull;
				uint64_t required = 0;
				const auto add = [&](uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!size || size == UINT64_MAX || size > UINT64_MAX - required)
						throw std::runtime_error("Character caster allocation unsupported");
					required += size;
				};
				constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				add(bottomInfo.ResultDataMaxSizeInBytes, uav);
				add(topInfo.ResultDataMaxSizeInBytes, uav);
				add(scratchBytes, uav);
				add(positionBytes, uav);
				add(snapshot.vertices.size() * sizeof(Vertex), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.bones.size() * sizeof(Bone), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.indices.size() * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
				if (hasAlpha)
					add(snapshot.CoverageBytes(), D3D12_RESOURCE_FLAG_NONE);
				add(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE);
				const auto fits = [](const auto& resource, uint64_t bytes) {
					return resource && resource->GetDesc().Width >= bytes;
				};
				const bool reuse = *selected && (*selected)->allocator && (*selected)->commands &&
				                   fits((*selected)->bottom, bottomInfo.ResultDataMaxSizeInBytes) && fits((*selected)->acceleration, topInfo.ResultDataMaxSizeInBytes) &&
				                   fits((*selected)->scratch, scratchBytes) && fits((*selected)->positions, positionBytes) &&
				                   fits((*selected)->bind, snapshot.vertices.size() * sizeof(Vertex)) && fits((*selected)->palette, snapshot.bones.size() * sizeof(Bone)) &&
				                   fits((*selected)->indices, snapshot.indices.size() * sizeof(uint32_t)) && fits((*selected)->instance, sizeof(D3D12_RAYTRACING_INSTANCE_DESC)) &&
				                   (hasAlpha == bool((*selected)->alphaCoverage)) &&
				                   (!hasAlpha || fits((*selected)->alphaCoverage, snapshot.CoverageBytes()));
				uint64_t tracked = 0;
				for (const auto& pool : actorSlots)
					for (const auto& slot : pool)
						if (slot)
							tracked += slot->allocationBytes;
				const auto allowance = budget.Query(device.get(), tracked);
				if (!reuse && (!allowance.localBudget || required > allowance.effectiveBytes ||
								  tracked > allowance.effectiveBytes - required)) {
					failure = "Character caster DXGI budget deferred";
					return;
				}

				// Refits preserve identical triangle connectivity. Periodic full builds bound BVH quality loss from accumulated animated deformation.
				constexpr uint32_t kMaxActorRefits = 16;
				const bool refit = reuse && bottomInfo.UpdateScratchDataSizeInBytes && topInfo.UpdateScratchDataSizeInBytes &&
					(*selected)->vertices == snapshot.vertices.size() && (*selected)->topologyIndices == snapshot.indices &&
					(*selected)->opaqueIndexCount == opaqueCount &&
					(*selected)->actorRefits < kMaxActorRefits;
				reusedUnsubmitted = reuse;
				auto next = reuse ? *selected : std::make_shared<CharacterCasterFrame>();
				next->frame = frame;
				next->scope = scope;
				next->allowedAge = interval == 2u ? 1u : 0u;
				next->parts = snapshot.parts;
				next->vertices = uint32_t(snapshot.vertices.size());
				next->triangles = uint32_t(snapshot.indices.size() / 3);
				next->bounds = snapshot.bounds;
				next->opaqueIndexCount = opaqueCount;
				next->alphaGroup = group;
				if (!reuse)
					next->allocationBytes = required;
				next->root = root;
				next->pipeline = pipeline;
				next->readyFence = completion;
				if (!reuse) {
					next->bind = Table(device.get(), snapshot.vertices);
					next->palette = Table(device.get(), snapshot.bones);
					next->indices = Table(device.get(), snapshot.indices);
					if (hasAlpha) {
						next->alphaCoverage = Buffer(device.get(), snapshot.CoverageBytes(), D3D12_HEAP_TYPE_UPLOAD,
							D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
						WriteAlphaCoverage(next->alphaCoverage.get(), snapshot);
						next->alphaCoverageKey = snapshot.alphaCoverageKey;
					}
					const auto buffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state) {
						return Buffer(device.get(), bytes, D3D12_HEAP_TYPE_DEFAULT, state, uav);
					};
					next->positions = buffer(positionBytes, D3D12_RESOURCE_STATE_COMMON);
					next->scratch = buffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON);
					next->bottom = buffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
					next->acceleration = buffer(topInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
				} else {
					UpdateTable(next->bind.get(), snapshot.vertices);
					UpdateTable(next->palette.get(), snapshot.bones);
					if (!refit)
						UpdateTable(next->indices.get(), snapshot.indices);
					if (hasAlpha && next->alphaCoverageKey != snapshot.alphaCoverageKey) {
						WriteAlphaCoverage(next->alphaCoverage.get(), snapshot);
						next->alphaCoverageKey = snapshot.alphaCoverageKey;
					}
				}
				D3D12_RAYTRACING_INSTANCE_DESC instance{};
				instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
				instance.InstanceMask = 0xff;
				instance.InstanceID = hasAlpha ? AlphaInstanceID(group) : 0u;
				instance.AccelerationStructure = next->bottom->GetGPUVirtualAddress();
				if (reuse) {
					UpdateTable(next->instance.get(), std::vector{ instance });
					DX::ThrowIfFailed(next->allocator->Reset());
					DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), pipeline.get()));
				} else {
					next->instance = Table(device.get(), std::vector{ instance });
					DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
					DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
				}
				auto* cmd = next->commands.get();
				if (reuse) {
					const auto writable = CD3DX12_RESOURCE_BARRIER::Transition(next->positions.get(),
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					cmd->ResourceBarrier(1, &writable);
				}
				cmd->SetComputeRootSignature(root.get());
				cmd->SetComputeRootShaderResourceView(0, next->bind->GetGPUVirtualAddress());
				cmd->SetComputeRootShaderResourceView(1, next->palette->GetGPUVirtualAddress());
				cmd->SetComputeRootUnorderedAccessView(2, next->positions->GetGPUVirtualAddress());
				cmd->SetComputeRoot32BitConstant(3, next->vertices, 0);
				cmd->Dispatch((next->vertices + 63) / 64, 1, 1);
				auto positionsReady = CD3DX12_RESOURCE_BARRIER::Transition(next->positions.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				cmd->ResourceBarrier(1, &positionsReady);
				for (uint32_t i = 0; i < geometryCount; ++i) {
					auto& triangles = geometries[i].Triangles;
					triangles.VertexBuffer.StartAddress = next->positions->GetGPUVirtualAddress();
					const uint64_t offset = hasAlpha && i == geometryCount - 1u ? uint64_t(opaqueCount) * sizeof(uint32_t) : 0u;
					triangles.IndexBuffer = next->indices->GetGPUVirtualAddress() + offset;
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
				build.Inputs = bottomInput;
				build.DestAccelerationStructureData = next->bottom->GetGPUVirtualAddress();
				if (refit) {
					build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
				}
				build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
				cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
				const std::array barriers{ CD3DX12_RESOURCE_BARRIER::UAV(next->bottom.get()), CD3DX12_RESOURCE_BARRIER::UAV(next->scratch.get()) };
				cmd->ResourceBarrier(UINT(barriers.size()), barriers.data());
				build.Inputs = topInput;
				build.Inputs.InstanceDescs = next->instance->GetGPUVirtualAddress();
				build.DestAccelerationStructureData = next->acceleration->GetGPUVirtualAddress();
				build.SourceAccelerationStructureData = 0;
				if (refit) {
					build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
				}
				cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
				const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(next->acceleration.get());
				cmd->ResourceBarrier(1, &ready);
				DX::ThrowIfFailed(cmd->Close());
				next->readyValue = UINT64_MAX;
				*selected = next;
				if (!refit)
					next->topologyIndices = std::move(snapshot.indices);
				next->actorRefits = refit ? next->actorRefits + 1u : 0u;
				reusedUnsubmitted = false;
				ID3D12CommandList* lists[]{ cmd };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				next->readyValue = value;
				current = std::move(next);
				failure.clear();
			} catch (const std::exception& e) {
				// A failed recording may leave the reused command list open. The old GPU work has retired; discard that slot rather than reset it again.
				if (reusedUnsubmitted && selected)
					selected->reset();
				failure = e.what();
			}
		}

		void PublishMovers(const GraphicsBackend& backend, uint32_t frame, uint32_t scope)
		{
			const bool hasMovers = moverFrame == frame && moverScope == scope && !movers.empty();
			const auto npc = actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? actorFrames[0] : nullptr;
			const auto player = actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? actorFrames[1] : nullptr;
			const auto deforming = actorFrames[2] && actorFrames[2]->Submitted(frame, scope) ? actorFrames[2] : nullptr;
			const uint32_t sourceCount = uint32_t(bool(npc)) + uint32_t(bool(player)) + uint32_t(bool(deforming));
			if (!hasMovers && sourceCount < 2u)
				return;
			try {
				Initialize(backend);
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device || completion->GetCompletedValue() == UINT64_MAX)
					return;
				auto selected = std::ranges::find_if(moverSlots, [](const auto& slot) {
					return !slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue));
				});
				if (selected == moverSlots.end())
					return;
				auto next = *selected ? *selected : std::make_shared<CharacterCasterFrame>();
				next->frame = frame;
				next->scope = scope;
				next->allowedAge = 0;
				next->actorSource = npc;
				next->playerSource = player;
				next->deformingSource = deforming;
				next->parts = (npc ? npc->parts : 0u) + (player ? player->parts : 0u) + (deforming ? deforming->parts : 0u);
				next->vertices = (npc ? npc->vertices : 0u) + (player ? player->vertices : 0u) + (deforming ? deforming->vertices : 0u);
				next->triangles = (npc ? npc->triangles : 0u) + (player ? player->triangles : 0u) + (deforming ? deforming->triangles : 0u);
				next->rigidResources.clear();
				next->rigidInstances = 0;
				next->bounds = {};
				constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				const auto makeBuffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
					const auto flags = heap == D3D12_HEAP_TYPE_DEFAULT ? uav : D3D12_RESOURCE_FLAG_NONE;
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!allocation || allocation == UINT64_MAX || allocation > budget.Query(device.get(), 0).effectiveBytes)
						throw std::runtime_error("Rigid caster allocation exceeds DXGI allowance");
					return Buffer(device.get(), bytes, heap, state, flags);
				};
				if (!next->allocator) {
					DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
					DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), nullptr, IID_PPV_ARGS(next->commands.put())));
				} else {
					DX::ThrowIfFailed(next->allocator->Reset());
					DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), nullptr));
				}
				// Publish the slot before recording. A failed submission is never reused until a rescue fence retires the recorded work.
				*selected = next;
				auto* cmd = next->commands.get();
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				instances.reserve((hasMovers ? movers.size() : 0u) + sourceCount);
				for (const auto& actor : { npc, player, deforming }) {
					if (!actor)
						continue;
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
					instance.InstanceID = actor->alphaCoverage ? AlphaInstanceID(actor->alphaGroup) : UINT(instances.size());
					instance.InstanceMask = 0xff;
					instance.AccelerationStructure = actor->bottom->GetGPUVirtualAddress();
					instances.push_back(instance);
					next->bounds.Include(actor->bounds);
				}
				std::vector<std::pair<std::shared_ptr<RigidMesh>, winrt::com_ptr<ID3D12Resource>>> built;
				for (const auto& mover : movers) {
					if (!hasMovers)
						break;
					auto& mesh = *mover.mesh;
					auto blas = mesh.blas;
					if (!blas) {
						const auto pending = std::ranges::find_if(built, [&](const auto& entry) { return entry.first == mover.mesh; });
						if (pending != built.end())
							blas = pending->second;
						else {
							if (built.size() >= kMaxNewMovers || mesh.positions.empty() || mesh.indices.empty())
								continue;
							auto positions = Table(device.get(), mesh.positions);
							auto indices = Table(device.get(), mesh.indices);
							D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
							geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
							geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
							geometry.Triangles.VertexBuffer = { positions->GetGPUVirtualAddress(), sizeof(mesh.positions.front()) };
							geometry.Triangles.VertexCount = UINT(mesh.positions.size());
							geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
							geometry.Triangles.IndexBuffer = indices->GetGPUVirtualAddress();
							geometry.Triangles.IndexCount = UINT(mesh.indices.size());
							geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
							D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS input{};
							input.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
							input.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
							input.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
							input.NumDescs = 1;
							input.pGeometryDescs = &geometry;
							D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
							device->GetRaytracingAccelerationStructurePrebuildInfo(&input, &info);
							if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
								continue;
							blas = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
							auto scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);
							D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
							build.Inputs = input;
							build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
							build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
							next->rigidResources.insert(next->rigidResources.end(), { positions, indices, scratch, blas });
							cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
							const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(blas.get());
							cmd->ResourceBarrier(1, &barrier);
							built.emplace_back(mover.mesh, blas);
						}
					}
					next->rigidResources.push_back(blas);
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					std::memcpy(instance.Transform, mover.transform.data(), sizeof(instance.Transform));
					instance.InstanceID = UINT(instances.size());
					instance.InstanceMask = 0xff;
					instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
					instance.AccelerationStructure = blas->GetGPUVirtualAddress();
					instances.push_back(instance);
					next->bounds.Include(CasterBounds::Transform(mesh.localBounds, mover.transform));
					++next->rigidInstances;
				}
				if (!next->rigidInstances && sourceCount < 2u) {
					DX::ThrowIfFailed(cmd->Close());
					return;
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
				top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				top.NumDescs = kMaxMovers + 3;
				if (!next->acceleration || !next->scratch || !next->instance) {
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
					device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &info);
					if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
						throw std::runtime_error("Rigid TLAS unsupported");
					next->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
					next->scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);
					next->instance = makeBuffer(uint64_t(kMaxMovers + 3) * sizeof(instances.front()), D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD);
				}
				UpdateTable(next->instance.get(), instances);
				top.NumDescs = UINT(instances.size());
				top.InstanceDescs = next->instance->GetGPUVirtualAddress();
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
				build.Inputs = top;
				build.DestAccelerationStructureData = next->acceleration->GetGPUVirtualAddress();
				build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
				cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
				const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(next->acceleration.get());
				cmd->ResourceBarrier(1, &ready);
				DX::ThrowIfFailed(cmd->Close());
				next->readyFence = completion;
				next->readyValue = UINT64_MAX;
				ID3D12CommandList* lists[]{ cmd };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				next->readyValue = value;
				for (auto& [mesh, blas] : built) {
					mesh->blas = std::move(blas);
					mesh->positions.clear();
					mesh->indices.clear();
				}
				combined = std::move(next);
			} catch (const std::exception& error) {
				failure = error.what();
				// Drop failed, unsubmitted recording contexts. Submitted but untracked ones stay quarantined until shutdown/device loss.
				for (auto& slot : moverSlots)
					if (slot && slot->frame == frame && slot->readyValue != UINT64_MAX)
						slot.reset();
			}
		}

		static constexpr uint32_t kMaxMovers = 512, kMaxNewMovers = 8, kMaxCachedMeshes = 512, kMoverRetentionFrames = 300;
		using MeshKey = std::array<uintptr_t, 6>;
		struct RigidMesh
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			std::vector<std::array<float, 3>> positions;
			CasterBounds localBounds;
			std::vector<uint32_t> indices;
			winrt::com_ptr<ID3D12Resource> blas;
			uint32_t lastFrame = 0;
		};
		struct RigidInstance
		{
			std::shared_ptr<RigidMesh> mesh;
			Bone transform;
		};
		std::map<MeshKey, std::shared_ptr<RigidMesh>> moverMeshes;
		std::vector<RigidInstance> movers;
		std::array<std::shared_ptr<CharacterCasterFrame>, 4> moverSlots;
		std::shared_ptr<CharacterCasterFrame> combined;
		uint32_t moverScope = 0, newMoverMeshes = 0;
		GraphicsBackend owner;
		VideoMemoryBudget budget;
		std::array<std::array<std::shared_ptr<CharacterCasterFrame>, 3>, 3> actorSlots;
		std::array<std::shared_ptr<CharacterCasterFrame>, 3> actorFrames;
		std::map<RE::BSGeometry*, std::pair<RE::NiPointer<RE::BSGeometry>, uint32_t>> deformingMeshes;
		std::unordered_set<RE::BSGeometry*> deformingObserved;
		uint32_t deformingScope = 0, deformingObservedFrame = UINT32_MAX;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion;
		uint64_t nextFence = 0;
		uint32_t attemptedFrame = UINT32_MAX, attemptedScope = 0, rejectedParts = 0;
		uint32_t attemptedActorFrame = UINT32_MAX, attemptedActorScope = 0;
		uint32_t moverFrame = UINT32_MAX, refreshedMoverFrame = UINT32_MAX;
		uint64_t moverRevision = 0, attemptedMoverRevision = 0;
		std::vector<const RE::BSGeometry*> seenMovers;
		std::string failure;
	};
}
