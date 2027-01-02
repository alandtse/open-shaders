#pragma once
#include "NativeResourceUpload.h"

#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "AdaptiveWorkloadBudget.h"
#include "CharacterCaptureOrder.h"
#include "CharacterLightReach.h"
#include "CharacterMeshCache.h"
#include "CharacterPartGeometry.h"
#include "CharacterTopologyPolicy.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "NativeCasterBounds.h"
#include "NativeGeometryPolicy.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWorldSpace.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/SkinnedMesh.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	/** @brief Frame-local world-space caster scene with no primary receivers. */
	struct CharacterCasterFrame
	{
		uint32_t frame = UINT32_MAX, scope = 0, parts = 0, vertices = 0, triangles = 0;
		uint64_t allocationBytes = 0, readyValue = 0;
		uint32_t allowedAge = 0, rigidInstances = 0, actorRefits = 0;
		CharacterPartList heldGeometry;
		CasterBounds bounds;
		std::shared_ptr<const CharacterCasterFrame> actorSource, playerSource;
		std::vector<winrt::com_ptr<ID3D12Resource>> rigidResources;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D12Resource> acceleration, bottom, positions, scratch, bind, palette, indices, instance;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		/** @brief Reports whether this frame was submitted for the given frame and scope. */
		bool Submitted(uint32_t expectedFrame, uint32_t expectedScope) const
		{
			return expectedFrame - frame <= allowedAge && scope == expectedScope && acceleration && readyFence &&
			       readyValue != 0 && readyValue != UINT64_MAX && readyFence->GetCompletedValue() != UINT64_MAX;
		}
	};

	/** @brief Captures rigid movers and skinned actors as native character casters. */
	class NativeCharacterCasters
	{
		static winrt::com_ptr<ID3D12Resource> Buffer(ID3D12Device* device, uint64_t bytes,
			D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, const wchar_t* name)
		{
			return Util::CreateNativeResource(device, heap, CD3DX12_RESOURCE_DESC::Buffer(bytes, flags), state, name);
		}
		static winrt::com_ptr<ID3D12Resource> UploadBuffer(ID3D12Device* device, uint64_t bytes, const wchar_t* name)
		{
			return Buffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, name);
		}
		template <class T>
		static winrt::com_ptr<ID3D12Resource> Table(ID3D12Device* device, const std::vector<T>& values, const wchar_t* name)
		{
			auto result = UploadBuffer(device, values.size() * sizeof(T), name);
			UpdateTable(result.get(), values);
			return result;
		}
		static constexpr uint32_t kMaxActors = 24, kMaxParts = 128, kMaxVertices = 262144,
								  kMaxIndices = 786432, kMaxBones = 8192, kMaxPartitions = 64;
		using Vertex = CharacterVertex;
		using Bone = std::array<float, 12>;
		static_assert(sizeof(Vertex) == 44 && sizeof(Bone) == 48);

		struct CachedInfluence
		{
			std::array<uint8_t, 12> packed{};
			std::array<uint32_t, 4> bones{};
			std::array<float, 4> weights{};
			uint8_t acceptedLanes = 0;
			bool initialized = false, valid = false;
		};

		/** @brief Skinned mesh data that stays the same while the bones move; positions are empty when the geometry rewrites them. */
		struct SkinMesh
		{
			std::vector<std::array<float, 3>> positions;
			std::vector<std::array<uint8_t, 12>> influences;
			std::vector<std::vector<uint16_t>> partitions;
			size_t indexCount = 0;
			/** @brief Compares the mesh contents. */
			bool operator==(const SkinMesh&) const = default;
		};
		struct Snapshot;

		struct InfluenceCache
		{
			struct Part
			{
				uintptr_t geometry = 0;
				std::vector<bool> validBones, validVertices;
				std::vector<CachedInfluence> vertices;
				std::vector<CharacterPartitionCache> partitions;
				std::vector<std::array<float, 3>> decodedPositions;
				std::shared_ptr<const SkinMesh> decodedMesh;
				std::shared_ptr<const Snapshot> decodedRigid;
				std::shared_ptr<const CharacterPartGeometry> decoded;
				CasterBounds decodedBounds;
				uint32_t decodedBoneBase = 0;
				size_t indexCount = 0;

				void ClearDecoded()
				{
					decodedPositions.clear();
					decodedMesh.reset();
					decodedRigid.reset();
					decoded.reset();
				}
			};
			std::array<Part, kMaxParts> parts;
			size_t vertexCount = 0, indexCount = 0;

			void ClearTopology(Part& part)
			{
				indexCount -= part.indexCount;
				part.indexCount = 0;
				part.partitions.clear();
				part.validVertices.clear();
				part.ClearDecoded();
			}

			void PrepareTopology(Part& part, uint32_t partitionCount, const std::vector<bool>& valid)
			{
				if (part.partitions.size() == partitionCount && part.validVertices == valid)
					return;
				ClearTopology(part);
				try {
					part.validVertices = valid;
					part.partitions.resize(partitionCount);
				} catch (...) {
					ClearTopology(part);
				}
			}

			void Remember(Part& part, uint32_t ordinal, std::span<const uint16_t> source, std::vector<uint16_t>& validated)
			{
				auto& partition = part.partitions[ordinal];
				const size_t oldCount = partition.source.size();
				if (source.size() > kMaxIndices - (indexCount - oldCount))
					return;
				try {
					CharacterPartitionCache next;
					next.source.assign(source.begin(), source.end());
					next.validated = validated;
					partition = std::move(next);
					indexCount = indexCount - oldCount + source.size();
					part.indexCount = part.indexCount - oldCount + source.size();
				} catch (...) {}
			}

			Part* Prepare(uint32_t ordinal, uintptr_t geometry, size_t count, const std::vector<bool>& validBones)
			{
				if (ordinal >= parts.size())
					return nullptr;
				auto& part = parts[ordinal];
				if (part.geometry == geometry && part.vertices.size() == count && part.validBones == validBones)
					return &part;
				vertexCount -= part.vertices.size();
				ClearTopology(part);
				part = {};
				if (count > kMaxVertices - vertexCount)
					return nullptr;
				try {
					part.validBones = validBones;
					part.vertices.resize(count);
					part.geometry = geometry;
					vertexCount += count;
					return &part;
				} catch (...) {
					part = {};
					return nullptr;
				}
			}

			void Trim(uint32_t usedParts)
			{
				for (size_t i = usedParts; i < parts.size(); ++i) {
					vertexCount -= parts[i].vertices.size();
					ClearTopology(parts[i]);
					parts[i] = {};
				}
			}
		};

		static void DecodeInfluence(CachedInfluence& influence, const uint8_t* data, const std::vector<bool>& validBones)
		{
			std::memcpy(influence.packed.data(), data, influence.packed.size());
			influence.initialized = true;
			influence.valid = false;
			influence.bones = {};
			influence.weights = {};
			influence.acceptedLanes = 0;
			std::array<uint16_t, 4> packedWeights{};
			std::memcpy(packedWeights.data(), data, sizeof(packedWeights));
			const auto* indices = data + sizeof(packedWeights);
			float total = 0;
			for (size_t lane = 0; lane < influence.weights.size(); ++lane) {
				const auto bone = indices[lane];
				const float weight = DirectX::PackedVector::XMConvertHalfToFloat(packedWeights[lane]);
				if (!std::isfinite(weight) || weight <= 0 || bone >= validBones.size() || !validBones[bone])
					continue;
				influence.acceptedLanes |= uint8_t(1u << lane);
				influence.bones[lane] = bone;
				influence.weights[lane] = weight;
				total += weight;
			}
			if (!std::isfinite(total) || total <= 1e-6f)
				return;
			for (auto& weight : influence.weights)
				weight /= total;
			influence.valid = true;
		}

		struct ActorBuildSizing
		{
			uint32_t vertices = 0, indices = 0, bones = 0;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottom{}, top{};
			uint64_t scratchBytes = 0, allocationBytes = 0;
		};

		struct Snapshot
		{
			std::vector<Vertex> vertices;
			std::vector<Bone> bones;
			std::vector<uint32_t> indices;
			uint32_t parts = 0;
		};

		/** @brief Character meshes kept between the captures of one actor group. */
		struct ActorMeshes
		{
			CharacterMeshCache<RE::NiPointer<RE::NiSkinPartition>, SkinMesh> skin;
			CharacterMeshCache<RE::NiPointer<RE::BSGeometry>, Snapshot> rigid;

			/** @brief Starts a capture in both caches. */
			void BeginCapture()
			{
				skin.BeginCapture();
				rigid.BeginCapture();
			}
		};

		/** @brief Decoded parts of one actor group; unchanged parts share their geometry with the previous capture. */
		struct ActorSnapshot
		{
			CharacterPartList geometry;
			std::vector<Bone> bones;
			CasterBounds bounds;
			uint32_t vertexCount = 0, indexCount = 0, parts = 0, rejected = 0, reusedTopology = 0;

			/** @brief Empties the snapshot and keeps its memory for the next capture. */
			void Clear()
			{
				geometry.clear();
				bones.clear();
				bounds = {};
				vertexCount = indexCount = parts = rejected = reusedTopology = 0;
			}

			/** @brief Appends one decoded part and its bones; invalid bones do not count for the bounds. */
			void Add(std::shared_ptr<const CharacterPartGeometry> part, const std::vector<Bone>& partBones,
				const std::vector<bool>& validBones, const CasterBounds& local)
			{
				for (size_t i = 0; i < partBones.size(); ++i)
					if (validBones.empty() || validBones[i])
						bounds.Include(CasterBounds::Transform(local, partBones[i]));
				bones.insert(bones.end(), partBones.begin(), partBones.end());
				vertexCount += uint32_t(part->vertices.size());
				indexCount += uint32_t(part->indices.size());
				geometry.push_back(std::move(part));
				++parts;
			}
		};

		struct SkinPartInput
		{
			uintptr_t geometry = 0;
			std::shared_ptr<const SkinMesh> mesh;
			std::vector<std::array<float, 3>> dynamicPositions;
			std::vector<Bone> bones;
			std::vector<bool> validBones;

			const std::vector<std::array<float, 3>>& Positions() const { return mesh->positions.empty() ? dynamicPositions : mesh->positions; }
			size_t VertexCount() const { return mesh ? mesh->influences.size() : 0; }
			size_t IndexCount() const { return mesh ? mesh->indexCount : 0; }

			/** @brief Bytes copied for this capture; the mesh is shared between captures. */
			size_t Bytes() const
			{
				return dynamicPositions.size() * sizeof(dynamicPositions.front()) + bones.size() * sizeof(Bone) + validBones.size();
			}
		};

		struct RigidPartInput
		{
			std::shared_ptr<const Snapshot> mesh;  // Its bones are those of the capture that read it.
			std::vector<Bone> bones;

			size_t VertexCount() const { return mesh ? mesh->vertices.size() : 0; }
			size_t IndexCount() const { return mesh ? mesh->indices.size() : 0; }
		};

		struct ActorPartInput
		{
			SkinPartInput skin;
			RigidPartInput rigid;

			size_t Bytes() const { return skin.Bytes() + rigid.bones.size() * sizeof(Bone); }
		};

		struct ActorInput
		{
			ActorSnapshot snapshot;
			std::vector<ActorPartInput> pendingParts;
			size_t slot = 0;
			uint32_t interval = 0, rejected = 0, outOfReach = 0;
			bool attempted = false, admitted = false, empty = false;
			std::shared_ptr<CharacterCasterFrame> result;
			std::string failure;
		};

		struct NativeActorBackend
		{
			winrt::com_ptr<ID3D12Device> d3d12Device;
			winrt::com_ptr<ID3D12CommandQueue> commandQueue;
		};

		struct ActorWork
		{
			NativeActorBackend backend;
			std::weak_ptr<DX12::TaskScheduler> scheduler;
			uint32_t frame = 0, scope = 0;
			std::array<ActorInput, 2> inputs;
			std::atomic<uint32_t> readyGroups{ 0 };
			uint32_t harvestedGroups = 0;
			std::atomic<bool> started{ false }, done{ false };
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

		/** @brief Creates an open command list of the queue's own type. */
		static void CreateCommands(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12PipelineState* state, CharacterCasterFrame& out)
		{
			const auto type = queue->GetDesc().Type;
			DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(out.allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, type, out.allocator.get(), state, IID_PPV_ARGS(out.commands.put())));
		}

		template <class T>
		static void UpdateTable(ID3D12Resource* resource, const std::vector<T>& values, size_t first = 0)
		{
			Util::WriteNativeUpload(resource, values.data(), values.size() * sizeof(T), first * sizeof(T));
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

		/** @brief Samples a mesh to check that its transform belongs to the geometry's world bound. */
		static bool RigidInsideBound(const RE::NiBound& bound, const Bone& transform, std::span<const Vertex> vertices)
		{
			const size_t step = std::max<size_t>(1, vertices.size() / 32);
			for (size_t i = 0; i < vertices.size(); i += step) {
				const auto& v = vertices[i].position;
				std::array<float, 3> p{};
				for (uint32_t row = 0; row < 3; ++row)
					p[row] = transform[row * 4] * v[0] + transform[row * 4 + 1] * v[1] + transform[row * 4 + 2] * v[2] + transform[row * 4 + 3];
				if (!InsideBound(bound, p))
					return false;
			}
			return true;
		}

		static bool CaptureRigid(RE::BSGeometry& geometry, Snapshot& out)
		{
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || !runtime.rendererData->rawVertexData ||
				!runtime.rendererData->rawIndexData || out.bones.size() >= kMaxBones)
				return false;
			auto desc = runtime.vertexDesc;
			const auto stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			const size_t count = counts.vertexCount, indexCount = size_t(counts.triangleCount) * 3;
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
				!count || !indexCount || count > 65535 || out.vertices.size() + count > kMaxVertices ||
				out.indices.size() + indexCount > kMaxIndices)
				return false;
			const auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return false;
			std::vector<Vertex> vertices;
			vertices.reserve(count);
			const uint32_t bone = uint32_t(out.bones.size()), base = uint32_t(out.vertices.size());
			for (size_t i = 0; i < count; ++i) {
				Vertex v{ {}, { bone, bone, bone, bone }, { 1, 0, 0, 0 } };
				std::memcpy(v.position.data(), runtime.rendererData->rawVertexData + i * stride, sizeof(v.position));
				if (!Finite(v.position))
					return false;
				vertices.push_back(v);
			}
			if (!RigidInsideBound(geometry.worldBound, transform, vertices))
				return false;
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
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			++out.parts;
			return true;
		}

		/** @brief Copies the parts of a skinned mesh that do not move, leaving out partitions that exceed the index room. */
		static std::shared_ptr<const SkinMesh> ReadSkinMesh(const RE::NiSkinPartition& source, const uint8_t* raw, size_t stride,
			size_t influenceOffset, size_t count, bool readPositions, size_t indexRoom)
		{
			auto mesh = std::make_shared<SkinMesh>();
			if (readPositions)
				mesh->positions.resize(count);
			mesh->influences.resize(count);
			for (size_t i = 0; i < count; ++i) {
				const auto* vertex = raw + i * stride;
				if (readPositions)
					std::memcpy(mesh->positions[i].data(), vertex, sizeof(mesh->positions[i]));
				std::memcpy(mesh->influences[i].data(), vertex + influenceOffset, mesh->influences[i].size());
			}
			mesh->partitions.resize(source.numPartitions);
			for (uint32_t i = 0; i < source.numPartitions; ++i) {
				const auto& part = source.partitions[i];
				if (!part.triangles || part.strips)
					continue;
				const auto* triangles = part.triList ? part.triList :
				                                       (part.buffData ? part.buffData->rawIndexData : nullptr);
				const size_t indexCount = size_t(part.triangles) * 3u;
				if (triangles && indexCount <= indexRoom - mesh->indexCount) {
					mesh->partitions[i].assign(triangles, triangles + indexCount);
					mesh->indexCount += indexCount;
				}
			}
			return mesh;
		}

		/** @brief Captures a rigid actor part, copying its mesh only when it is not kept from an earlier capture. */
		static bool CaptureRigidPart(RE::BSGeometry& geometry, RigidPartInput& out, ActorMeshes& meshes)
		{
			auto* tri = geometry.AsTriShape();
			const auto* data = geometry.GetGeometryRuntimeData().rendererData;
			if (!tri || geometry.AsDynamicTriShape() || !data)
				return false;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = geometry.GetGeometryRuntimeData().vertexDesc;
			const CharacterMeshKey key{ reinterpret_cast<uintptr_t>(data->rawIndexData), reinterpret_cast<uintptr_t>(data->rawVertexData),
				counts.vertexCount, false, counts.triangleCount, desc.GetSize() };
			out.mesh = meshes.rigid.Find(key);
			if (!out.mesh) {
				auto mesh = std::make_shared<Snapshot>();
				if (!CaptureRigid(geometry, *mesh))
					return false;
				out.bones = mesh->bones;
				out.mesh = std::move(mesh);
				meshes.rigid.Store(key, RE::NiPointer<RE::BSGeometry>(&geometry), out.mesh);
				return true;
			}
			const auto transform = Rows(geometry.world);
			if (!Finite(transform) || !RigidInsideBound(geometry.worldBound, transform, out.mesh->vertices))
				return false;
			out.bones.push_back(transform);
			return true;
		}

		static bool CapturePart(RE::BSGeometry* geometry, ActorPartInput& out, ActorMeshes& meshes, const CaptureBudget& room)
		{
			if (!geometry)
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const auto participation = ClassifyGeometryWithRuntime(*geometry, runtime, false, true, UINT32_MAX);
			if (!participation || !participation.receiver || !participation.caster)
				return false;
			const auto* property = runtime.shaderProperty.get();
			if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim))
				return false;
			if (!runtime.skinInstance)
				return CaptureRigidPart(*geometry, out.rigid, meshes);
			const auto* skin = runtime.skinInstance.get();
			const auto* partitions = skin->skinPartition.get();
			auto* skinData = skin->skinData.get();
			const auto authoredBoneCount = skinData ? skinData->GetBoneCount() : 0u;
			if (!partitions || !skinData || !skin->bones || !authoredBoneCount ||
				!skinData->GetBoneDataAddress(0) || !partitions->numPartitions ||
				partitions->numPartitions > kMaxPartitions || partitions->partitions.size() < partitions->numPartitions)
				return false;
			const uint32_t boneCount = std::min<uint32_t>(uint32_t(authoredBoneCount), 256u);
			if (boneCount > room.FreeBones())
				return false;

			const size_t count = partitions->vertexCount;
			if (!count || count > 65535 || count > room.FreeVertices())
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
			std::vector<std::array<float, 3>> dynamicPositions;
			if (auto* dynamic = geometry->AsDynamicTriShape()) {
				dynamicPositions = Util::ReadDynamicPositions(*dynamic);
				if (dynamicPositions.size() < count)
					return false;
				dynamicPositions.resize(count);
			} else if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || offset < 16 || stride < 28) {
				return false;
			}

			std::vector<Bone> bones(boneCount);
			std::vector<bool> validBones(boneCount, false);
			for (uint32_t i = 0; i < boneCount; ++i) {
				if (!skin->bones[i])
					continue;
				const auto transform = skin->bones[i]->world * skinData->GetBoneDataSkinToBone(i);
				bones[i] = Rows(transform);
				validBones[i] = Finite(bones[i]);
			}
			auto& captured = out.skin;
			captured.geometry = reinterpret_cast<uintptr_t>(geometry);
			captured.bones = std::move(bones);
			captured.validBones = std::move(validBones);
			captured.dynamicPositions = std::move(dynamicPositions);
			const CharacterMeshKey key{ reinterpret_cast<uintptr_t>(partitions), reinterpret_cast<uintptr_t>(raw), count, !captured.dynamicPositions.empty() };
			captured.mesh = meshes.skin.Find(key);
			if (!captured.mesh) {
				captured.mesh = ReadSkinMesh(*partitions, raw, stride, offset, count, !key.dynamic, kMaxIndices);
				meshes.skin.Store(key, skin->skinPartition, captured.mesh);
			}
			if (captured.mesh->indexCount > room.FreeIndices())
				captured.mesh = ReadSkinMesh(*partitions, raw, stride, offset, count, !key.dynamic, room.FreeIndices());
			return captured.mesh->indexCount != 0;
		}

		static bool DecodeSkinPart(SkinPartInput& input, ActorSnapshot& out, InfluenceCache& cache)
		{
			const auto& mesh = *input.mesh;
			const auto& positions = input.Positions();
			const auto count = positions.size();
			const uint32_t boneCount = uint32_t(input.bones.size());
			if (out.bones.size() + boneCount > kMaxBones || out.vertexCount + count > kMaxVertices)
				return false;
			const uint32_t boneBase = uint32_t(out.bones.size()), vertexBase = out.vertexCount;
			auto* cached = cache.Prepare(out.parts, input.geometry, count, input.validBones);
			const auto samePartitions = [&] {
				if (!cached || cached->partitions.size() != mesh.partitions.size())
					return false;
				for (size_t i = 0; i < mesh.partitions.size(); ++i)
					if (!cached->partitions[i].Matches(mesh.partitions[i]))
						return false;
				return true;
			};
			if (cached && cached->decoded && cached->decodedMesh && cached->decoded->firstVertex == vertexBase &&
				cached->decodedBoneBase == boneBase && cached->decoded->firstIndex == out.indexCount &&
				cached->decodedPositions == input.dynamicPositions &&
				(cached->decodedMesh == input.mesh || *cached->decodedMesh == mesh)) {
				cached->decodedMesh = input.mesh;
				out.Add(cached->decoded, input.bones, input.validBones, cached->decodedBounds);
				++out.reusedTopology;
				return true;
			}
			CasterBounds localBounds;
			auto decoded = std::make_shared<CharacterPartGeometry>();
			decoded->firstVertex = vertexBase;
			decoded->firstIndex = out.indexCount;
			auto& vertices = decoded->vertices;
			vertices.resize(count);
			std::vector<bool> validVertices(count, false);
			for (size_t i = 0; i < count; ++i) {
				auto& vertex = vertices[i];
				vertex.position = positions[i];
				if (!Finite(vertex.position))
					continue;
				CachedInfluence temporary;
				auto& influence = cached ? cached->vertices[i] : temporary;
				const auto& packed = mesh.influences[i];
				if (!influence.initialized || influence.packed != packed)
					DecodeInfluence(influence, packed.data(), input.validBones);
				vertex.weights = influence.weights;
				for (size_t lane = 0; lane < vertex.weights.size(); ++lane)
					if (influence.acceptedLanes & (1u << lane))
						vertex.bones[lane] = boneBase + influence.bones[lane];
				if (influence.valid) {
					validVertices[i] = true;
					localBounds.IncludePoint(vertex.position);
				}
			}

			if (cached)
				cache.PrepareTopology(*cached, uint32_t(mesh.partitions.size()), validVertices);
			auto& indices = decoded->indices;
			for (uint32_t i = 0; i < mesh.partitions.size(); ++i) {
				const std::span<const uint16_t> source(mesh.partitions[i]);
				if (source.empty() || out.indexCount + indices.size() + source.size() > kMaxIndices)
					continue;
				auto* partition = cached && i < cached->partitions.size() ? &cached->partitions[i] : nullptr;
				if (partition && partition->Matches(source)) {
					for (const auto index : partition->validated)
						indices.push_back(vertexBase + index);
				} else {
					auto validated = ValidateCharacterTriangles(source, validVertices);
					if (partition)
						cache.Remember(*cached, i, source, validated);
					for (const auto index : validated)
						indices.push_back(vertexBase + index);
				}
			}
			if (indices.empty())
				return false;
			out.Add(decoded, input.bones, input.validBones, localBounds);
			if (cached && samePartitions()) {
				cached->decodedBoneBase = boneBase;
				cached->decodedBounds = localBounds;
				cached->decodedPositions = std::move(input.dynamicPositions);
				cached->decodedMesh = input.mesh;
				cached->decodedRigid.reset();
				cached->decoded = std::move(decoded);
			} else if (cached) {
				cached->ClearDecoded();
			}
			return true;
		}

		static bool AppendRigidPart(const RigidPartInput& part, ActorSnapshot& out, InfluenceCache& cache)
		{
			if (!part.mesh || part.mesh->parts != 1 || out.vertexCount + part.VertexCount() > kMaxVertices ||
				out.bones.size() + part.bones.size() > kMaxBones || out.indexCount + part.IndexCount() > kMaxIndices)
				return false;
			const auto boneBase = uint32_t(out.bones.size());
			auto& cached = cache.parts[out.parts];
			if (cached.decoded && cached.decodedRigid == part.mesh && cached.decodedBoneBase == boneBase &&
				cached.decoded->firstVertex == out.vertexCount && cached.decoded->firstIndex == out.indexCount) {
				out.Add(cached.decoded, part.bones, {}, cached.decodedBounds);
				++out.reusedTopology;
				return true;
			}
			auto next = std::make_shared<CharacterPartGeometry>(out.vertexCount, out.indexCount, part.mesh->vertices, part.mesh->indices);
			CasterBounds local;
			for (auto& vertex : next->vertices) {
				local.IncludePoint(vertex.position);
				for (auto& bone : vertex.bones)
					bone += boneBase;
			}
			for (auto& index : next->indices)
				index += out.vertexCount;
			if (!cached.decoded || *cached.decoded != *next) {
				cached.ClearDecoded();
				cached.decoded = std::move(next);
			} else
				++out.reusedTopology;
			cached.decodedRigid = part.mesh;
			cached.decodedBoneBase = boneBase;
			cached.decodedBounds = local;
			out.Add(cached.decoded, part.bones, {}, local);
			return true;
		}

		static void DecodeActorPart(ActorPartInput& part, ActorSnapshot& out, InfluenceCache& cache)
		{
			if (out.parts >= kMaxParts || out.vertexCount >= kMaxVertices)
				return;
			if (part.skin.mesh ? !DecodeSkinPart(part.skin, out, cache) : !AppendRigidPart(part.rigid, out, cache))
				++out.rejected;
		}

		static void DecodeActorParts(ActorInput& input, InfluenceCache& cache)
		{
			ZoneScopedN("DX12::Characters::DecodeParts");
			for (auto& part : input.pendingParts)
				DecodeActorPart(part, input.snapshot, cache);
			input.pendingParts.clear();
		}

		static void Capture(bool playerOnly, InfluenceCache& cache, ActorMeshes& meshes, const CharacterLightReach* lights, ActorInput& input)
		{
			ZoneScopedN("DX12::Characters::EngineCapture");
			auto& result = input.snapshot;
			meshes.BeginCapture();
			constexpr size_t kStagingBytes = size_t(kMaxVertices) * sizeof(Vertex) +
			                                 size_t(kMaxIndices) * sizeof(uint32_t) + size_t(kMaxBones) * sizeof(Bone);
			size_t stagedBytes = 0;
			uint32_t actors = 0;
			auto* player = globals::game::player;
			CaptureBudget budget(kMaxParts, kMaxVertices, kMaxBones, kMaxIndices);
			const auto inReach = [&](RE::Actor& actor) {
				// The root's bound does not follow the limbs of a dead or ragdolled body.
				const auto* root = lights && !actor.IsDead() && !actor.IsInRagdollState() ? actor.Get3D(false) : nullptr;
				if (!root || lights->MayReach({ root->worldBound.center.x, root->worldBound.center.y, root->worldBound.center.z }, root->worldBound.radius))
					return true;
				++input.outOfReach;
				return false;
			};
			const auto captureActor = [&](RE::Actor* actor) {
				if (!actor || actors >= kMaxActors || !budget.Open() || !actor->Is3DLoaded())
					return;
				RE::NiPointer<RE::NiAVObject> root{ actor->Get3D(false) };
				if (!root)
					return;
				++actors;
				Util::ForEachGeometryWhile(root.get(), [&](RE::BSGeometry* geometry) {
					for (auto* node = geometry->parent; node; node = node->parent) {
						if (node->GetAppCulled())
							return true;
					}
					ActorPartInput part;
					if (!CapturePart(geometry, part, meshes, budget) ||
						!budget.Take(part.skin.VertexCount() + part.rigid.VertexCount(),
							part.skin.bones.size() + part.rigid.bones.size(), part.skin.IndexCount() + part.rigid.IndexCount())) {
						++result.rejected;
						return true;
					}
					const auto bytes = part.Bytes();
					if (bytes > kStagingBytes - stagedBytes) {
						DecodeActorParts(input, cache);
						stagedBytes = 0;
					}
					if (bytes > kStagingBytes) {
						DecodeActorPart(part, result, cache);
						return budget.Open();
					}
					stagedBytes += bytes;
					input.pendingParts.push_back(std::move(part));
					return budget.Open();
				});
			};
			if (playerOnly) {
				ZoneScopedN("DX12::Characters::PlayerCapture");
				if (player && inReach(*player))
					captureActor(player);
				TracyPlot("DX12.Characters.PlayerActorsCaptured", int64_t(actors));
			} else {
				ZoneScopedN("DX12::Characters::NPCCapture");
				struct Candidate
				{
					RE::NiPointer<RE::Actor> actor;
					float distance = 0.0f;
				};
				std::vector<Candidate> candidates;
				const auto origin = player ? player->GetPosition() : RE::NiPoint3{};
				Util::ForEachLoadedActor([&](RE::Actor* actor) {
					if (actor && actor != player && actor->Is3DLoaded() && inReach(*actor))
						candidates.push_back({ RE::NiPointer<RE::Actor>(actor), origin.GetSquaredDistance(actor->GetPosition()) });
				});
				KeepNearest(candidates, kMaxActors);
				for (const auto& candidate : candidates) {
					if (!budget.Open())
						break;
					captureActor(candidate.actor.get());
				}
				TracyPlot("DX12.Characters.NPCActorsCaptured", int64_t(actors));
			}
			TracyPlot("DX12.Characters.StagedBytes", int64_t(stagedBytes));
			TracyPlot("DX12.Characters.ActorsOutOfReach", int64_t(input.outOfReach));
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
			winrt::com_ptr<ID3D12Fence> newFence, newMoverFence;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
			DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
			newRoot->SetName(L"NativeLLF::CharacterRoot");
			D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
			pso.pRootSignature = newRoot.get();
			pso.CS = { shader.data(), shader.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
			newPipeline->SetName(L"NativeLLF::CharacterPipeline");
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
			newFence->SetName(L"NativeLLF::CharacterFence");
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newMoverFence.put())));
			newMoverFence->SetName(L"NativeLLF::RigidMoverFence");
			owner = backend;
			root = std::move(newRoot);
			pipeline = std::move(newPipeline);
			completion = std::move(newFence);
			moverCompletion = std::move(newMoverFence);
		}

	public:
		/** @brief Cancels pending actor work and retires GPU resources. */
		~NativeCharacterCasters()
		{
			CancelActorWork();
			combined.reset();
			for (auto& actor : actorFrames)
				actor.reset();
			for (auto& slot : moverSlots)
				if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(moverCompletion.get(), value) });
				}
			for (auto& group : actorSlots)
				for (auto& slot : group)
					if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
						const auto value = slot->readyValue;
						RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
					}
		}

		/** @brief Captures or updates one observed rigid mover for the current frame. */
		void ObserveRigidMover(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope, bool observed = true,
			const GeometryParticipation* observedParticipation = nullptr)
		{
			BeginMoverFrame(frame, scope);
			const auto participation = observedParticipation ? *observedParticipation : ClassifyGeometry(geometry, false);
			if (!participation) {
				if (std::erase_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; }))
					++moverRevision;
				std::erase(seenMovers, &geometry);
				return;
			}
			const uint32_t mask = (participation.receiver ? kDynamicReceiver : 0u) | (participation.caster ? kDynamicCaster : 0u);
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
			auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return;
			auto found = moverMeshes.find(key);
			if (found == moverMeshes.end()) {
				if (!observed || moverMeshes.size() >= kMaxCachedMeshes || newMoverMeshes >= kMaxNewMovers)
					return;
				Snapshot snapshot;
				const auto* property = runtime.shaderProperty.get();
				if (!property || property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) ||
					!CaptureRigid(geometry, snapshot) || snapshot.parts != 1)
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
			auto& mesh = *found->second;
			if (observed) {
				mesh.lastFrame = frame;
				mesh.lastOwnerValidation = frame;
				mesh.ownerEpoch = DX12::WorkloadBudget().ObservationEpoch();
				mesh.parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
				mesh.lastObservedTransform = transform;
				mesh.lastObservedMask = mask;
			}
			const auto& position = geometry.world.translate;
			const float dx = position.x - moverPlayerPosition[0], dy = position.y - moverPlayerPosition[1], dz = position.z - moverPlayerPosition[2];
			const auto interval = moverPlayerValid ? DX12::MoverUpdateInterval(DX12::WorkloadBudget().Stage(), dx * dx + dy * dy + dz * dz) : 1u;
			bool significant = !mesh.hasTransform || mesh.lastMask != mask;
			float displacement = 0.0f;
			for (size_t i = 0; i < transform.size(); ++i) {
				const float delta = transform[i] - mesh.lastTransform[i];
				if (i % 4 == 3)
					displacement += delta * delta;
				else if (std::abs(delta) > 0.05f)
					significant = true;
			}
			significant |= displacement >= DX12::kSignificantMoverUnits * DX12::kSignificantMoverUnits;
			if (!significant && !DX12::UpdateDue(frame, key[0], interval, mesh.lastTransformFrame)) {
				transform = mesh.lastTransform;
				if (mesh.lastSkipFrame != frame) {
					mesh.lastSkipFrame = frame;
					DX12::WorkloadBudget().RecordSkippedMover();
				}
			} else {
				mesh.lastTransform = transform;
				mesh.lastMask = mask;
				mesh.lastTransformFrame = frame;
				mesh.hasTransform = true;
			}
			const auto existing = std::ranges::find_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; });
			if (existing != movers.end()) {
				if (existing->mesh != found->second || existing->transform != transform || existing->mask != mask) {
					*existing = { found->second, transform, mask };
					++moverRevision;
				}
				return;
			}
			seenMovers.push_back(&geometry);
			movers.push_back({ found->second, transform, mask });
			++moverRevision;
		}

		/** @brief Reports whether a mover already validated this frame can skip observation. */
		bool SkipRepeatedMoverObservation(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope,
			const GeometryParticipation& participation)
		{
			if (DX12::WorkloadBudget().Stage() < 6 || !moverPlayerValid || moverScope != scope || moverFrame != frame)
				return false;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || runtime.skinInstance || runtime.alphaProperty || geometry.AsDynamicTriShape())
				return false;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			const MeshKey key{ reinterpret_cast<uintptr_t>(&geometry), reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData), uintptr_t(counts.vertexCount),
				uintptr_t(counts.triangleCount), uintptr_t(desc.GetSize()) };
			const auto found = moverMeshes.find(key);
			if (found == moverMeshes.end())
				return false;
			const auto& mesh = *found->second;
			const uint32_t mask = (participation.receiver ? kDynamicReceiver : 0u) | (participation.caster ? kDynamicCaster : 0u);
			if (mesh.lastFrame != frame || mesh.lastOwnerValidation != frame || mesh.lastObservedMask != mask ||
				mesh.ownerEpoch != DX12::WorkloadBudget().ObservationEpoch() ||
				mesh.parentIdentity != reinterpret_cast<uintptr_t>(geometry.parent) || mesh.lastObservedTransform != Rows(geometry.world))
				return false;
			const auto& position = geometry.world.translate;
			const auto distance = DX12::LightInfluenceDistance(double(position.x) - moverPlayerPosition[0],
				double(position.y) - moverPlayerPosition[1], double(position.z) - moverPlayerPosition[2], 0);
			return !DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::RenderObservation, key[0], frame, frame, distance);
		}

		/** @brief Returns the revision counter for rigid mover changes. */
		uint64_t MoverRevision() const { return moverRevision; }
		/** @brief Returns the revision counter for actor frame changes. */
		uint64_t ActorRevision() const { return actorRevision; }
		/** @brief Reports whether completed actor work awaits harvesting for a scope. */
		bool HasCompletedActorWork(uint32_t scope) const
		{
			return pendingActors && pendingActors->scope == scope &&
			       (pendingActors->readyGroups.load(std::memory_order_acquire) & ~pendingActors->harvestedGroups) != 0;
		}

		/** @brief Reports whether the actors of this frame are still being prepared. */
		bool PreparingActors(uint32_t frame, uint32_t scope) const
		{
			return pendingActors && pendingActors->frame == frame && pendingActors->scope == scope &&
			       !pendingActors->done.load(std::memory_order_acquire);
		}

		/** @brief Resets mover and actor observations. */
		void Reset()
		{
			CancelActorWork();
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
			for (auto& cache : actorInfluences)
				cache.Trim(0);
			actorSnapshots = {};
			actorMeshes = {};
		}
		/** @brief Returns the published character caster frame for a frame and scope. */
		std::shared_ptr<const CharacterCasterFrame> Get(uint32_t frame, uint32_t scope) const
		{
			if (combined && combined->Submitted(frame, scope))
				return combined;
			for (const auto& actor : actorFrames)
				if (actor && actor->Submitted(frame, scope))
					return actor;
			return nullptr;
		}
		/** @brief Returns the last character preparation failure. */
		const std::string& Failure() const { return failure; }
		/** @brief Returns the count of rejected character parts. */
		uint32_t RejectedParts() const { return rejectedParts; }
		/** @brief Returns how many actor groups were published with the pose of their own frame since the start. */
		uint32_t CurrentPoses() const { return currentPoses; }
		/** @brief Returns how many actor groups were published with the pose of an earlier frame since the start. */
		uint32_t EarlierPoses() const { return earlierPoses; }

		/** @brief Submits actor preparation work for the current frame. */
		void PrepareActors(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval, const CharacterLightReach& lights)
		{
			if (!scope || (attemptedActorFrame == frame && attemptedActorScope == scope))
				return;
			HarvestActorWork(scope);
			if (pendingActors)
				return;
			attemptedActorFrame = frame;
			attemptedActorScope = scope;
			rejectedParts = 0;
			for (auto& slot : moverSlots)
				if (slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					slot->actorSource.reset();
					slot->playerSource.reset();
					slot->rigidResources.clear();
				}
			std::array<bool, 2> capture{};
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				const uint32_t interval = group == 0 ? npcInterval : playerInterval;
				const auto& actor = actorFrames[group];
				capture[group] = !(actor && actor->Submitted(frame, scope) && frame - actor->frame < interval);
			}
			if (!capture[0] && !capture[1])
				return;
			std::shared_ptr<ActorWork> work;
			try {
				work = std::make_shared<ActorWork>();
				work->backend = { backend.d3d12Device, backend.commandQueue };
				work->frame = frame;
				work->scope = scope;
			} catch (...) {
				failure = "Character work allocation failed";
				return;
			}
			bool admitted = false;
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				const uint32_t interval = group == 0 ? npcInterval : playerInterval;
				if (capture[group]) {
					CaptureActorInput(backend, group, interval, lights.Usable(frame, scope) ? &lights : nullptr, work->inputs[group]);
					admitted |= work->inputs[group].admitted;
				}
			}
			pendingActors = work;
			if (!admitted) {
				work->readyGroups.store(3u, std::memory_order_release);
				work->done.store(true, std::memory_order_release);
				HarvestActorWork(scope);
				return;
			}
			try {
				if (auto scheduler = DX12::GetTaskScheduler()) {
					work->scheduler = scheduler;
					if (scheduler->TrySubmit(DX12::TaskLane::CharacterPrepare, [owner = this, work] { RunActorWork(owner, work); }))
						return;
				}
			} catch (...) {}
			pendingActors.reset();
			TracyPlot("DX12.Characters.DeferredSubmission", int64_t(1));
		}

		/** @brief Captures rigid movers and prepares actor casters for a frame. */
		void Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval, const CharacterLightReach& lights)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			PrepareActors(backend, frame, scope, npcInterval, playerInterval, lights);
		}

		/** @brief Publishes rigid mover casters for the current frame. */
		void Publish(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval, const CharacterLightReach& lights)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			HarvestActorWork(scope);
			if (attemptedFrame == frame && attemptedScope == scope && attemptedMoverRevision == moverRevision && attemptedActorRevision == actorRevision)
				return;
			PrepareActors(backend, frame, scope, npcInterval, playerInterval, lights);
			HarvestActorWork(scope);
			attemptedFrame = frame;
			attemptedScope = scope;
			attemptedMoverRevision = moverRevision;
			attemptedActorRevision = actorRevision;
			combined.reset();
			for (const auto& actor : actorFrames)
				if (actor && actor->Submitted(frame, scope))
					++(actor->frame == frame ? currentPoses : earlierPoses);
			TracyPlot("DX12.Characters.PendingPreparation", int64_t(pendingActors != nullptr));
			TracyPlot("DX12.Characters.NPCPoseAge", actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? int64_t(frame - actorFrames[0]->frame) : int64_t(-1));
			TracyPlot("DX12.Characters.PlayerPoseAge", actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? int64_t(frame - actorFrames[1]->frame) : int64_t(-1));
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
				moverPlayerValid = false;
				if (const auto* player = globals::game::player) {
					const auto position = player->GetPosition();
					moverPlayerPosition = { position.x, position.y, position.z };
					moverPlayerValid = std::ranges::all_of(moverPlayerPosition, [](float v) { return std::isfinite(v); });
				}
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
			std::unordered_set<const RE::BSGeometry*> observed;
			std::unordered_map<const RE::TESObjectREFR*, const RE::NiAVObject*> ownerRoots;
			for (const auto& [key, mesh] : moverMeshes) {
				if (!mesh || frame - mesh->lastFrame != 1u || !mesh->geometry ||
					!observed.insert(mesh->geometry.get()).second || mesh->geometry->GetAppCulled())
					continue;
				auto& geometry = *mesh->geometry.get();
				if (DX12::WorkloadBudget().Stage() >= 6 && moverPlayerValid && mesh->hasTransform &&
					mesh->ownerEpoch == DX12::WorkloadBudget().ObservationEpoch() && mesh->parentIdentity &&
					mesh->parentIdentity == reinterpret_cast<uintptr_t>(geometry.parent)) {
					const auto pose = Rows(geometry.world);
					const auto& position = geometry.world.translate;
					const auto distance = DX12::LightInfluenceDistance(double(position.x) - moverPlayerPosition[0],
						double(position.y) - moverPlayerPosition[1], double(position.z) - moverPlayerPosition[2], 0);
					bool unchanged = Finite(pose);
					float movement = 0.0f;
					for (size_t i = 0; i < pose.size(); ++i) {
						const float delta = pose[i] - mesh->lastObservedTransform[i];
						if (i % 4 == 3)
							movement += delta * delta;
						else if (std::abs(delta) > 0.05f)
							unchanged = false;
					}
					unchanged &= movement < DX12::kSignificantMoverUnits * DX12::kSignificantMoverUnits;
					if (unchanged && !DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::RigidRefresh, key[0], frame,
										 mesh->lastOwnerValidation, distance)) {
						ObserveRigidMover(geometry, frame, scope, false);
						continue;
					}
				}
				bool read = false;
				auto* reference = Util::FindSceneOwner(&geometry, false, &read);
				if (!read || !reference)
					continue;
				const auto [ownerEntry, inserted] = ownerRoots.try_emplace(reference, nullptr);
				if (inserted && reference->IsDynamicForm() && !reference->IsActor() && reference->Is3DLoaded()) {
					const auto* cell = reference->GetParentCell();
					const bool exterior = cell && cell->IsExteriorCell();
					const auto* world = exterior ? reference->GetWorldspace() : nullptr;
					if (cell && cell->IsAttached() && (!exterior || world) &&
						scope == (world ? world->GetFormID() : cell->GetFormID()))
						ownerEntry->second = reference->Get3D(false);
				}
				const auto* referenceRoot = ownerEntry->second;
				if (!referenceRoot)
					continue;
				const RE::NiAVObject* ancestor = &geometry;
				for (uint32_t depth = 0; ancestor && ancestor != referenceRoot && depth < 16u; ++depth)
					ancestor = ancestor->parent;
				if (ancestor != referenceRoot)
					continue;
				mesh->lastOwnerValidation = frame;
				mesh->ownerEpoch = DX12::WorkloadBudget().ObservationEpoch();
				mesh->parentIdentity = reinterpret_cast<uintptr_t>(geometry.parent);
				ObserveRigidMover(geometry, frame, scope, false);
			}
			TracyPlot("DX12.Characters.MoverOwnerChecks", int64_t(ownerRoots.size()));
			TracyPlot("DX12.Characters.MoverGeometryChecks", int64_t(observed.size()));
		}

		void CaptureActorInput(const GraphicsBackend& backend, uint32_t group, uint32_t interval, const CharacterLightReach* lights, ActorInput& input)
		{
			input.attempted = true;
			input.interval = interval;
			try {
				Initialize(backend);
				if (completion->GetCompletedValue() == UINT64_MAX)
					return;
				auto& slots = actorSlots[group];
				std::shared_ptr<CharacterCasterFrame>* selected = nullptr;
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
					input.failure = "Character caster frame pool busy";
					return;
				}
				input.snapshot = std::move(actorSnapshots[group]);
				input.snapshot.Clear();
				Capture(group == 1u, actorInfluences[group], actorMeshes[group], lights, input);
				input.rejected = input.snapshot.rejected;
				if (input.pendingParts.empty() && !input.snapshot.indexCount) {
					actorInfluences[group].Trim(input.snapshot.parts);
					input.empty = true;
					if (input.rejected || !input.outOfReach)
						input.failure = "No admitted character parts";
					return;
				}
				input.slot = size_t(selected - slots.data());
				input.admitted = true;
			} catch (const std::exception& e) {
				try {
					input.failure = e.what();
				} catch (...) {}
			}
		}

		static void RunActorWork(NativeCharacterCasters* owner, const std::shared_ptr<ActorWork>& work) noexcept
		{
			if (work->started.exchange(true, std::memory_order_acq_rel))
				return;
			for (uint32_t group : { 1u, 0u }) {
				auto& input = work->inputs[group];
				if (input.admitted) {
					try {
						auto& cache = owner->actorInfluences[group];
						DecodeActorParts(input, cache);
						cache.Trim(input.snapshot.parts);
						input.rejected = input.snapshot.rejected;
						if (input.snapshot.indexCount)
							owner->RecordActor(work->backend, work->frame, work->scope, group, input);
						else {
							input.empty = true;
							input.failure = "No admitted character parts";
						}
					} catch (...) {
						try {
							input.failure = "Character native preparation failed";
						} catch (...) {}
					}
				}
				input.pendingParts.clear();
				if (input.admitted)
					owner->actorSnapshots[group] = std::move(input.snapshot);
				work->readyGroups.fetch_or(1u << group, std::memory_order_release);
			}
			work->done.store(true, std::memory_order_release);
			work->done.notify_all();
		}

		void HarvestActorWork(uint32_t scope)
		{
			if (!pendingActors)
				return;
			const auto work = pendingActors;
			const bool done = work->done.load(std::memory_order_acquire);
			const uint32_t ready = work->readyGroups.load(std::memory_order_acquire) & ~work->harvestedGroups;
			if (work->scope == scope) {
				for (uint32_t group = 0; group < work->inputs.size(); ++group) {
					if (!(ready & (1u << group)))
						continue;
					auto& input = work->inputs[group];
					if (!input.attempted)
						continue;
					rejectedParts += input.rejected;
					failure = std::move(input.failure);
					if (input.result || input.empty) {
						actorFrames[group] = std::move(input.result);
						++actorRevision;
					}
				}
			}
			work->harvestedGroups |= ready;
			if (done)
				pendingActors.reset();
		}

		void CancelActorWork()
		{
			if (!pendingActors)
				return;
			auto work = std::move(pendingActors);
			if (work->done.load(std::memory_order_acquire))
				return;
			if (!work->started.exchange(true, std::memory_order_acq_rel)) {
				for (auto& input : work->inputs) {
					input.pendingParts.clear();
					input.snapshot = {};
				}
				work->done.store(true, std::memory_order_release);
				work->done.notify_all();
				if (auto scheduler = work->scheduler.lock())
					scheduler->RecordCancellation(DX12::TaskLane::CharacterPrepare);
			}
			if (!work->done.load(std::memory_order_acquire)) {
				ZoneScopedN("DX12::Characters::WaitForTeardown");
				work->done.wait(false, std::memory_order_acquire);
			}
		}

		struct ActorAccelerationInputs
		{
			D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottomInput{}, topInput{};
			uint32_t vertexCount = 0, indexCount = 0, boneCount = 0;
			uint64_t positionBytes = 0;
		};

		static void BuildActorAccelerationInputs(const ActorSnapshot& snapshot, ActorAccelerationInputs& inputs)
		{
			auto& geometry = inputs.geometry;
			geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geometry.Triangles.VertexCount = snapshot.vertexCount;
			geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometry.Triangles.VertexBuffer.StrideInBytes = 12;
			geometry.Triangles.IndexCount = snapshot.indexCount;
			geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

			auto& bottomInput = inputs.bottomInput;
			bottomInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			bottomInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			bottomInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
			                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			bottomInput.NumDescs = 1;
			bottomInput.pGeometryDescs = &geometry;
			auto& topInput = inputs.topInput;
			topInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			topInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			topInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
			                 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			topInput.NumDescs = 1;
			inputs.vertexCount = snapshot.vertexCount;
			inputs.indexCount = snapshot.indexCount;
			inputs.boneCount = uint32_t(snapshot.bones.size());
			inputs.positionBytes = snapshot.vertexCount * 12ull;
		}

		static void PrepareActorBuildSizing(ID3D12Device5* device, ActorBuildSizing& sizing, const ActorSnapshot& snapshot,
			const ActorAccelerationInputs& inputs)
		{
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			if (sizing.vertices != inputs.vertexCount || sizing.indices != inputs.indexCount || sizing.bones != inputs.boneCount) {
				ActorBuildSizing nextSizing{};
				device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs.bottomInput, &nextSizing.bottom);
				device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs.topInput, &nextSizing.top);
				if (!nextSizing.bottom.ResultDataMaxSizeInBytes || !nextSizing.top.ResultDataMaxSizeInBytes ||
					!nextSizing.bottom.ScratchDataSizeInBytes || !nextSizing.top.ScratchDataSizeInBytes)
					throw std::runtime_error("Character caster AS unsupported");
				nextSizing.scratchBytes = std::max({ nextSizing.bottom.ScratchDataSizeInBytes, nextSizing.top.ScratchDataSizeInBytes,
					nextSizing.bottom.UpdateScratchDataSizeInBytes, nextSizing.top.UpdateScratchDataSizeInBytes });
				const auto add = [&](uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!size || size == UINT64_MAX || size > UINT64_MAX - nextSizing.allocationBytes)
						throw std::runtime_error("Character caster allocation unsupported");
					nextSizing.allocationBytes += size;
				};
				add(nextSizing.bottom.ResultDataMaxSizeInBytes, uav);
				add(nextSizing.top.ResultDataMaxSizeInBytes, uav);
				add(nextSizing.scratchBytes, uav);
				add(inputs.positionBytes, uav);
				add(snapshot.vertexCount * sizeof(Vertex), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.bones.size() * sizeof(Bone), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.indexCount * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
				add(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE);
				nextSizing.vertices = inputs.vertexCount;
				nextSizing.indices = inputs.indexCount;
				nextSizing.bones = inputs.boneCount;
				sizing = nextSizing;
			}
		}

		bool PrepareActorFrameResources(ID3D12Device5* device, ID3D12CommandQueue* queue, uint32_t frame, uint32_t scope, ActorInput& input,
			const ActorAccelerationInputs& inputs, const ActorBuildSizing& sizing,
			std::shared_ptr<CharacterCasterFrame>* selected, std::shared_ptr<CharacterCasterFrame>& next,
			bool& reuse, bool& refit, bool& reusedUnsubmitted)
		{
			auto& snapshot = input.snapshot;
			constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			const auto& bottomInfo = sizing.bottom;
			const auto& topInfo = sizing.top;
			const auto scratchBytes = sizing.scratchBytes;
			const auto required = sizing.allocationBytes;
			const auto fits = [](const auto& resource, uint64_t bytes) {
				return resource && resource->GetDesc().Width >= bytes;
			};
			reuse = *selected && (*selected)->allocator && (*selected)->commands &&
			        fits((*selected)->bottom, bottomInfo.ResultDataMaxSizeInBytes) && fits((*selected)->acceleration, topInfo.ResultDataMaxSizeInBytes) &&
			        fits((*selected)->scratch, scratchBytes) && fits((*selected)->positions, inputs.positionBytes) &&
			        fits((*selected)->bind, snapshot.vertexCount * sizeof(Vertex)) && fits((*selected)->palette, snapshot.bones.size() * sizeof(Bone)) &&
			        fits((*selected)->indices, snapshot.indexCount * sizeof(uint32_t)) && fits((*selected)->instance, sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
			if (!reuse) {
				uint64_t tracked = 0;
				for (const auto& pool : actorSlots)
					for (const auto& slot : pool)
						if (slot)
							tracked += slot->allocationBytes;
				const auto allowance = VideoMemoryBudget::Query(device, tracked);
				if (!allowance.localBudget || required > allowance.effectiveBytes ||
					tracked > allowance.effectiveBytes - required) {
					input.failure = "Character caster DXGI budget deferred";
					return false;
				}
			}

			constexpr uint32_t kMaxActorRefits = 16;
			refit = reuse && bottomInfo.UpdateScratchDataSizeInBytes && topInfo.UpdateScratchDataSizeInBytes &&
			        SameCharacterTopology((*selected)->heldGeometry, snapshot.geometry) &&
			        (*selected)->actorRefits < kMaxActorRefits;
			reusedUnsubmitted = reuse;
			next = reuse ? *selected : std::make_shared<CharacterCasterFrame>();
			next->frame = frame;
			next->scope = scope;
			next->allowedAge = DX12::kMaximumCharacterPoseAge;
			next->parts = snapshot.parts;
			next->vertices = snapshot.vertexCount;
			next->triangles = snapshot.indexCount / 3;
			next->bounds = snapshot.bounds;
			TracyPlot("DX12.Characters.ReusedTopologyParts", int64_t(snapshot.reusedTopology));
			if (!reuse)
				next->allocationBytes = required;
			next->root = root;
			next->pipeline = pipeline;
			next->readyFence = completion;
			if (!reuse) {
				next->bind = UploadBuffer(device, snapshot.vertexCount * sizeof(Vertex), L"NativeLLF::CharacterSkinBind");
				next->palette = Table(device, snapshot.bones, L"NativeLLF::CharacterSkinPalette");
				next->indices = UploadBuffer(device, snapshot.indexCount * sizeof(uint32_t), L"NativeLLF::CharacterSkinIndices");
				const auto buffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, const wchar_t* name) {
					return Buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, state, uav, name);
				};
				next->positions = buffer(inputs.positionBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinPositions");
				next->scratch = buffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinBLASScratch");
				next->bottom = buffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinBLAS");
				next->acceleration = buffer(topInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinTLAS");
			} else {
				UpdateTable(next->palette.get(), snapshot.bones);
			}
			ForEachChangedPart(next->heldGeometry, snapshot.geometry, [&](const CharacterPartGeometry& part) {
				UpdateTable(next->bind.get(), part.vertices, part.firstVertex);
				UpdateTable(next->indices.get(), part.indices, part.firstIndex);
			});
			D3D12_RAYTRACING_INSTANCE_DESC instance{};
			instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
			instance.InstanceMask = kDynamicReceiver | kDynamicCaster;
			instance.AccelerationStructure = next->bottom->GetGPUVirtualAddress();
			if (reuse) {
				DX::ThrowIfFailed(next->allocator->Reset());
				DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), pipeline.get()));
			} else {
				next->instance = Table(device, std::vector{ instance }, L"NativeLLF::CharacterSkinInstance");
				CreateCommands(device, queue, pipeline.get(), *next);
				next->allocator->SetName(L"NativeLLF::CharacterAllocator");
				next->commands->SetName(L"NativeLLF::CharacterCommands");
			}
			return true;
		}

		void RecordActorCommands(const std::shared_ptr<CharacterCasterFrame>& next, ActorAccelerationInputs& inputs,
			bool reuse, bool refit)
		{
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
			inputs.geometry.Triangles.VertexBuffer.StartAddress = next->positions->GetGPUVirtualAddress();
			inputs.geometry.Triangles.IndexBuffer = next->indices->GetGPUVirtualAddress();
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
			build.Inputs = inputs.bottomInput;
			build.DestAccelerationStructureData = next->bottom->GetGPUVirtualAddress();
			if (refit) {
				build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
			}
			build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
			cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
			const std::array barriers{ CD3DX12_RESOURCE_BARRIER::UAV(next->bottom.get()), CD3DX12_RESOURCE_BARRIER::UAV(next->scratch.get()) };
			cmd->ResourceBarrier(UINT(barriers.size()), barriers.data());
			build.Inputs = inputs.topInput;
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
		}

		void RecordActor(const NativeActorBackend& backend, uint32_t frame, uint32_t scope, uint32_t group, ActorInput& input)
		{
			ZoneScopedN("DX12::Characters::NativePrepare");
			auto* selected = &actorSlots[group][input.slot];
			auto& snapshot = input.snapshot;
			bool reusedUnsubmitted = false;
			try {
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device)
					throw std::runtime_error("DXR device unavailable");
				ActorAccelerationInputs inputs{};
				BuildActorAccelerationInputs(snapshot, inputs);
				auto& sizing = actorSizing[group];
				PrepareActorBuildSizing(device.get(), sizing, snapshot, inputs);
				std::shared_ptr<CharacterCasterFrame> next;
				bool reuse = false, refit = false;
				if (!PrepareActorFrameResources(device.get(), backend.commandQueue.get(), frame, scope, input, inputs, sizing, selected, next, reuse, refit, reusedUnsubmitted))
					return;
				RecordActorCommands(next, inputs, reuse, refit);
				next->heldGeometry = snapshot.geometry;
				next->actorRefits = refit ? next->actorRefits + 1u : 0u;
				next->readyValue = UINT64_MAX;
				*selected = next;
				reusedUnsubmitted = false;
				ID3D12CommandList* lists[]{ next->commands.get() };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				next->readyValue = value;
				input.result = std::move(next);
				input.failure.clear();
			} catch (const std::exception& e) {
				if (reusedUnsubmitted && selected)
					selected->reset();
				input.failure = e.what();
			}
		}

		void PublishMovers(const GraphicsBackend& backend, uint32_t frame, uint32_t scope)
		{
			const bool hasMovers = moverFrame == frame && moverScope == scope && !movers.empty();
			const auto npc = actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? actorFrames[0] : nullptr;
			const auto player = actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? actorFrames[1] : nullptr;
			if (!hasMovers && !(npc && player))
				return;
			CS_GPU_PASS("DX12::Characters::PublishMovers");
			std::shared_ptr<CharacterCasterFrame>* attempted = nullptr;
			try {
				Initialize(backend);
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device || moverCompletion->GetCompletedValue() == UINT64_MAX)
					return;
				auto selected = std::ranges::find_if(moverSlots, [](const auto& slot) {
					return !slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue));
				});
				if (selected == moverSlots.end())
					return;
				auto next = *selected ? *selected : std::make_shared<CharacterCasterFrame>();
				attempted = &*selected;
				*attempted = next;
				next->readyValue = 0;
				next->frame = frame;
				next->scope = scope;
				next->allowedAge = 0;
				next->actorSource = npc;
				next->playerSource = player;
				next->parts = (npc ? npc->parts : 0u) + (player ? player->parts : 0u);
				next->vertices = (npc ? npc->vertices : 0u) + (player ? player->vertices : 0u);
				next->triangles = (npc ? npc->triangles : 0u) + (player ? player->triangles : 0u);
				next->rigidResources.clear();
				next->rigidInstances = 0;
				next->bounds = {};
				constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				const auto makeBuffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, const wchar_t* name, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
					const auto flags = heap == D3D12_HEAP_TYPE_DEFAULT ? uav : D3D12_RESOURCE_FLAG_NONE;
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!allocation || allocation == UINT64_MAX || allocation > VideoMemoryBudget::Query(device.get(), 0).effectiveBytes)
						throw std::runtime_error("Rigid caster allocation exceeds DXGI allowance");
					return Buffer(device.get(), bytes, heap, state, flags, name);
				};
				if (!next->allocator) {
					CreateCommands(device.get(), backend.commandQueue.get(), nullptr, *next);
					next->allocator->SetName(L"NativeLLF::RigidMoverAllocator");
					next->commands->SetName(L"NativeLLF::RigidMoverCommands");
				} else {
					DX::ThrowIfFailed(next->allocator->Reset());
					DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), nullptr));
				}
				auto* cmd = next->commands.get();
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				instances.reserve((hasMovers ? movers.size() : 0u) + 2u);
				for (const auto& actor : { npc, player }) {
					if (!actor)
						continue;
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
					instance.InstanceID = UINT(instances.size());
					instance.InstanceMask = kDynamicReceiver | kDynamicCaster;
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
							auto positions = Table(device.get(), mesh.positions, L"NativeLLF::RigidMoverPositions");
							auto indices = Table(device.get(), mesh.indices, L"NativeLLF::RigidMoverIndices");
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
							blas = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::RigidMoverBLAS");
							auto scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::RigidMoverBLASScratch");
							D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
							build.Inputs = input;
							build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
							build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
							next->rigidResources.insert(next->rigidResources.end(), { positions, indices, scratch, blas });
							cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
							built.emplace_back(mover.mesh, blas);
						}
					}
					next->rigidResources.push_back(blas);
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					std::memcpy(instance.Transform, mover.transform.data(), sizeof(instance.Transform));
					instance.InstanceID = UINT(instances.size());
					instance.InstanceMask = mover.mask;
					instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
					instance.AccelerationStructure = blas->GetGPUVirtualAddress();
					instances.push_back(instance);
					next->bounds.Include(CasterBounds::Transform(mesh.localBounds, mover.transform));
					++next->rigidInstances;
				}
				if (!next->rigidInstances && !(npc && player)) {
					DX::ThrowIfFailed(cmd->Close());
					return;
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
				top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				top.NumDescs = kMaxMovers + 2;
				if (!next->acceleration || !next->scratch || !next->instance) {
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
					device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &info);
					if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
						throw std::runtime_error("Rigid TLAS unsupported");
					next->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::RigidMoverTLAS");
					next->scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::RigidMoverTLASScratch");
					next->instance = makeBuffer(uint64_t(kMaxMovers + 2) * sizeof(instances.front()), D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeLLF::RigidMoverInstance", D3D12_HEAP_TYPE_UPLOAD);
				}
				if (!built.empty()) {
					const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
					cmd->ResourceBarrier(1, &barrier);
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
				next->readyFence = moverCompletion;
				next->readyValue = UINT64_MAX;
				ID3D12CommandList* lists[]{ cmd };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextMoverFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(moverCompletion.get(), value));
				next->readyValue = value;
				for (auto& [mesh, blas] : built) {
					mesh->blas = std::move(blas);
					mesh->positions.clear();
					mesh->indices.clear();
				}
				combined = std::move(next);
			} catch (const std::exception& error) {
				// Only the attempted unsubmitted slot is invalidated; submitted work retains its fence ownership.
				if (attempted && *attempted && !(*attempted)->readyValue)
					attempted->reset();
				try {
					failure = error.what();
				} catch (...) {}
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
			uint32_t lastFrame = 0, lastTransformFrame = 0, lastMask = 0, lastSkipFrame = UINT32_MAX;
			Bone lastTransform{}, lastObservedTransform{};
			uint32_t lastOwnerValidation = 0, lastObservedMask = 0;
			uint64_t ownerEpoch = 0;
			uintptr_t parentIdentity = 0;
			bool hasTransform = false;
		};
		struct RigidInstance
		{
			std::shared_ptr<RigidMesh> mesh;
			Bone transform;
			uint32_t mask = kDynamicReceiver | kDynamicCaster;
		};
		std::map<MeshKey, std::shared_ptr<RigidMesh>> moverMeshes;
		std::vector<RigidInstance> movers;
		std::array<std::shared_ptr<CharacterCasterFrame>, 8> moverSlots;
		std::shared_ptr<CharacterCasterFrame> combined;
		uint32_t moverScope = 0, newMoverMeshes = 0;
		std::array<float, 3> moverPlayerPosition{};
		bool moverPlayerValid = false;
		GraphicsBackend owner;
		std::array<std::array<std::shared_ptr<CharacterCasterFrame>, 5>, 2> actorSlots;
		std::array<std::shared_ptr<CharacterCasterFrame>, 2> actorFrames;
		std::array<ActorBuildSizing, 2> actorSizing{};
		std::array<InfluenceCache, 2> actorInfluences{};
		std::array<ActorSnapshot, 2> actorSnapshots{};
		std::array<ActorMeshes, 2> actorMeshes{};  // Engine thread only: a dropped entry can free engine data.
		std::shared_ptr<ActorWork> pendingActors;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion, moverCompletion;
		uint64_t nextFence = 0, nextMoverFence = 0;
		uint32_t attemptedFrame = UINT32_MAX, attemptedScope = 0, rejectedParts = 0, currentPoses = 0, earlierPoses = 0;
		uint32_t attemptedActorFrame = UINT32_MAX, attemptedActorScope = 0;
		uint32_t moverFrame = UINT32_MAX, refreshedMoverFrame = UINT32_MAX;
		uint64_t moverRevision = 0, attemptedMoverRevision = 0;
		uint64_t actorRevision = 0, attemptedActorRevision = 0;
		std::vector<const RE::BSGeometry*> seenMovers;
		std::string failure;
	};
}
