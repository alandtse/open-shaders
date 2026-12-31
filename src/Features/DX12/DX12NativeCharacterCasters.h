#pragma once
#include "NativeResourceUpload.h"

#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "AdaptiveWorkloadBudget.h"
#include "CharacterCaptureOrder.h"
#include "CharacterTopologyPolicy.h"
#include "DX12GpuRetirement.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GlowingSurfaces.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationMaterialCapture.h"
#include "IlluminationReadback.h"
#include "NativeBufferPool.h"
#include "NativeCasterBounds.h"
#include "NativeCasterSource.h"
#include "NativeGeometryPolicy.h"
#include "NativePipelineStartup.h"
#include "RE/B/BSAtomic.h"
#include "RE/B/BSDismemberSkinInstance.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/N/NiSwitchNode.h"
#include "RE/P/PlayerCamera.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWorldSpace.h"
#include "Utils/ActorUtils.h"
#include "Utils/ContentHash.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/Logging.h"
#include "Utils/PerfUtils.h"
#include "Utils/SkinnedMesh.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DX12Native
{
	/** @brief The hit record uses the same buffers as the corresponding dynamic BLAS. */
	struct CharacterSurface
	{
		winrt::com_ptr<ID3D12Resource> renderPositions, renderIndices;
		uint32_t vertexCount = 0;
		std::shared_ptr<const DX12::IlluminationCapture> illumination;
		/** @brief Its glow lights the scene as a lamp. */
		bool lamp = false;
		CasterBounds bounds;
	};

	/** @brief Frame-local world-space actors and rigid movers. */
	struct CharacterCasterFrame
	{
		uint32_t frame = UINT32_MAX, scope = 0, parts = 0, vertices = 0, triangles = 0;
		uint64_t allocationBytes = 0, readyValue = 0;
		uint32_t allowedAge = 0, rigidInstances = 0, refits = 0;
		uint32_t combinedInstances = 0;
		struct PlayerPose
		{
			uintptr_t root = 0;
			RE::NiTransform world{};
		};
		PlayerPose playerPose;
		std::array<float, 12> playerTransform{};
		struct RigidPose
		{
			D3D12_GPU_VIRTUAL_ADDRESS address;
			std::array<float, 12> transform;
			uint32_t mask;
		};
		std::vector<RigidPose> rigidPoses;
		Util::ContentHash::Hash128 bindIdentity{}, paletteIdentity{};
		bool canRefitMovers = false, hasCutout = false, hasTranslucent = false, hasThinSheet = false;
		std::vector<uint32_t> topologyIndices;
		std::vector<CharacterSurface> surfaces;
		std::vector<std::pair<DX12::CasterSource, std::array<float, 12>>> auditedMovers;
		CasterBounds bounds;
		std::shared_ptr<const CharacterCasterFrame> actorSource, playerSource;
		std::vector<winrt::com_ptr<ID3D12Resource>> rigidResources;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D12Resource> acceleration, bottom, positions, scratch, bind, palette, indices, instance;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		/** @brief Whether any instance needs material-aware visibility. */
		[[nodiscard]] bool HasCutout() const { return hasCutout; }
		/** @brief Whether any instance is glass that tints light. */
		[[nodiscard]] bool HasTranslucent() const { return hasTranslucent; }
		[[nodiscard]] bool HasThinSheet() const { return hasThinSheet; }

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
		template <class T>
		static winrt::com_ptr<ID3D12Resource> Table(ID3D12Device* device, const std::vector<T>& values, const wchar_t* name)
		{
			auto result = Buffer(device, values.size() * sizeof(T), D3D12_HEAP_TYPE_UPLOAD,
				D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, name);
			UpdateTable(result.get(), values);
			return result;
		}
		static constexpr uint32_t kMaxActors = 24, kMaxParts = 512, kMaxVertices = 524288,
								  kMaxIndices = 1572864, kMaxBones = 16384, kMaxPartitions = 64;
		static constexpr uint32_t kMaxRefits = 16;
		struct Vertex
		{
			std::array<float, 3> position;
			std::array<uint32_t, 4> bones;
			std::array<float, 4> weights;
		};
		using Bone = std::array<float, 12>;
		static constexpr Bone kIdentityPose{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		static_assert(sizeof(Vertex) == 44 && sizeof(Bone) == 48);

		struct CachedInfluence
		{
			std::array<uint8_t, 12> packed{};
			std::array<uint32_t, 4> bones{};
			std::array<float, 4> weights{};
			uint8_t acceptedLanes = 0;
			bool initialized = false, valid = false;
		};

		struct InfluenceCache
		{
			struct Part
			{
				uintptr_t geometry = 0;
				std::vector<bool> validBones, validVertices;
				std::vector<CachedInfluence> vertices;
				std::vector<CharacterPartitionCache> partitions;
				std::vector<std::array<float, 3>> decodedPositions;
				std::vector<std::array<uint8_t, 12>> decodedInfluences;
				std::vector<Vertex> decodedVertices;
				std::vector<uint32_t> decodedIndices;
				CasterBounds decodedBounds;
				uint32_t decodedVertexBase = 0, decodedBoneBase = 0;
				size_t decodedIndexBase = 0, indexCount = 0;

				bool MoveDecoded(std::vector<std::array<float, 3>>& positions)
				{
					if (decodedPositions == positions)
						return true;
					if (!MoveCharacterVertices(decodedPositions, positions, decodedVertices))
						return false;
					decodedBounds = {};
					for (size_t i = 0; i < decodedPositions.size(); ++i)
						if (validVertices[i])
							decodedBounds.IncludePoint(decodedPositions[i]);
					return true;
				}

				void ClearDecoded()
				{
					decodedPositions.clear();
					decodedInfluences.clear();
					decodedVertices.clear();
					decodedIndices.clear();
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
			struct BoundPart
			{
				uint32_t firstVertex = 0, vertexCount = 0, firstBone = 0, boneCount = 0;
				std::vector<bool> validVertices, validBones;
				CasterBounds local;
				bool hasLocal = false;
			};
			std::vector<Vertex> vertices;
			std::vector<Bone> bones;
			std::vector<uint32_t> indices;
			std::vector<BoundPart> boundParts;
			std::shared_ptr<DX12::IlluminationCapture> illumination;
			uint32_t parts = 0, rejected = 0, reusedTopology = 0;

			CasterBounds Bounds() const
			{
				CasterBounds bounds;
				for (const auto& part : boundParts) {
					auto local = part.local;
					if (!part.hasLocal)
						for (uint32_t i = 0; i < part.vertexCount; ++i)
							if (part.validVertices.empty() || part.validVertices[i])
								local.IncludePoint(vertices[part.firstVertex + i].position);
					for (uint32_t i = 0; i < part.boneCount; ++i)
						if (part.validBones.empty() || part.validBones[i])
							bounds.Include(CasterBounds::Transform(local, bones[part.firstBone + i]));
				}
				return bounds;
			}
		};

		struct SkinStreams
		{
			std::vector<std::array<float, 3>> positions;
			std::vector<std::array<uint8_t, 12>> influences;
			std::vector<std::vector<uint16_t>> partitions;
			std::vector<uint8_t> packedUVs;
			uint32_t attributeStride = sizeof(uint32_t);
		};

		struct SkinPartInput : SkinStreams
		{
			uintptr_t geometry = 0;
			std::vector<Bone> bones;
			std::vector<bool> validBones;
			std::unique_ptr<DX12::IlluminationSource> illumination;
			std::shared_ptr<const SkinStreams> retained;
			Util::ContentHash::Hash128 identity{};
			uint32_t materialFrame = 0;
			uint64_t layout = 0, streamKey = 0;

			const SkinStreams& Streams() const { return retained ? *retained : static_cast<const SkinStreams&>(*this); }

			size_t Bytes() const
			{
				const auto& stream = Streams();
				size_t bytes = stream.positions.size() * sizeof(stream.positions.front()) + stream.influences.size() * sizeof(stream.influences.front()) +
				               bones.size() * sizeof(Bone) + validBones.size() + stream.partitions.size() * sizeof(stream.partitions.front());
				for (const auto& partition : stream.partitions)
					bytes += partition.size() * sizeof(uint16_t);
				return bytes + stream.packedUVs.size() + (illumination ? sizeof(DX12::IlluminationSource) + illumination->material.ExtraBytes() : 0);
			}
		};

		struct RigidMaterialKey
		{
			uintptr_t material = 0;
			uint16_t flags = 0;
			uint8_t threshold = 0;
			uint64_t revision = 0;
			bool operator==(const RigidMaterialKey&) const = default;
		};

		struct BindStreams
		{
			Util::ContentHash::Hash128 identity;
			std::shared_ptr<const SkinStreams> data;
			RigidMaterialKey materialKey{};
			uint64_t layout = 0, streamKey = 0;
			uint32_t materialFrame = 0;
			std::shared_ptr<const DX12::IlluminationSource> material;
		};

		struct ActorPartInput
		{
			SkinPartInput skin;
			Snapshot rigid;
			bool casterOnly = false;

			size_t Bytes() const
			{
				return skin.Bytes() + rigid.vertices.size() * sizeof(Vertex) + rigid.bones.size() * sizeof(Bone) +
				       rigid.indices.size() * sizeof(uint32_t) + (rigid.illumination ? rigid.illumination->Bytes() : 0);
			}
		};

		struct ActorInput
		{
			Snapshot snapshot;
			CharacterCasterFrame::PlayerPose playerPose;
			std::vector<ActorPartInput> pendingParts;
			size_t slot = 0;
			uint32_t interval = 0, rejected = 0;
			bool attempted = false, admitted = false, empty = false, samePose = false;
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
			std::array<ActorInput, kMoverGroups> inputs;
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

		template <class T>
		static void UpdateTable(ID3D12Resource* resource, const std::vector<T>& values)
		{
			Util::WriteNativeUpload(resource, values.data(), values.size() * sizeof(T));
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

		static RigidMaterialKey MaterialKey(const auto& runtime)
		{
			const auto* material = runtime.shaderProperty ? runtime.shaderProperty->material : nullptr;
			RigidMaterialKey key{ reinterpret_cast<uintptr_t>(material) };
			if (runtime.alphaProperty && runtime.alphaProperty->GetAlphaTesting()) {
				key.flags = runtime.alphaProperty->alphaFlags;
				key.threshold = runtime.alphaProperty->alphaThreshold;
			}
			key.revision = DX12::IlluminationMaterialRevision(runtime.shaderProperty.get());
			return key;
		}

		static bool ActivePath(RE::BSGeometry& geometry, const RE::NiAVObject* root, bool checkSwitches)
		{
			constexpr size_t kMaxAncestorDepth = 128;
			size_t depth = 0;
			RE::NiAVObject* child = &geometry;
			while (child != root) {
				auto* node = child->parent;
				if (!node)
					return !root;
				if (node->GetAppCulled())
					return false;
				if (checkSwitches) {
					if (++depth > kMaxAncestorDepth)
						return false;
					if (auto* selector = node->AsSwitchNode()) {
						const auto active = selector->GetSwitchRuntimeData().index;
						const auto& children = node->GetChildren();
						if (active < 0 || size_t(active) >= children.free_idx() || children[uint16_t(active)].get() != child)
							return false;
					}
				}
				child = node;
			}
			return true;
		}

		using MeshKey = std::array<uintptr_t, 6>;
		static MeshKey RigidKey(RE::BSGeometry& geometry, const auto& mesh, const auto& counts, uint32_t stride)
		{
			return { reinterpret_cast<uintptr_t>(&geometry),
				DX12::CasterStreamIdentity(mesh.rawVertexData, mesh.vertexBuffer),
				DX12::CasterStreamIdentity(mesh.rawIndexData, mesh.indexBuffer),
				uintptr_t(counts.vertexCount), uintptr_t(counts.triangleCount), uintptr_t(stride) };
		}

		struct RigidStreams
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::ObjectRefHandle reference;
			MeshKey key;
			bool visible = false;
			std::vector<uint8_t> vertices;
			std::vector<uint16_t> indices;
		};

		static constexpr uint32_t kMaxNewMovers = 8, kMaxCachedMeshes = kMaxMovers, kMoverRetentionFrames = 300;
		static constexpr uint32_t kDiscoveryMeshes = kMaxNewMovers / 2;
		static constexpr size_t kDiscoveryBytes = 2u << 20;
		static constexpr double kDiscoveryUs = 300.0;
		static constexpr size_t kMoverSlots = 8, kIlluminationSpillSlots = 2;
		struct MoverReadbacks
		{
			static constexpr size_t kStreamsPerMesh = 2;
			static constexpr size_t kBatchBytes = 4ull << 20;
			IlluminationReadback readback{ kStreamsPerMesh * kDiscoveryMeshes };
			std::vector<RigidStreams> meshes;
			size_t bytes = 0;

			void Queue(RE::BSGeometry& geometry, RE::ObjectRefHandle handle, const MeshKey& key, bool visible,
				const auto& mesh, const auto& counts, RE::BSGraphics::VertexDesc desc)
			{
				const auto stride = desc.GetSize();
				if (meshes.size() >= kDiscoveryMeshes || !desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) ||
					stride < 16 || stride > 256 || !counts.vertexCount || !counts.triangleCount ||
					counts.vertexCount > UINT16_MAX || counts.triangleCount > UINT16_MAX ||
					std::ranges::contains(meshes, key, &RigidStreams::key))
					return;
				const size_t vertexBytes = size_t(stride) * counts.vertexCount;
				const size_t indexCount = size_t(counts.triangleCount) * 3;
				const size_t cost = vertexBytes + indexCount * sizeof(uint16_t);
				if (cost > kBatchBytes - bytes)
					return;
				auto& item = meshes.emplace_back();
				item.geometry = RE::NiPointer<RE::BSGeometry>(&geometry);
				item.reference = handle;
				item.key = key;
				item.visible = visible;
				item.vertices.resize(vertexBytes);
				item.indices.resize(indexCount);
				const auto mark = readback.Size();
				if (!readback.Snapshot(Util::AsReal(mesh.vertexBuffer), mesh.rawVertexData, item.vertices.data(), vertexBytes) ||
					!readback.Snapshot(Util::AsReal(mesh.indexBuffer), mesh.rawIndexData, item.indices.data(), indexCount * sizeof(uint16_t))) {
					readback.Rollback(mark);
					meshes.pop_back();
					return;
				}
				bytes += cost;
			}
		};

		static auto CaptureRigidSurface(RE::BSGeometry& geometry, const auto& runtime, size_t count, const RigidStreams* capture = nullptr)
		{
			auto desc = runtime.vertexDesc;
			const auto stride = desc.GetSize();
			return DX12::CaptureIlluminationSource(runtime.shaderProperty.get(), desc, runtime.alphaProperty.get(), &geometry).Decode({ capture ? capture->vertices.data() : runtime.rendererData->rawVertexData, count * stride }, stride, true);
		}

		/** @brief Keeps the mesh of a glowing object in model space for the search that turns it into lamps. */
		static std::shared_ptr<const DX12::Shape> CaptureGlow(const Snapshot& snapshot)
		{
			if (!snapshot.illumination || !snapshot.illumination->Glows())
				return nullptr;
			auto shape = std::make_shared<DX12::Shape>();
			shape->positions.reserve(snapshot.vertices.size());
			for (const auto& vertex : snapshot.vertices)
				shape->positions.push_back({ vertex.position[0], vertex.position[1], vertex.position[2] });
			shape->indices = snapshot.indices;
			shape->transform = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
			shape->illumination = snapshot.illumination;
			return shape;
		}

		bool CaptureRigid(RE::BSGeometry& geometry, Snapshot& out, bool captureBounds, const RigidStreams* capture = nullptr)
		{
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || out.bones.size() >= kMaxBones)
				return false;
			auto desc = runtime.vertexDesc;
			const auto stride = desc.GetSize();
			const auto counts = tri->GetTrishapeRuntimeData();
			const size_t count = counts.vertexCount, indexCount = size_t(counts.triangleCount) * 3;
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride < 16 || stride > 256 ||
				!count || !indexCount || count > 65535 || out.vertices.size() + count > kMaxVertices ||
				out.indices.size() + indexCount > kMaxIndices)
				return false;
			const auto* sourceVertices = capture ? capture->vertices.data() : runtime.rendererData->rawVertexData;
			const auto* sourceIndices = capture ? capture->indices.data() : runtime.rendererData->rawIndexData;
			if (!sourceVertices || !sourceIndices || (capture && (capture->vertices.size() != count * stride || capture->indices.size() != indexCount)))
				return false;
			const auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return false;
			std::vector<Vertex> vertices;
			vertices.reserve(count);
			const uint32_t bone = uint32_t(out.bones.size()), base = uint32_t(out.vertices.size());
			for (size_t i = 0; i < count; ++i) {
				Vertex v{ {}, { bone, bone, bone, bone }, { 1, 0, 0, 0 } };
				std::memcpy(v.position.data(), sourceVertices + i * stride, sizeof(v.position));
				if (!Finite(v.position))
					return false;
				vertices.push_back(v);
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
				const auto index = sourceIndices[i];
				if (index >= count)
					return false;
				indices.push_back(base + index);
			}
			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.push_back(transform);
			if (captureBounds)
				out.boundParts.push_back({ base, uint32_t(count), bone, 1u, {}, {} });
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			if (captureIllumination)
				out.illumination = CaptureRigidSurface(geometry, runtime, count, capture);
			++out.parts;
			return true;
		}

		using BindCache = std::unordered_map<uintptr_t, BindStreams>;

		bool CapturePart(RE::BSGeometry* geometry, Snapshot& out, bool mover = false, SkinPartInput* deferred = nullptr,
			const BindCache* prior = nullptr, uint32_t actorID = 0, unsigned interval = 1u, uint64_t visible = UINT64_MAX)
		{
			if (!geometry)
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			auto participation = ClassifyGeometryWithRuntime(*geometry, runtime, false, !mover, UINT32_MAX);
			if (captureIllumination && participation.rejection != GeometryRejection::Blended)
				participation = ExtendIlluminationCoverage(*geometry, participation, UINT32_MAX);
			if (!participation || (!captureIllumination && !mover && (!participation.receiver || !participation.caster)))
				return false;
			const auto* property = runtime.shaderProperty.get();
			if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim))
				return false;
			if (!runtime.skinInstance)
				return !geometry->AsDynamicTriShape() && CaptureRigid(*geometry, out, !mover);
			const auto* skin = runtime.skinInstance.get();
			const auto* partitions = skin->skinPartition.get();
			auto* skinData = skin->skinData.get();
			const auto authoredBoneCount = skinData ? skinData->GetBoneCount() : 0u;
			if (!partitions || !skinData || !skin->bones || !authoredBoneCount ||
				!skinData->GetBoneDataAddress(0) || !partitions->numPartitions ||
				partitions->numPartitions > kMaxPartitions || partitions->partitions.size() < partitions->numPartitions)
				return false;
			const uint32_t boneCount = std::min<uint32_t>(uint32_t(authoredBoneCount), 256u);
			if (out.bones.size() + boneCount > kMaxBones)
				return false;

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
				const auto transform = skin->bones[i]->world * skinData->GetBoneDataSkinToBone(i);
				bones[i] = Rows(transform);
				validBones[i] = Finite(bones[i]);
			}
			SkinPartInput captured;
			captured.geometry = reinterpret_cast<uintptr_t>(geometry);
			captured.bones = std::move(bones);
			captured.validBones = std::move(validBones);
			const bool interleaved = dynamicPositions.empty();
			if (captureIllumination) {
				captured.layout = std::bit_cast<uint64_t>(desc);
				if (interleaved && prior && interval > 1u) {
					const auto old = prior->find(captured.geometry);
					if (old != prior->end() && old->second.material && old->second.layout == captured.layout &&
						old->second.materialKey == MaterialKey(runtime) &&
						!DX12::UpdateDue(attemptedActorFrame, actorID, interval, old->second.materialFrame)) {
						captured.illumination = std::make_unique<DX12::IlluminationSource>(*old->second.material);
						captured.materialFrame = old->second.materialFrame;
					}
				}
				if (!captured.illumination) {
					captured.illumination = std::make_unique<DX12::IlluminationSource>(DX12::CaptureIlluminationSource(property, desc, runtime.alphaProperty.get(), geometry));
					captured.materialFrame = attemptedActorFrame;
				}
			}
			const auto trianglesFor = [&](uint32_t i) -> std::span<const uint16_t> {
				// Apply the same visibility to cache keys and copied index streams.
				static_assert(kMaxPartitions <= 64);
				if (!(visible & (uint64_t{ 1 } << i)))
					return {};
				const auto& part = partitions->partitions[i];
				if (!part.triangles || part.strips)
					return {};
				const auto* triangles = part.triList ? part.triList :
				                                       (part.buffData ? part.buffData->rawIndexData : nullptr);
				const size_t indexCount = size_t(part.triangles) * 3u;
				if (!triangles || indexCount > kMaxIndices)
					return {};
				return { triangles, indexCount };
			};
			if (interleaved && prior && deferred && captured.illumination) {
				const auto layout = std::array<uint64_t, 3>{ std::bit_cast<uint64_t>(desc), captured.illumination->uvOffset, captured.illumination->colorOffset };
				if (interval > 1u) {
					std::array<uintptr_t, 6> inputs{
						reinterpret_cast<uintptr_t>(raw), reinterpret_cast<uintptr_t>(skin),
						reinterpret_cast<uintptr_t>(partitions), actorID, count, uintptr_t(partitions->numPartitions)
					};
					auto key = Util::ContentHash::HashBytes(inputs.data(), sizeof(inputs));
					for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
						const auto triangles = trianglesFor(i);
						const std::array<uintptr_t, 2> part{ reinterpret_cast<uintptr_t>(triangles.data()), triangles.size() };
						key = Util::ContentHash::CombineHashes(key, Util::ContentHash::HashBytes(part.data(), sizeof(part)));
					}
					captured.streamKey = key.low;
					const auto old = prior->find(captured.geometry);
					if (captured.materialFrame != attemptedActorFrame && old != prior->end() &&
					    old->second.streamKey == captured.streamKey && old->second.data) {
						captured.identity = old->second.identity;
						captured.retained = old->second.data;
						*deferred = std::move(captured);
						return true;
					}
				}
				using Util::ContentHash::HashBytes;
				using Util::ContentHash::CombineHashes;
				auto identity = CombineHashes(HashBytes(layout.data(), sizeof(layout)), HashBytes(raw, count * stride));
				for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
					const auto triangles = trianglesFor(i);
					identity = CombineHashes(identity, triangles.empty() ? Util::ContentHash::Hash128{} : HashBytes(triangles.data(), triangles.size_bytes()));
				}
				captured.identity = identity;
				if (const auto found = prior->find(captured.geometry); found != prior->end() && found->second.identity == identity) {
					captured.retained = found->second.data;
					*deferred = std::move(captured);
					return true;
				}
			}
			if (interleaved)
				captured.positions.resize(count);
			else
				captured.positions = std::move(dynamicPositions);
			captured.influences.resize(count);
			if (captured.illumination && captured.illumination->uvOffset <= stride - sizeof(uint32_t)) {
				if (captured.illumination->colorOffset <= stride - sizeof(uint32_t))
					captured.attributeStride += sizeof(uint32_t);
				captured.packedUVs.resize(count * captured.attributeStride);
			}
			for (size_t i = 0; i < count; ++i) {
				const auto* vertex = raw + i * stride;
				if (interleaved)
					std::memcpy(captured.positions[i].data(), vertex, sizeof(captured.positions[i]));
				std::memcpy(captured.influences[i].data(), vertex + offset, captured.influences[i].size());
				if (!captured.packedUVs.empty()) {
					auto* attributes = captured.packedUVs.data() + i * captured.attributeStride;
					std::memcpy(attributes, vertex + captured.illumination->uvOffset, sizeof(uint32_t));
					if (captured.attributeStride > sizeof(uint32_t))
						std::memcpy(attributes + sizeof(uint32_t), vertex + captured.illumination->colorOffset, sizeof(uint32_t));
				}
			}
			captured.partitions.resize(partitions->numPartitions);
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto triangles = trianglesFor(i);
				if (!triangles.empty())
					captured.partitions[i].assign(triangles.begin(), triangles.end());
			}
			if (deferred) {
				if (interleaved && prior)
					captured.retained = std::make_shared<SkinStreams>(std::move(static_cast<SkinStreams&>(captured)));
				*deferred = std::move(captured);
				return true;
			}
			return DecodeSkinPart(captured, out, mover, nullptr);
		}

		static bool DecodeSkinPart(SkinPartInput& input, Snapshot& out, bool mover, InfluenceCache* cache)
		{
			const auto& stream = input.Streams();
			const auto count = stream.positions.size();
			const uint32_t boneCount = uint32_t(input.bones.size());
			if (out.bones.size() + boneCount > kMaxBones || out.vertices.size() + count > kMaxVertices)
				return false;
			const uint32_t boneBase = uint32_t(out.bones.size()), vertexBase = uint32_t(out.vertices.size());
			auto* cached = cache ? cache->Prepare(out.parts, input.geometry, count, input.validBones) : nullptr;
			const size_t indexBase = out.indices.size();
			const auto samePartitions = [&] {
				if (!cached || cached->partitions.size() != stream.partitions.size())
					return false;
				for (size_t i = 0; i < stream.partitions.size(); ++i)
					if (!cached->partitions[i].Matches(stream.partitions[i]))
						return false;
				return true;
			};
			if (cached && !cached->decodedIndices.empty() && cached->decodedVertexBase == vertexBase &&
				cached->decodedBoneBase == boneBase && cached->decodedIndexBase == indexBase &&
				cached->decodedInfluences == stream.influences && samePartitions() && (input.retained ?
					cached->decodedPositions == stream.positions :
					cached->MoveDecoded(input.positions))) {
				out.vertices.insert(out.vertices.end(), cached->decodedVertices.begin(), cached->decodedVertices.end());
				out.bones.insert(out.bones.end(), input.bones.begin(), input.bones.end());
				out.indices.insert(out.indices.end(), cached->decodedIndices.begin(), cached->decodedIndices.end());
				if (!mover)
					out.boundParts.push_back({ vertexBase, uint32_t(count), boneBase, boneCount, cached->validVertices,
						std::move(input.validBones), cached->decodedBounds, true });
				++out.parts;
				++out.reusedTopology;
				return true;
			}
			CasterBounds localBounds;
			std::vector<Vertex> vertices(count);
			std::vector<bool> validVertices(count, false);
			for (size_t i = 0; i < count; ++i) {
				auto& vertex = vertices[i];
				vertex.position = stream.positions[i];
				if (!Finite(vertex.position))
					continue;
				CachedInfluence temporary;
				auto& influence = cached ? cached->vertices[i] : temporary;
				const auto& packed = stream.influences[i];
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
				cache->PrepareTopology(*cached, uint32_t(stream.partitions.size()), validVertices);
			std::vector<uint32_t> indices;
			for (uint32_t i = 0; i < stream.partitions.size(); ++i) {
				const std::span<const uint16_t> source(stream.partitions[i]);
				if (source.empty() || out.indices.size() + indices.size() + source.size() > kMaxIndices)
					continue;
				auto* partition = cached && i < cached->partitions.size() ? &cached->partitions[i] : nullptr;
				if (partition && partition->Matches(source)) {
					for (const auto index : partition->validated)
						indices.push_back(vertexBase + index);
				} else {
					auto validated = ValidateCharacterTriangles(source, validVertices);
					if (partition)
						cache->Remember(*cached, i, source, validated);
					for (const auto index : validated)
						indices.push_back(vertexBase + index);
				}
			}
			if (indices.empty())
				return false;
			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.insert(out.bones.end(), input.bones.begin(), input.bones.end());
			if (!mover)
				out.boundParts.push_back({ vertexBase, uint32_t(count), boneBase, boneCount, std::move(validVertices),
					std::move(input.validBones), localBounds, true });
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			if (cached && samePartitions()) {
				cached->decodedVertexBase = vertexBase;
				cached->decodedBoneBase = boneBase;
				cached->decodedIndexBase = indexBase;
				cached->decodedBounds = localBounds;
				if (input.retained) {
					cached->decodedPositions = stream.positions;
					cached->decodedInfluences = stream.influences;
				} else {
					cached->decodedPositions = std::move(input.positions);
					cached->decodedInfluences = std::move(input.influences);
				}
				cached->decodedVertices = std::move(vertices);
				cached->decodedIndices = std::move(indices);
			} else if (cached) {
				cached->ClearDecoded();
			}
			++out.parts;
			return true;
		}

		static bool AppendRigidPart(Snapshot& part, Snapshot& out)
		{
			if (part.parts != 1 || out.vertices.size() + part.vertices.size() > kMaxVertices ||
				out.bones.size() + part.bones.size() > kMaxBones || out.indices.size() + part.indices.size() > kMaxIndices)
				return false;
			const uint32_t vertexBase = uint32_t(out.vertices.size()), boneBase = uint32_t(out.bones.size());
			for (auto& vertex : part.vertices)
				for (auto& bone : vertex.bones)
					bone += boneBase;
			for (auto& index : part.indices)
				index += vertexBase;
			for (auto& bounds : part.boundParts) {
				bounds.firstVertex += vertexBase;
				bounds.firstBone += boneBase;
				out.boundParts.push_back(std::move(bounds));
			}
			out.vertices.insert(out.vertices.end(), part.vertices.begin(), part.vertices.end());
			out.bones.insert(out.bones.end(), part.bones.begin(), part.bones.end());
			out.indices.insert(out.indices.end(), part.indices.begin(), part.indices.end());
			++out.parts;
			return true;
		}

		static void DecodeActorPart(ActorPartInput& part, Snapshot& out, InfluenceCache& cache)
		{
			if (out.parts >= kMaxParts || out.vertices.size() >= kMaxVertices)
				return;
			const uint32_t firstTriangle = uint32_t(out.indices.size() / 3), firstVertex = uint32_t(out.vertices.size());
			if (!part.skin.Streams().positions.empty() ?
					!DecodeSkinPart(part.skin, out, false, &cache) :
					!AppendRigidPart(part.rigid, out)) {
				++out.rejected;
				return;
			}
			auto surface = std::move(part.rigid.illumination);
			if (part.skin.illumination) {
				const auto& stream = part.skin.Streams();
				part.skin.illumination->uvOffset = 0;
				part.skin.illumination->colorOffset = stream.attributeStride > sizeof(uint32_t) ? uint32_t(sizeof(uint32_t)) : UINT32_MAX;
				surface = part.skin.illumination->Decode(stream.packedUVs, stream.attributeStride, true);
			}
			if (surface) {
				const auto flags = DX12::kIlluminationActorPart | (part.casterOnly ? DX12::kIlluminationCasterOnly : 0u);
				for (auto& material : surface->parts)
					material.flags |= flags;
				if (!out.illumination)
					out.illumination = std::make_shared<DX12::IlluminationCapture>();
				out.illumination->Append(std::move(*surface), firstTriangle, firstVertex, uint32_t(out.vertices.size()) - firstVertex);
			}
		}

		static void DecodeActorParts(ActorInput& input, InfluenceCache& cache)
		{
			ZoneScopedN("DX12::Characters::DecodeParts");
			size_t vertices = 0, bones = 0, indices = 0;
			for (const auto& part : input.pendingParts) {
				vertices += part.skin.Streams().positions.size() + part.rigid.vertices.size();
				bones += part.skin.bones.size() + part.rigid.bones.size();
				indices += part.rigid.indices.size();
				for (const auto& partition : part.skin.Streams().partitions)
					indices += partition.size();
			}
			input.snapshot.vertices.reserve(std::min<size_t>(vertices, kMaxVertices));
			input.snapshot.bones.reserve(std::min<size_t>(bones, kMaxBones));
			input.snapshot.indices.reserve(std::min<size_t>(indices, kMaxIndices));
			for (auto& part : input.pendingParts)
				DecodeActorPart(part, input.snapshot, cache);
			input.pendingParts.clear();
		}

		RE::NiAVObject* ActorVisual(RE::Actor* actor, bool playerOnly) const
		{
			if (!actor || !actor->Is3DLoaded())
				return nullptr;
			const auto* camera = globals::game::playerCamera;
			const bool firstPerson = captureIllumination && playerOnly && camera && camera->IsInFirstPerson();
			auto* visual = actor->Get3D(firstPerson);
			return firstPerson && !visual ? actor->Get3D(false) : visual;
		}

		void Capture(bool playerOnly, ActorInput& input)
		{
			ZoneScopedN("DX12::Characters::EngineCapture");
			auto& result = input.snapshot;
			constexpr size_t kStagingBytes = size_t(kMaxVertices) * sizeof(Vertex) +
			                                 size_t(kMaxIndices) * sizeof(uint32_t) + size_t(kMaxBones) * sizeof(Bone);
			size_t stagedBytes = 0;
			uint32_t actors = 0;
			auto* player = globals::game::player;
			auto& previous = actorStreams[playerOnly ? 1u : 0u];
			BindCache next;
			size_t reused = 0;
			const auto needsMore = [&] { return input.pendingParts.size() < kMaxParts && stagedBytes < kStagingBytes; };
			const auto captureActor = [&](RE::Actor* actor, float distanceSquared) {
				if (actors >= kMaxActors || !needsMore())
					return;
				RE::NiPointer<RE::NiAVObject> actorRoot{ ActorVisual(actor, playerOnly) };
				if (!actorRoot)
					return;
				if (captureIllumination && playerOnly)
					input.playerPose = { reinterpret_cast<uintptr_t>(actorRoot.get()), actorRoot->world };
				++actors;
				const auto interval = captureIllumination && !playerOnly ?
					std::min(DX12::kMaximumCharacterPoseAge, DX12::MoverUpdateInterval(DX12::WorkloadBudget().Stage(), distanceSquared)) : 1u;
				Util::ForEachGeometryWhile(actorRoot.get(), [&](RE::BSGeometry* geometry) {
					if (!ActivePath(*geometry, nullptr, captureIllumination))
						return true;
					ActorPartInput part;
					uint64_t visible = UINT64_MAX;
					if (captureIllumination) {
						const auto& runtime = geometry->GetGeometryRuntimeData();
						const auto* skin = netimmerse_cast<const RE::BSDismemberSkinInstance*>(runtime.skinInstance.get());
						if (skin && skin->skinPartition) {
							const auto& data = skin->GetRuntimeData();
							visible = VisibleSkinPartitions(skin->skinPartition->numPartitions, data.numPartitions, data.partitions);
							if (!visible)
								return true;
						}
						part.casterOnly = runtime.shaderProperty && !runtime.shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kZBufferWrite);
					}
					if (!CapturePart(geometry, part.rigid, false, &part.skin, captureIllumination ? &previous : nullptr,
							interval > 1u ? actor->GetFormID() : 0u, interval, visible)) {
						++result.rejected;
						return true;
					}
					if (part.skin.retained) {
						const auto old = previous.find(part.skin.geometry);
						reused += old != previous.end() && old->second.data == part.skin.retained;
						auto& entry = next[part.skin.geometry];
						entry.identity = part.skin.identity;
						entry.data = part.skin.retained;
						entry.streamKey = part.skin.streamKey;
						if (interval > 1u && part.skin.illumination) {
							entry.materialKey = MaterialKey(geometry->GetGeometryRuntimeData());
							entry.layout = part.skin.layout;
							entry.materialFrame = part.skin.materialFrame;
							entry.material = old != previous.end() && entry.materialFrame != attemptedActorFrame ?
								old->second.material : std::make_shared<const DX12::IlluminationSource>(*part.skin.illumination);
						}
					}
					stagedBytes += part.Bytes();
					input.pendingParts.push_back(std::move(part));
					return needsMore();
				});
			};
			if (playerOnly) {
				ZoneScopedN("DX12::Characters::PlayerCapture");
				captureActor(player, 0.f);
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
					if (actor && actor != player && actor->Is3DLoaded())
						candidates.push_back({ RE::NiPointer<RE::Actor>(actor), origin.GetSquaredDistance(actor->GetPosition()) });
				});
				KeepNearest(candidates, kMaxActors);
				for (const auto& candidate : candidates) {
					if (!needsMore())
						break;
					captureActor(candidate.actor.get(), candidate.distance);
				}
				TracyPlot("DX12.Characters.NPCActorsCaptured", int64_t(actors));
			}
			if (captureIllumination) {
				TracyPlot("DX12.Characters.ReusedBindStreams", int64_t(reused));
				previous.swap(next);
			}
			TracyPlot("DX12.Characters.StagedBytes", int64_t(stagedBytes));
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
			auto program = Startup::AcquireOrBuild(device, Startup::Stage::Skinning, Startup::BuildSkinning);
			winrt::com_ptr<ID3D12Fence> newFence, newMoverFence;
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
			newFence->SetName(L"NativeLLF::CharacterFence");
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newMoverFence.put())));
			newMoverFence->SetName(L"NativeLLF::RigidMoverFence");
			owner = backend;
			root = std::move(program.root);
			pipeline = std::move(program.pipeline);
			completion = std::move(newFence);
			moverCompletion = std::move(newMoverFence);
		}

		const bool captureIllumination;

	public:
		explicit NativeCharacterCasters(bool illumination = false) : captureIllumination(illumination) {}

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
			const GeometryParticipation* observedParticipation = nullptr, RE::ObjectRefHandle reference = {}, const RigidStreams* capture = nullptr)
		{
			BeginMoverFrame(frame, scope);
			auto participation = observedParticipation ? *observedParticipation : ClassifyGeometry(geometry, false);
			if (captureIllumination && !observedParticipation)
				participation = ExtendIlluminationCoverage(geometry, participation, frame, Util::IsInterior());
			const auto mask = DynamicGeometryMask(participation, captureIllumination);
			if (!mask) {
				if (std::erase_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; }))
					++moverRevision;
				std::erase(seenMovers, &geometry);
				return;
			}
			if (!captureIllumination && movers.size() >= kMaxMovers && std::ranges::find(seenMovers, &geometry) == seenMovers.end())
				return;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			const auto* data = runtime.rendererData;
			if (!tri || geometry.AsDynamicTriShape() || runtime.skinInstance || (!captureIllumination && runtime.alphaProperty) || !data)
				return;
			const bool needsReadback = !data->rawVertexData || !data->rawIndexData;
			if (needsReadback && (!captureIllumination || !NeedsWorldReadback(data->rawVertexData, data->rawIndexData, data->vertexBuffer, data->indexBuffer)))
				return;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			const auto key = RigidKey(geometry, *data, counts, desc.GetSize());
			if (capture && capture->key != key)
				return;
			const auto material = captureIllumination ? MaterialKey(runtime) : RigidMaterialKey{};
			auto transform = Rows(geometry.world);
			if (!Finite(transform))
				return;
			auto found = moverMeshes.find(key);
			const bool visible = observedParticipation || (capture && capture->visible);
			if (needsReadback && !capture && (found == moverMeshes.end() || found->second->materialIdentity != material)) {
				if (observed && reference) {
					const auto pending = std::ranges::find(moverReadbacks.meshes, key, &RigidStreams::key);
					if (pending != moverReadbacks.meshes.end())
						pending->visible |= visible;
					else
						queuedReadbacks.Queue(geometry, reference, key, visible, *data, counts, desc);
				}
				return;
			}
			if (found == moverMeshes.end()) {
				if (!observed || newMoverMeshes >= kMaxNewMovers)
					return;
				const auto bytes = size_t(counts.vertexCount) * desc.GetSize() + size_t(counts.triangleCount) * 3u * sizeof(uint16_t);
				if (captureIllumination && !visible && newMoverBytes && newMoverBytes + bytes > kDiscoveryBytes)
					return;
				if (moverMeshes.size() >= kMaxCachedMeshes && (!captureIllumination || !visible))
					return;
				Snapshot snapshot;
				const auto* property = runtime.shaderProperty.get();
				if (!property || property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) ||
					!CaptureRigid(geometry, snapshot, false, capture) || snapshot.parts != 1)
					return;
				if (moverMeshes.size() >= kMaxCachedMeshes && !EvictUnseenMover(frame))
					return;
				auto mesh = std::make_shared<RigidMesh>();
				mesh->geometry = RE::NiPointer<RE::BSGeometry>(&geometry);
				mesh->positions.reserve(snapshot.vertices.size());
				for (const auto& vertex : snapshot.vertices) {
					mesh->positions.push_back(vertex.position);
					mesh->localBounds.IncludePoint(vertex.position);
				}
				if (captureIllumination)
					mesh->SetGlow(CaptureGlow(snapshot));
				mesh->indices = std::move(snapshot.indices);
				if (captureIllumination) {
					mesh->source = { key[0], key[1], key[2], counts.vertexCount, uint32_t(mesh->indices.size()), desc.GetSize(), 0 };
					mesh->materialIdentity = material;
					mesh->surface.vertexCount = uint32_t(mesh->positions.size());
					mesh->surface.illumination = std::move(snapshot.illumination);
				}
				found = moverMeshes.emplace(key, std::move(mesh)).first;
				++newMoverMeshes;
				if (captureIllumination)
					newMoverBytes += bytes;
			}
			auto& mesh = *found->second;
			// Material changes only affect future hit records. Keep the mover's BLAS and transform history.
			if (captureIllumination && mesh.materialIdentity != material) {
				mesh.surface.illumination = CaptureRigidSurface(geometry, runtime, mesh.surface.vertexCount, capture);
				Snapshot snapshot;
				mesh.SetGlow(mesh.surface.illumination->Glows() && CaptureRigid(geometry, snapshot, false, capture) ? CaptureGlow(snapshot) : nullptr);
				mesh.materialIdentity = material;
				++moverRevision;
			}
			if (captureIllumination && observed)
				mesh.reference = reference;
			if (captureIllumination && visible)
				mesh.lastDraw = frame;
			const bool alreadyListed = mesh.lastFrame == frame;
			if (observed || captureIllumination) {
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
			bool significant = !mesh.hasTransform || mesh.lastMask != mask || (captureIllumination && transform != mesh.lastTransform);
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
			const bool indexed = captureIllumination && alreadyListed && mesh.observedSlot < movers.size() &&
			                     movers[mesh.observedSlot].mesh == found->second;
			const auto existing = indexed ? movers.begin() + ptrdiff_t(mesh.observedSlot) :
			                      captureIllumination && !alreadyListed && !observed ? movers.end() :
			                                                                           std::ranges::find_if(movers, [&](const auto& mover) { return mover.mesh->geometry.get() == &geometry; });
			if (existing != movers.end()) {
				if (captureIllumination)
					mesh.observedSlot = size_t(existing - movers.begin());
				if (existing->mesh != found->second || existing->transform != transform || existing->mask != mask) {
					*existing = { found->second, transform, mask };
					++moverRevision;
				}
				return;
			}
			if (movers.size() >= kMaxMovers)
				return;
			if (!captureIllumination)
				seenMovers.push_back(&geometry);
			if (captureIllumination)
				mesh.observedSlot = movers.size();
			movers.push_back({ found->second, transform, mask });
			++moverRevision;
		}

		/** @brief Reports whether a mover already validated this frame can skip observation. */
		bool SkipRepeatedMoverObservation(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope,
			const GeometryParticipation& participation)
		{
			if (moverScope != scope || moverFrame != frame ||
				(captureIllumination ? movers.empty() : DX12::WorkloadBudget().Stage() < 6 || !moverPlayerValid))
				return false;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || !runtime.rendererData || runtime.skinInstance || (!captureIllumination && runtime.alphaProperty) || geometry.AsDynamicTriShape())
				return false;
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			const auto key = RigidKey(geometry, *runtime.rendererData, counts, desc.GetSize());
			const auto found = moverMeshes.find(key);
			if (found == moverMeshes.end())
				return false;
			auto& mesh = *found->second;
			if (captureIllumination && mesh.materialIdentity != MaterialKey(runtime))
				return false;
			const auto mask = DynamicGeometryMask(participation, captureIllumination);
			if (mesh.lastFrame != frame || mesh.lastOwnerValidation != frame || mesh.lastObservedMask != mask ||
				mesh.ownerEpoch != DX12::WorkloadBudget().ObservationEpoch() ||
				mesh.parentIdentity != reinterpret_cast<uintptr_t>(geometry.parent) || mesh.lastObservedTransform != Rows(geometry.world))
				return false;
			if (captureIllumination) {
				mesh.lastDraw = frame;
				return mesh.observedSlot < movers.size() && movers[mesh.observedSlot].mesh == found->second;
			}
			const auto& position = geometry.world.translate;
			const auto distance = DX12::LightInfluenceDistance(double(position.x) - moverPlayerPosition[0],
				double(position.y) - moverPlayerPosition[1], double(position.z) - moverPlayerPosition[2], 0);
			return !DX12::TaskScheduler::AdmitEngineWork(DX12::EngineWork::RenderObservation, key[0], frame, frame, distance);
		}

		/** @brief Returns the revision counter for rigid mover changes. */
		uint64_t MoverRevision() const { return moverRevision; }
		/** @brief Returns the revision counter for actor frame changes. */
		uint64_t ActorRevision() const { return actorRevision; }
		/** @brief Whether this frame has a new player placement still being skinned. */
		[[nodiscard]] bool PendingPlayerMotion(uint32_t frame) const
		{
			constexpr uint32_t kPlayerGroup = 1u;
			if (!pendingActors || pendingActors->frame != frame ||
			    (pendingActors->readyGroups.load(std::memory_order_acquire) & (1u << kPlayerGroup)))
				return false;
			const auto& input = pendingActors->inputs[kPlayerGroup];
			const auto& previous = actorFrames[kPlayerGroup];
			return input.admitted && (!previous || !previous->Submitted(frame, pendingActors->scope) ||
			                          previous->playerPose.root != input.playerPose.root ||
			                          previous->playerPose.world != input.playerPose.world);
		}
		/** @brief Publishes completed actor groups without waiting for unfinished work. */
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
					if (input.result || (actorFrames[group] && ClearActorPose(captureIllumination, input.empty, input.rejected))) {
						actorFrames[group] = std::move(input.result);
						++actorRevision;
					}
				}
			}
			work->harvestedGroups |= ready;
			if (done)
				pendingActors.reset();
		}

		/** @brief Resets mover and actor observations. */
		void Reset()
		{
			CancelActorWork();
			++moverRevision;
			refreshedMoverFrame = UINT32_MAX;
			incompleteSnapshot = false;
			combined.reset();
			actorMask = kMovingGeometry;
			for (auto& actor : actorFrames)
				actor.reset();
			attemptedFrame = attemptedActorFrame = UINT32_MAX;
			attemptedScope = attemptedActorScope = 0;
			moverFrame = UINT32_MAX;
			moverScope = 0;
			movers.clear();
			seenMovers.clear();
			moverMeshes.clear();
			moverReadbacks = {};
			queuedReadbacks = {};
			actorMaterials = {};
			for (auto& streams : actorStreams)
				streams.clear();
			for (auto& cache : actorInfluences)
				cache.Trim(0);
		}
		/** @brief Returns the published character caster frame for a frame and scope. */
		std::shared_ptr<const CharacterCasterFrame> Get(uint32_t frame, uint32_t scope) const
		{
			if (incompleteSnapshot)
				return nullptr;
			if (combined && combined->Submitted(frame, scope))
				return combined;
			// Illumination publishes even a single actor only after checking its root and ray roles.
			if (captureIllumination || actorMask != kMovingGeometry)
				return nullptr;
			for (const auto& actor : actorFrames)
				if (actor && actor->Submitted(frame, scope))
					return actor;
			return nullptr;
		}
		/** @brief Lists the glowing rigid objects of a frame with their current placement. */
		std::vector<GlowingMover> GlowingMovers(uint32_t frame, uint32_t scope) const
		{
			std::vector<GlowingMover> result;
			if (moverFrame == frame && moverScope == scope)
				for (const auto& mover : movers)
					if (mover.mesh->glow)
						result.push_back({ mover.mesh->glow, mover.transform });
			return result;
		}
		/** @brief Returns the last character preparation failure. */
		const std::string& Failure() const { return failure; }
		/** @brief Returns the count of rejected character parts. */
		uint32_t RejectedParts() const { return rejectedParts; }

		/** @brief Submits actor preparation work for the current frame. */
		void PrepareActors(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval)
		{
			if (captureIllumination && !pipeline && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Skinning))
				return;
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
					slot->surfaces.clear();
				}
			std::array<bool, kMoverGroups> capture{};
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
				Util::StoreFailure(failure, "Character work allocation failed");
				return;
			}
			bool admitted = false;
			for (uint32_t group = 0; group < actorFrames.size(); ++group) {
				const uint32_t interval = group == 0 ? npcInterval : playerInterval;
				if (capture[group]) {
					CaptureActorInput(backend, group, interval, work->inputs[group]);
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

		[[nodiscard]] bool IncompleteSnapshot() const noexcept { return incompleteSnapshot; }

		void PrepareEmitters(uint32_t frame, uint32_t scope, const DX12::Grid& placed)
		{
			if (!captureIllumination || !scope)
				return;
			RefreshKnownMovers(frame, scope);
			DiscoverPlacedMovers(placed, frame, scope);
			std::erase_if(moverMeshes, [&](const auto& entry) { return frame - entry.second->lastFrame > kMoverRetentionFrames; });
		}

		/** @brief Captures rigid movers and prepares actor casters for a frame. */
		void Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval,
			const DX12::Grid* placed = nullptr)
		{
			if (!scope)
				return;
			RefreshKnownMovers(frame, scope);
			PrepareActors(backend, frame, scope, npcInterval, playerInterval);
			if (captureIllumination && placed)
				DiscoverPlacedMovers(*placed, frame, scope);
		}

		/** @brief Publishes rigid mover casters for the current frame. */
		void Publish(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, uint32_t npcInterval, uint32_t playerInterval,
			bool auditMovers, uint32_t requestedActorMask)
		{
			if (!scope)
				return;
			if (actorMask != requestedActorMask) {
				actorMask = requestedActorMask;
				combined.reset();
				++actorRevision;
			}
			RefreshKnownMovers(frame, scope);
			HarvestActorWork(scope);
			if (captureIllumination && !pipeline && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Skinning)) {
				incompleteSnapshot = true;
				return;
			}
			if (attemptedFrame == frame && attemptedScope == scope && attemptedMoverRevision == moverRevision && attemptedActorRevision == actorRevision)
				return;
			PrepareActors(backend, frame, scope, npcInterval, playerInterval);
			HarvestActorWork(scope);
			attemptedFrame = frame;
			attemptedScope = scope;
			attemptedMoverRevision = moverRevision;
			attemptedActorRevision = actorRevision;
			TracyPlot("DX12.Characters.PendingPreparation", int64_t(pendingActors != nullptr));
			TracyPlot("DX12.Characters.NPCPoseAge", actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? int64_t(frame - actorFrames[0]->frame) : int64_t(-1));
			TracyPlot("DX12.Characters.PlayerPoseAge", actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? int64_t(frame - actorFrames[1]->frame) : int64_t(-1));
			PublishMovers(backend, frame, scope, auditMovers);
			std::erase_if(moverMeshes, [&](const auto& entry) { return frame - entry.second->lastFrame > kMoverRetentionFrames; });
		}

	private:
		bool EvictUnseenMover(uint32_t frame)
		{
			const auto age = [frame](const auto& entry) {
				const auto& mesh = *entry.second;
				return mesh.lastDraw == UINT32_MAX ? UINT32_MAX : frame - mesh.lastDraw;
			};
			auto victim = std::ranges::max_element(moverMeshes, {}, age);
			if (victim == moverMeshes.end() || age(*victim) <= 1u)
				return false;
			if (std::erase_if(movers, [&](const auto& mover) { return mover.mesh == victim->second; }))
				++moverRevision;
			moverMeshes.erase(victim);
			return true;
		}

		static RE::NiAVObject* MoverRoot(RE::TESObjectREFR& reference, uint32_t scope)
		{
			if (reference.IsDeleted() || reference.IsDisabled() || reference.IsActor() || !reference.Is3DLoaded() ||
				(!reference.IsDynamicForm() && !IsPlacedMover(reference.GetBaseObject())))
				return nullptr;
			const auto* cell = reference.GetParentCell();
			if (!cell || !cell->IsAttached())
				return nullptr;
			const auto* world = cell->IsExteriorCell() ? reference.GetWorldspace() : nullptr;
			if ((cell->IsExteriorCell() && !world) || scope != (world ? world->GetFormID() : cell->GetFormID()))
				return nullptr;
			return reference.Get3D(false);
		}

		void DiscoverPlacedMovers(const DX12::Grid& grid, uint32_t frame, uint32_t scope)
		{
			ZoneScopedN("DX12::Characters::PlacedMovers");
			constexpr size_t kOwnersPerFrame = 24;
			constexpr size_t kShapesPerFrame = 128;
			if (!moverReadbacks.meshes.empty()) {
				if (!globals::d3d::context || !moverReadbacks.readback.Ready(globals::d3d::context, moverReadbacks.meshes))
					return;
				for (const auto& item : moverReadbacks.meshes) {
					auto ref = item.reference.get();
					auto* moverRoot = ref ? MoverRoot(*ref, scope) : nullptr;
					if (moverRoot && ActivePath(*item.geometry, moverRoot, true))
						ObserveRigidMover(*item.geometry, frame, scope, true, nullptr, item.reference, &item);
				}
				moverReadbacks = {};
			}
			const auto started = Util::GetQpcTicks();
			size_t shapes = 0;
			const auto more = [&] {
				return newMoverMeshes < kDiscoveryMeshes && shapes < kShapesPerFrame && moverMeshes.size() < kMaxCachedMeshes &&
				       newMoverBytes < kDiscoveryBytes && Util::QpcElapsedUs(started, Util::GetQpcTicks(), Util::GetQpcFrequency()) < kDiscoveryUs;
			};
			const auto discover = [&](const RE::ObjectRefHandle& handle) {
				auto ref = handle.get();
				RE::NiPointer<RE::NiAVObject> moverRoot{ ref ? MoverRoot(*ref, scope) : nullptr };
				if (moverRoot && !moverRoot->GetAppCulled()) {
					Util::ForEachGeometryWhile(moverRoot.get(), [&](RE::BSGeometry* geometry) {
						++shapes;
						if (geometry && !geometry->GetAppCulled() && ActivePath(*geometry, moverRoot.get(), true))
							ObserveRigidMover(*geometry, frame, scope, true, nullptr, handle);
						return more();
					});
				}
				return more();
			};
			if (more())
				VisitPlacedMovers(grid.resident, placedCursor, kOwnersPerFrame, discover);
			if (!queuedReadbacks.meshes.empty()) {
				CS_GPU_PASS("DX12::Characters::MoverReadback");
				if (globals::d3d::device && globals::d3d::context &&
					queuedReadbacks.readback.Stage(globals::d3d::device, globals::d3d::context, "RaytracedIllumination::MoverReadback"))
					moverReadbacks = std::move(queuedReadbacks);
				queuedReadbacks = {};
			}
			TracyPlot("DX12.Characters.MoverReadbacks", int64_t(moverReadbacks.meshes.size()));
			TracyPlot("DX12.Characters.PlacedMeshes", int64_t(newMoverMeshes));
		}

		void BeginMoverFrame(uint32_t frame, uint32_t scope)
		{
			if (moverScope != scope) {
				moverMeshes.clear();
				moverReadbacks = {};
				queuedReadbacks = {};
				placedCursor = 0;
				moverScope = scope;
				moverFrame = refreshedMoverFrame = UINT32_MAX;
			}
			if (moverFrame != frame) {
				movers.clear();
				seenMovers.clear();
				for (const auto& [key, mesh] : moverMeshes) {
					mesh->lastFrame = ResumeObservation(mesh->lastFrame, moverFrame, frame);
					mesh->lastDraw = ResumeObservation(mesh->lastDraw, moverFrame, frame);
				}
				moverFrame = frame;
				moverPlayerValid = false;
				if (const auto* player = globals::game::player) {
					const auto position = player->GetPosition();
					moverPlayerPosition = { position.x, position.y, position.z };
					moverPlayerValid = std::ranges::all_of(moverPlayerPosition, [](float v) { return std::isfinite(v); });
				}
				newMoverMeshes = 0;
				newMoverBytes = 0;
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
				if (captureIllumination) {
					auto ref = mesh->reference.get();
					if (!ref)
						continue;
					const auto [ownerEntry, inserted] = ownerRoots.try_emplace(ref.get(), nullptr);
					if (inserted)
						ownerEntry->second = MoverRoot(*ref, scope);
					if (ownerEntry->second && ActivePath(geometry, ownerEntry->second, true))
						ObserveRigidMover(geometry, frame, scope, false);
					continue;
				}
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

		void CaptureActorInput(const GraphicsBackend& backend, uint32_t group, uint32_t interval, ActorInput& input)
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
				Capture(group == 1u, input);
				input.rejected = input.snapshot.rejected;
				if (input.pendingParts.empty() && (input.snapshot.vertices.empty() || input.snapshot.indices.empty())) {
					actorInfluences[group].Trim(input.snapshot.parts);
					input.empty = true;
					input.failure = "No admitted character parts";
					return;
				}
				input.slot = size_t(selected - slots.data());
				input.admitted = true;
			} catch (const std::exception& e) {
				Util::StoreFailure(input.failure, e.what());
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
						if (!input.snapshot.vertices.empty() && !input.snapshot.indices.empty())
							owner->RecordActor(work->backend, work->frame, work->scope, group, input);
						else {
							input.empty = true;
							input.failure = "No admitted character parts";
						}
					} catch (...) {
						Util::StoreFailure(input.failure, "Character native preparation failed");
					}
				}
				input.pendingParts.clear();
				input.snapshot = {};
				work->readyGroups.fetch_or(1u << group, std::memory_order_release);
			}
			work->done.store(true, std::memory_order_release);
			work->done.notify_all();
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

		static void BuildActorAccelerationInputs(const Snapshot& snapshot, ActorAccelerationInputs& inputs)
		{
			auto& geometry = inputs.geometry;
			geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geometry.Triangles.VertexCount = UINT(snapshot.vertices.size());
			geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometry.Triangles.VertexBuffer.StrideInBytes = 12;
			geometry.Triangles.IndexCount = UINT(snapshot.indices.size());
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
			inputs.vertexCount = uint32_t(snapshot.vertices.size());
			inputs.indexCount = uint32_t(snapshot.indices.size());
			inputs.boneCount = uint32_t(snapshot.bones.size());
			inputs.positionBytes = snapshot.vertices.size() * 12ull;
		}

		static void PrepareActorBuildSizing(ID3D12Device5* device, ActorBuildSizing& sizing, const Snapshot& snapshot,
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
				add(snapshot.vertices.size() * sizeof(Vertex), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.bones.size() * sizeof(Bone), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.indices.size() * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
				add(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE);
				nextSizing.vertices = inputs.vertexCount;
				nextSizing.indices = inputs.indexCount;
				nextSizing.bones = inputs.boneCount;
				sizing = nextSizing;
			}
		}

		bool PrepareActorFrameResources(ID3D12Device5* device, uint32_t frame, uint32_t scope, ActorInput& input,
			const ActorAccelerationInputs& inputs, const ActorBuildSizing& sizing,
			std::shared_ptr<CharacterCasterFrame>* selected, std::shared_ptr<CharacterCasterFrame>& next,
			bool& reuse, bool& refit, bool& reusedUnsubmitted, uint32_t group)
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
			        fits((*selected)->bind, snapshot.vertices.size() * sizeof(Vertex)) && fits((*selected)->palette, snapshot.bones.size() * sizeof(Bone)) &&
			        fits((*selected)->indices, snapshot.indices.size() * sizeof(uint32_t)) && fits((*selected)->instance, sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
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

			const auto limit = captureIllumination ? kMaxRefits - uint32_t((group + input.slot) % kMoverGroups) : kMaxRefits;
			refit = reuse && bottomInfo.UpdateScratchDataSizeInBytes && topInfo.UpdateScratchDataSizeInBytes &&
			        (*selected)->vertices == snapshot.vertices.size() && (*selected)->topologyIndices == snapshot.indices &&
			        (*selected)->refits < limit;
			reusedUnsubmitted = reuse;
			next = reuse ? *selected : std::make_shared<CharacterCasterFrame>();
			next->frame = frame;
			next->scope = scope;
			next->allowedAge = DX12::kMaximumCharacterPoseAge;
			next->playerPose = input.playerPose;
			next->parts = snapshot.parts;
			next->vertices = uint32_t(snapshot.vertices.size());
			next->triangles = uint32_t(snapshot.indices.size() / 3);
			next->bounds = snapshot.Bounds();
			TracyPlot("DX12.Characters.ReusedTopologyParts", int64_t(snapshot.reusedTopology));
			if (!reuse)
				next->allocationBytes = required;
			next->root = root;
			next->pipeline = pipeline;
			next->readyFence = completion;
			const auto bind = captureIllumination ? Util::ContentHash::HashBytes(snapshot.vertices.data(), snapshot.vertices.size() * sizeof(Vertex)) : Util::ContentHash::Hash128{};
			const auto palette = captureIllumination ? Util::ContentHash::HashBytes(snapshot.bones.data(), snapshot.bones.size() * sizeof(Bone)) : Util::ContentHash::Hash128{};
			const bool writeBind = !captureIllumination || !reuse || next->bindIdentity != bind;
			const bool writePalette = !captureIllumination || !reuse || next->paletteIdentity != palette;
			if (captureIllumination) {
				TracyPlot("DX12.Characters.BindUploadBytes", int64_t(writeBind ? snapshot.vertices.size() * sizeof(Vertex) : 0));
				next->bindIdentity = bind;
				next->paletteIdentity = palette;
			}
			if (!reuse) {
				next->bind = Table(device, snapshot.vertices, L"NativeLLF::CharacterSkinBind");
				next->palette = Table(device, snapshot.bones, L"NativeLLF::CharacterSkinPalette");
				next->indices = Table(device, snapshot.indices, L"NativeLLF::CharacterSkinIndices");
				const auto buffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state, const wchar_t* name) {
					return Buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, state, uav, name);
				};
				next->positions = buffer(inputs.positionBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinPositions");
				next->scratch = buffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::CharacterSkinBLASScratch");
				next->bottom = buffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinBLAS");
				next->acceleration = buffer(topInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::CharacterSkinTLAS");
			} else {
				if (writeBind)
					UpdateTable(next->bind.get(), snapshot.vertices);
				if (writePalette)
					UpdateTable(next->palette.get(), snapshot.bones);
				if (next->topologyIndices != snapshot.indices)
					UpdateTable(next->indices.get(), snapshot.indices);
			}
			D3D12_RAYTRACING_INSTANCE_DESC instance{};
			instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
			instance.InstanceMask = kDynamicReceiver | kDynamicCaster;
			const bool cutout = snapshot.illumination && snapshot.illumination->HasCutout();
			if (cutout)
				instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
			instance.AccelerationStructure = next->bottom->GetGPUVirtualAddress();
			if (reuse) {
				input.samePose = captureIllumination && !writeBind && !writePalette && cutout == next->hasCutout &&
				                 next->topologyIndices == snapshot.indices && next->readyValue && next->readyValue != UINT64_MAX;
				if (input.samePose)
					return true;
				if (cutout != next->hasCutout)
					Util::WriteNativeUpload(next->instance.get(), &instance, sizeof(instance));
				DX::ThrowIfFailed(next->allocator->Reset());
				DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), pipeline.get()));
			} else {
				next->instance = Table(device, std::vector{ instance }, L"NativeLLF::CharacterSkinInstance");
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
				next->allocator->SetName(L"NativeLLF::CharacterAllocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
				next->commands->SetName(L"NativeLLF::CharacterCommands");
			}
			next->hasCutout = cutout;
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
				if (!PrepareActorFrameResources(device.get(), frame, scope, input, inputs, sizing, selected, next, reuse, refit, reusedUnsubmitted, group))
					return;
				if (captureIllumination) {
					auto previous = actorMaterials[group].lock();
					if (!previous || !snapshot.illumination || !previous->SameMovingSurface(*snapshot.illumination))
						previous = std::move(snapshot.illumination);
					actorMaterials[group] = previous;
					next->hasThinSheet = previous && previous->HasThinSheet();
					next->surfaces.clear();
					next->surfaces.push_back({ next->positions, next->indices, inputs.vertexCount, std::move(previous), false, next->bounds });
				}
				if (captureIllumination)
					TracyPlot("DX12.Characters.SamePose", int64_t(input.samePose));
				if (input.samePose) {
					input.result = std::move(next);
					input.failure.clear();
					return;
				}
				RecordActorCommands(next, inputs, reuse, refit);
				if (captureIllumination)
					TracyPlot("DX12.Characters.ActorRefit", int64_t(refit));
				next->readyValue = UINT64_MAX;
				*selected = next;
				if (!refit)
					next->topologyIndices = std::move(snapshot.indices);
				next->refits = refit ? next->refits + 1u : 0u;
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
				Util::StoreFailure(input.failure, e.what());
			}
		}

		template <class T>
		winrt::com_ptr<ID3D12Resource> PooledTable(ID3D12Device* device, const std::vector<T>& values, const wchar_t* name)
		{
			auto result = moverUploadPool.Create(device, values.size() * sizeof(T), D3D12_RESOURCE_STATE_GENERIC_READ,
				D3D12_RESOURCE_FLAG_NONE, name);
			UpdateTable(result.get(), values);
			return result;
		}

		bool PlayerPlacement(const CharacterCasterFrame::PlayerPose& pose, Bone& placement) const
		{
			RE::NiPointer<RE::NiAVObject> visual{ ActorVisual(globals::game::player, true) };
			if (!visual || reinterpret_cast<uintptr_t>(visual.get()) != pose.root)
				return false;
			const auto current = visual->world;
			if (!(current.scale > 0) || !(pose.world.scale > 0) || !Finite(Rows(current)) || !Finite(Rows(pose.world)))
				return false;
			// The worker skins in capture-time world space, while primary rays use the current camera.
			if (current != pose.world)
				placement = Rows(current * pose.world.Invert());
			return Finite(placement);
		}

		void PublishMovers(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, bool auditMovers)
		{
			const bool hasMovers = moverFrame == frame && moverScope == scope && !movers.empty();
			const auto npc = actorMask && actorFrames[0] && actorFrames[0]->Submitted(frame, scope) ? actorFrames[0] : nullptr;
			auto player = actorMask && actorFrames[1] && actorFrames[1]->Submitted(frame, scope) ? actorFrames[1] : nullptr;
			auto playerTransform = kIdentityPose;
			if (captureIllumination && player && !PlayerPlacement(player->playerPose, playerTransform)) {
				player.reset();
				playerTransform = kIdentityPose;
			}
			const bool moved = playerTransform != kIdentityPose;
			incompleteSnapshot = false;
			const bool combineActors = NeedsCombinedActors(bool(npc), bool(player), actorMask, moved);
			if (!hasMovers && !combineActors) {
				combined = captureIllumination ? (npc ? npc : player) : nullptr;
				return;
			}
			if (captureIllumination && combined && !auditMovers && combined->Submitted(frame, scope) &&
			    combined->actorSource == npc && combined->playerSource == player &&
			    combined->playerTransform == playerTransform && combined->rigidPoses.size() == movers.size()) {
				const size_t offset = size_t(bool(npc)) + size_t(bool(player));
				bool unchanged = true;
				for (size_t i = 0; i < movers.size(); ++i) {
					const auto& pose = combined->rigidPoses[i];
					const auto& surface = combined->surfaces[offset + i];
					const auto& mover = movers[i];
					if (!mover.mesh->blas || mover.mesh->blas->GetGPUVirtualAddress() != pose.address ||
					    pose.transform != mover.transform || pose.mask != mover.mask ||
					    surface.illumination != mover.mesh->surface.illumination || surface.lamp != mover.mesh->surface.lamp) {
						unchanged = false;
						break;
					}
				}
				if (unchanged) {
					TracyPlot("DX12.Characters.ReusedMovers", int64_t(1));
					return;
				}
			}
			combined.reset();
			incompleteSnapshot = captureIllumination;
			if (captureIllumination)
				TracyPlot("DX12.Characters.ReusedMovers", int64_t(0));
			CS_GPU_PASS("DX12::Characters::PublishMovers");
			std::shared_ptr<CharacterCasterFrame>* attempted = nullptr;
			try {
				Initialize(backend);
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device || moverCompletion->GetCompletedValue() == UINT64_MAX)
					return;
				const auto eligible = std::span(moverSlots).first(captureIllumination ? moverSlots.size() : kMoverSlots);
				auto selected = std::ranges::find_if(eligible, [](const auto& slot) {
					return !slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue));
				});
				if (captureIllumination)
					TracyPlot("DX12.Characters.MoverSlotMiss", int64_t(selected == eligible.end()));
				if (selected == eligible.end())
					return;
				auto next = *selected ? *selected : std::make_shared<CharacterCasterFrame>();
				const auto previousCount = next->scope == scope && next->readyValue ? next->combinedInstances : 0u;
				attempted = &*selected;
				*attempted = next;
				next->readyValue = 0;
				next->frame = frame;
				next->scope = scope;
				next->allowedAge = captureIllumination ? DX12::kMaximumCharacterPoseAge : 0;
				next->rigidPoses.clear();
				next->actorSource = npc;
				next->playerSource = player;
				next->playerTransform = playerTransform;
				next->parts = (npc ? npc->parts : 0u) + (player ? player->parts : 0u);
				next->vertices = (npc ? npc->vertices : 0u) + (player ? player->vertices : 0u);
				next->triangles = (npc ? npc->triangles : 0u) + (player ? player->triangles : 0u);
				next->rigidResources.clear();
				next->surfaces.clear();
				next->auditedMovers.clear();
				next->rigidInstances = 0;
				next->hasCutout = next->hasTranslucent = next->hasThinSheet = false;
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
					DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
					next->allocator->SetName(L"NativeLLF::RigidMoverAllocator");
					DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), nullptr, IID_PPV_ARGS(next->commands.put())));
					next->commands->SetName(L"NativeLLF::RigidMoverCommands");
				} else {
					DX::ThrowIfFailed(next->allocator->Reset());
					DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), nullptr));
				}
				auto* cmd = next->commands.get();
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				instances.reserve((hasMovers ? movers.size() : 0u) + kMoverGroups);
				for (const auto& actor : { npc, player }) {
					if (!actor)
						continue;
					const bool rebase = moved && actor == player;
					const auto& placement = rebase ? playerTransform : kIdentityPose;
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					std::memcpy(instance.Transform, placement.data(), sizeof(instance.Transform));
					instance.InstanceID = UINT(instances.size());
					instance.InstanceMask = actorMask;
					if (actor->HasCutout()) {
						instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
						next->hasCutout = true;
					}
					instance.AccelerationStructure = actor->bottom->GetGPUVirtualAddress();
					instances.push_back(instance);
					const auto bounds = rebase ? CasterBounds::Transform(actor->bounds, placement) : actor->bounds;
					if (captureIllumination) {
						next->hasThinSheet |= actor->HasThinSheet();
						next->surfaces.push_back(actor->surfaces.front());
						next->surfaces.back().bounds = bounds;
					}
					next->bounds.Include(bounds);
					if (captureIllumination)
						next->allowedAge = std::min(next->allowedAge, actor->allowedAge - (frame - actor->frame));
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
							auto positions = PooledTable(device.get(), mesh.positions, L"NativeLLF::RigidMoverPositions");
							auto indices = PooledTable(device.get(), mesh.indices, L"NativeLLF::RigidMoverIndices");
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
							blas = moverPool.Create(device.get(), info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, uav, L"NativeLLF::RigidMoverBLAS");
							auto scratch = moverScratchPool.Create(device.get(), info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON, uav, L"NativeLLF::RigidMoverBLASScratch");
							D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
							build.Inputs = input;
							build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
							build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
							next->rigidResources.insert(next->rigidResources.end(), { positions, indices, scratch, blas });
							if (captureIllumination) {
								mesh.surface.renderPositions = positions;
								mesh.surface.renderIndices = indices;
							}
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
					if (mesh.surface.illumination && mesh.surface.illumination->HasCutout()) {
						instance.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
						next->hasCutout = true;
					}
					next->hasTranslucent |= mesh.surface.illumination && mesh.surface.illumination->HasTranslucent();
					next->hasThinSheet |= mesh.surface.illumination && mesh.surface.illumination->HasThinSheet();
					instance.AccelerationStructure = blas->GetGPUVirtualAddress();
					instances.push_back(instance);
					const auto bounds = CasterBounds::Transform(mesh.localBounds, mover.transform);
					if (captureIllumination) {
						next->surfaces.push_back(mesh.surface);
						next->surfaces.back().bounds = bounds;
						next->rigidPoses.push_back({ instance.AccelerationStructure, mover.transform, mover.mask });
					}
					if (auditMovers)
						next->auditedMovers.emplace_back(mesh.source, mover.transform);
					next->bounds.Include(bounds);
					++next->rigidInstances;
				}
				if (!next->rigidInstances && !combineActors) {
					DX::ThrowIfFailed(cmd->Close());
					return;
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
				top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				if (captureIllumination)
					top.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
				top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				top.NumDescs = kMaxMovers + kMoverGroups;
				if (!next->acceleration || !next->scratch || !next->instance) {
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
					device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &info);
					if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
						throw std::runtime_error("Rigid TLAS unsupported");
					next->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"NativeLLF::RigidMoverTLAS");
					next->canRefitMovers = captureIllumination && info.UpdateScratchDataSizeInBytes;
					const auto scratchBytes = next->canRefitMovers ? std::max(info.ScratchDataSizeInBytes, info.UpdateScratchDataSizeInBytes) : info.ScratchDataSizeInBytes;
					next->scratch = makeBuffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::RigidMoverTLASScratch");
					next->instance = makeBuffer(uint64_t(kMaxMovers + kMoverGroups) * sizeof(instances.front()), D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeLLF::RigidMoverInstance", D3D12_HEAP_TYPE_UPLOAD);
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
				const auto limit = kMaxRefits - uint32_t(kMoverGroups) - uint32_t(selected - eligible.begin()) % uint32_t(kMoverGroups);
				const bool refit = next->canRefitMovers && previousCount == top.NumDescs && next->refits < limit;
				if (refit) {
					build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
				}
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
				next->combinedInstances = top.NumDescs;
				next->refits = refit ? next->refits + 1u : 0u;
				if (captureIllumination) {
					TracyPlot("DX12.Characters.MoverRefit", int64_t(refit));
				}
				for (auto& [mesh, blas] : built) {
					mesh->blas = std::move(blas);
					mesh->positions.clear();
					mesh->indices.clear();
				}
				combined = std::move(next);
				incompleteSnapshot = false;
			} catch (const std::exception& error) {
				// Only the attempted unsubmitted slot is invalidated; submitted work retains its fence ownership.
				if (attempted && *attempted && !(*attempted)->readyValue)
					attempted->reset();
				Util::StoreFailure(failure, error.what());
			}
		}

		struct RigidMesh
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			CharacterSurface surface;
			std::shared_ptr<const DX12::Shape> glow;
			DX12::CasterSource source;
			RigidMaterialKey materialIdentity{};
			RE::ObjectRefHandle reference;
			uint32_t lastDraw = UINT32_MAX;
			size_t observedSlot = 0;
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

			void SetGlow(std::shared_ptr<const DX12::Shape> shape)
			{
				glow = std::move(shape);
				surface.lamp = glow != nullptr;
			}
		};
		struct RigidInstance
		{
			std::shared_ptr<RigidMesh> mesh;
			Bone transform;
			uint32_t mask = kDynamicReceiver | kDynamicCaster;
		};
		std::map<MeshKey, std::shared_ptr<RigidMesh>> moverMeshes;
		std::vector<RigidInstance> movers;
		std::array<std::shared_ptr<CharacterCasterFrame>, kMoverSlots + kIlluminationSpillSlots> moverSlots;
		bool incompleteSnapshot = false;
		size_t newMoverBytes = 0;
		NativeBufferPool moverPool{ D3D12_HEAP_TYPE_DEFAULT, L"NativeLLF::RigidMoverHeap" };
		NativeBufferPool moverScratchPool{ D3D12_HEAP_TYPE_DEFAULT, L"NativeLLF::RigidMoverScratchHeap" };
		NativeBufferPool moverUploadPool{ D3D12_HEAP_TYPE_UPLOAD, L"NativeLLF::RigidMoverUploadHeap" };
		std::shared_ptr<CharacterCasterFrame> combined;
		uint32_t moverScope = 0, newMoverMeshes = 0;
		size_t placedCursor = 0;
		MoverReadbacks moverReadbacks, queuedReadbacks;
		std::array<float, 3> moverPlayerPosition{};
		bool moverPlayerValid = false;
		GraphicsBackend owner;
		std::array<std::array<std::shared_ptr<CharacterCasterFrame>, 5>, kMoverGroups> actorSlots;
		std::array<std::shared_ptr<CharacterCasterFrame>, kMoverGroups> actorFrames;
		std::array<ActorBuildSizing, kMoverGroups> actorSizing{};
		std::array<BindCache, kMoverGroups> actorStreams;
		std::array<InfluenceCache, kMoverGroups> actorInfluences{};
		std::array<std::weak_ptr<const DX12::IlluminationCapture>, kMoverGroups> actorMaterials;
		std::shared_ptr<ActorWork> pendingActors;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion, moverCompletion;
		uint64_t nextFence = 0, nextMoverFence = 0;
		uint32_t attemptedFrame = UINT32_MAX, attemptedScope = 0, rejectedParts = 0;
		uint32_t attemptedActorFrame = UINT32_MAX, attemptedActorScope = 0;
		uint32_t moverFrame = UINT32_MAX, refreshedMoverFrame = UINT32_MAX;
		uint64_t moverRevision = 0, attemptedMoverRevision = 0;
		uint32_t actorMask = kMovingGeometry;
		uint64_t actorRevision = 0, attemptedActorRevision = 0;
		std::vector<const RE::BSGeometry*> seenMovers;
		std::string failure;
	};
}
