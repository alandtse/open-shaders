#pragma once

#include "DX12GpuRetirement.h"
#include "NativeShadowMaterialCapture.h"
#include "NativeShadowGpuGeometry.h"
#include "RE/P/PlayerCamera.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "RE/B/BSAtomic.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/SkinnedMesh.h"
#include "VideoMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <directx/d3dx12.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <vector>

namespace DX12Native
{
	// Frame-local dynamic geometry. The pose and its receiver metadata share one fence.
	struct CharacterCasterFrame
	{
		uint32_t frame = UINT32_MAX, scope = 0, parts = 0, vertices = 0, triangles = 0;
		uint64_t allocationBytes = 0, readyValue = 0;
		uint32_t allowedAge = 0, rigidInstances = 0;
		ReceiverGeometry::GpuTable receiverGeometry;
		std::shared_ptr<const ReceiverGeometry::Table> receiverTable;
		std::vector<std::shared_ptr<const ReceiverGeometry::Surface>> receiverSurfaces;
		std::shared_ptr<const CharacterCasterFrame> actorSource;
		std::vector<winrt::com_ptr<ID3D12Resource>> rigidResources;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D12Resource> acceleration, bottom, firstPersonBottom, positions, scratch, bind, palette, indices, instance;
		uint32_t firstPersonRecord = 0;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		bool Submitted(uint32_t expectedFrame, uint32_t expectedScope) const
		{
			return expectedFrame - frame <= allowedAge && scope == expectedScope && acceleration && readyFence &&
			       readyValue != 0 && readyValue != UINT64_MAX && readyFence->GetCompletedValue() != UINT64_MAX;
		}
	};

	class NativeCharacterCasters : public std::enable_shared_from_this<NativeCharacterCasters>
	{
		struct RigidInstance;
		struct FrameRequest;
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

		struct Part
		{
			uint64_t identity = 0;
			uint32_t firstVertex = 0, vertexCount = 0, firstIndex = 0, indexCount = 0;
			bool receiver = true, caster = true, firstPerson = false;
			ReceiverGeometry::MaterialSource material;
			std::vector<std::array<float, 3>> attributes;
		};

		struct Snapshot
		{
			std::vector<Vertex> vertices;
			std::vector<Bone> bones;
			std::vector<uint32_t> indices;
			uint32_t parts = 0, rejected = 0;
			std::vector<Part> geometryParts;
			bool receiver = true, caster = true, firstPerson = false;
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
			auto material = ReceiverGeometry::CaptureMaterial(geometry, desc);
			Part part;
			if (!material || !ReceiverGeometry::DecodeAttributes(*material, runtime.rendererData->rawVertexData, uint32_t(count), stride, part.attributes))
				return false;
			part.material = std::move(*material);
			part.identity = reinterpret_cast<uintptr_t>(&geometry);
			part.firstVertex = uint32_t(out.vertices.size());
			part.vertexCount = uint32_t(count);
			part.firstIndex = uint32_t(out.indices.size());
			part.indexCount = uint32_t(indexCount);
			part.receiver = out.receiver;
			part.caster = out.caster;
			part.firstPerson = out.firstPerson;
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
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			out.geometryParts.push_back(std::move(part));
			++out.parts;
			return true;
		}

		static bool CapturePart(RE::BSGeometry* geometry, Snapshot& out)
		{
			if (!geometry || geometry->GetAppCulled())
				return false;
			const auto& runtime = geometry->GetGeometryRuntimeData();
			const auto* property = runtime.shaderProperty.get();
			if ((runtime.alphaProperty && runtime.alphaProperty->GetAlphaBlending()) || !property ||
				property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
				return false;
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (property->flags.any(Flag::kScreendoorAlphaFade) || property->flags.any(Flag::kRefraction) ||
				property->flags.any(Flag::kTreeAnim) || property->flags.any(Flag::kDecal) ||
				property->flags.any(Flag::kDynamicDecal))
				return false;
			if (!runtime.skinInstance)
				return !geometry->AsDynamicTriShape() && CaptureRigid(*geometry, out);
			const auto* skin = runtime.skinInstance.get();
			const auto* partitions = skin->skinPartition.get();
			if (!partitions || !skin->skinData || !skin->bones || !skin->skinData->GetBoneCount() ||
				!skin->skinData->GetBoneDataAddress(0) || !partitions->numPartitions ||
				partitions->numPartitions > kMaxPartitions || partitions->partitions.size() < partitions->numPartitions)
				return false;
			// The skin's authored bone table is the index domain of the shared
			// SSE vertex stream. numMatrices is a runtime matrix allocation,
			// not a reason to reject a valid skin. Packed indices address bytes.
			const uint32_t boneCount = std::min<uint32_t>(uint32_t(skin->skinData->GetBoneCount()), 256u);
			if (out.bones.size() + boneCount > kMaxBones)
				return false;

			// SSE skin partitions share one full mesh vertex stream. Partition
			// vertex counts are NOT buffer lengths and triangle indices already
			// address that stream. Packed bone indices address the skin instance.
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
			auto material = ReceiverGeometry::CaptureMaterial(*geometry, desc);
			Part captured;
			if (!material || !ReceiverGeometry::DecodeAttributes(*material, raw, uint32_t(count), stride, captured.attributes))
				return false;
			captured.material = std::move(*material);
			captured.identity = reinterpret_cast<uintptr_t>(geometry);
			captured.firstVertex = uint32_t(out.vertices.size());
			captured.vertexCount = uint32_t(count);
			captured.firstIndex = uint32_t(out.indices.size());
			captured.receiver = out.receiver;
			captured.caster = out.caster;
			captured.firstPerson = out.firstPerson;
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
			// Do not reject an entire body because an unused vertex or a
			// conservative engine bound differs from the current skinned pose.
			// Every referenced vertex has finite position and valid influences.

			out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
			out.bones.insert(out.bones.end(), bones.begin(), bones.end());
			captured.indexCount = uint32_t(indices.size());
			out.indices.insert(out.indices.end(), indices.begin(), indices.end());
			out.geometryParts.push_back(std::move(captured));
			++out.parts;
			return true;
		}

		static Snapshot Capture()
		{
			Snapshot result;
			uint32_t actors = 0;
			Util::ForEachLoadedActor([&](RE::Actor* actor) {
				if (!actor || !actor->Is3DLoaded() || actors >= kMaxActors || result.parts >= kMaxParts)
					return;
				const auto* camera = RE::PlayerCamera::GetSingleton();
				const bool firstPerson = actor == RE::PlayerCharacter::GetSingleton() && camera && camera->IsInFirstPerson();
				result.receiver = !firstPerson;
				result.caster = true;
				result.firstPerson = false;
				RE::NiPointer<RE::NiAVObject> root{ actor->Get3D(false) };
				if (!root)
					return;
				++actors;
				Util::ForEachGeometry(root.get(), [&](RE::BSGeometry* geometry) {
					if (result.parts < kMaxParts && result.vertices.size() < kMaxVertices &&
						!CapturePart(geometry, result))
						++result.rejected;
				});
				if (firstPerson) {
					result.receiver = true;
					result.caster = true; // First-person-only instance mask keeps these out of world and fog rays.
					result.firstPerson = true;
					if (auto* first = actor->Get3D(true); first && first != root.get())
						Util::ForEachGeometry(first, [&](RE::BSGeometry* geometry) {
							if (result.parts < kMaxParts && result.vertices.size() < kMaxVertices && !CapturePart(geometry, result))
								++result.rejected;
						});
				}
			});
			return result;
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
			current.reset();
			for (auto& slot : moverSlots)
				if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
				}
			for (auto& slot : slots)
				if (slot && !GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					const auto value = slot->readyValue;
					RetireAfterFences(std::move(slot), owner.d3d12Device, { FencePoint(completion.get(), value) });
				}
		}

		// Alan's rigid mover approach: local-space immutable mesh BLASes,
		// independent per-frame instance transforms. Capture missing meshes
		// immediately, so raw engine pointers are never read at submission.
		void ObserveRigidMover(RE::BSGeometry& geometry, uint32_t frame, uint32_t scope)
		{
			if (moverScope != scope) {
				moverMeshes.clear();
				moverScope = scope;
				moverFrame = UINT32_MAX;
			}
			if (moverFrame != frame) {
				movers.clear();
				seenMovers.clear();
				moverFrame = frame;
				newMoverMeshes = 0;
			}
			if (movers.size() >= kMaxMovers || std::ranges::find(seenMovers, &geometry) != seenMovers.end())
				return;
			auto* tri = geometry.AsTriShape();
			const auto& runtime = geometry.GetGeometryRuntimeData();
			if (!tri || geometry.AsDynamicTriShape() || runtime.skinInstance ||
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
				// Do not grow a cache of unbounded uploads. At most eight new
				// rigid mesh captures/builds per frame, as in Alan's path.
				if (moverMeshes.size() >= kMaxCachedMeshes || newMoverMeshes >= kMaxNewMovers)
					return;
				Snapshot snapshot;
				if (!CapturePart(&geometry, snapshot) || snapshot.parts != 1)
					return;
				auto mesh = std::make_shared<RigidMesh>();
				mesh->geometry = RE::NiPointer<RE::BSGeometry>(&geometry);
				mesh->positions.reserve(snapshot.vertices.size());
				for (const auto& vertex : snapshot.vertices) mesh->positions.push_back(vertex.position);
				mesh->indices = std::move(snapshot.indices);
				mesh->part = std::move(snapshot.geometryParts.front());
				found = moverMeshes.emplace(key, std::move(mesh)).first;
				++newMoverMeshes;
			}
			found->second->lastFrame = frame;
			seenMovers.push_back(&geometry);
			movers.push_back({ found->second, transform });
		}

		using Resolver = std::function<std::shared_ptr<const CharacterCasterFrame>()>;

		// Engine observation only: the worker receives owned vertices, indices,
		// material paths, bone transforms and current rigid instance transforms.
		Resolver Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t scope)
		{
			if (!scope)
				return {};
			if (!observed || observed->frame != frame || observed->scope != scope) {
				auto request = std::make_shared<FrameRequest>();
				request->frame = frame;
				request->scope = scope;
				request->snapshot = Capture();
				if (moverScope == scope) {
					for (const auto& [key, mesh] : moverMeshes) {
						// Previous observation discovers the mesh, never its current pose.
						// Re-read the live transform and validate unchanged buffer identity.
						if (uint32_t(frame - mesh->lastFrame) > 1u || !mesh->geometry ||
							mesh->geometry->GetAppCulled() || request->instances.size() >= kMaxMovers)
							continue;
						const auto& runtime = mesh->geometry->GetGeometryRuntimeData();
						auto desc = runtime.vertexDesc;
						const auto* tri = mesh->geometry->AsTriShape();
						if (!tri || runtime.skinInstance || !runtime.rendererData ||
							reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData) != key[1] ||
							reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData) != key[2] ||
							desc.GetSize() != key[5])
							continue;
						const auto counts = tri->GetTrishapeRuntimeData();
						if (counts.vertexCount != key[3] || counts.triangleCount != key[4])
							continue;
						const auto transform = Rows(mesh->geometry->world);
						if (!Finite(transform))
							continue;
						const auto room = reinterpret_cast<uintptr_t>(ClusteredLighting::GetParentRoomNode(mesh->geometry.get()));
						request->instances.push_back({ mesh, transform, room });
					}
				}
				std::erase_if(moverMeshes, [&](const auto& entry) {
					return uint32_t(frame - entry.second->lastFrame) > kMoverRetentionFrames;
				});
				observed = std::move(request);
			}
			return [self = shared_from_this(), backend, request = observed] {
				return self->Resolve(backend, *request);
			};
		}

		std::shared_ptr<const CharacterCasterFrame> Get(uint32_t frame, uint32_t scope) const
		{
			auto result = published.load(std::memory_order_acquire);
			return result && result->Submitted(frame, scope) ? result : nullptr;
		}
		std::string Failure() const
		{
			const auto result = publishedFailure.load(std::memory_order_acquire);
			return result ? *result : std::string{};
		}
		uint32_t RejectedParts() const { return publishedRejected.load(std::memory_order_relaxed); }

	private:
		std::shared_ptr<const CharacterCasterFrame> Resolve(const GraphicsBackend& backend, FrameRequest& request)
		{
			// Only native workers acquire this lock. World and first-person
			// jobs share the same build and immutable submitted result.
			std::scoped_lock lock(producerMutex);
			if (request.resolved)
				return request.result;
			request.resolved = true;
			const auto frame = request.frame, scope = request.scope;
			if (attemptedScope == scope && attemptedFrame != UINT32_MAX &&
				int32_t(frame - attemptedFrame) < 0)
				return {};
			attemptedFrame = frame;
			attemptedScope = scope;
			combined.reset();
			published.store(nullptr, std::memory_order_release);
			for (auto& slot : moverSlots)
				if (slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
					slot->actorSource.reset();
					slot->rigidResources.clear();
				}
			PublishActor(backend, frame, scope, std::move(request.snapshot));
			PublishMovers(backend, frame, scope, request.instances);
			request.result = combined && combined->Submitted(frame, scope) ? combined :
				(current && current->Submitted(frame, scope) ? current : nullptr);
			published.store(request.result, std::memory_order_release);
			publishedRejected.store(rejectedParts, std::memory_order_relaxed);
			publishedFailure.store(std::make_shared<const std::string>(failure), std::memory_order_release);
			return request.result;
		}

		void PublishActor(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, Snapshot snapshot)
		{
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
				rejectedParts = snapshot.rejected;
				if (snapshot.vertices.empty() || snapshot.indices.empty()) {
					failure = "No admitted character parts";
					return;
				}
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device)
					throw std::runtime_error("DXR device unavailable");
				auto receiverTable = std::make_shared<ReceiverGeometry::Table>();
				std::vector<std::shared_ptr<const ReceiverGeometry::Surface>> surfaces;
				std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
				std::vector<uint32_t> indexStarts;
				std::ranges::stable_sort(snapshot.geometryParts, [](const auto& a, const auto& b) { return !a.firstPerson && b.firstPerson; });
				uint32_t worldCount = 0;
				for (const auto& part : snapshot.geometryParts) {
					auto surface = std::make_shared<ReceiverGeometry::Surface>();
					surface->material = part.material.material;
					surface->roomIdentity = part.material.roomIdentity;
					surface->attributes = part.attributes;
					if (surface->material.kind == ReceiverGeometry::MaterialKind::AlphaTest) {
						surface->opacity = ReceiverGeometry::LoadOpacity(part.material.opacityPath);
						if (!surface->opacity)
							continue;
					}
					std::vector<std::array<float, 3>> positions;
					std::vector<uint32_t> indices;
					positions.reserve(part.vertexCount);
					indices.reserve(part.indexCount);
					for (uint32_t i = 0; i < part.vertexCount; ++i)
						positions.push_back(snapshot.vertices[part.firstVertex + i].position);
					for (uint32_t i = 0; i < part.indexCount; ++i)
						indices.push_back(snapshot.indices[part.firstIndex + i] - part.firstVertex);
					if (!ReceiverGeometry::AppendSurface(*receiverTable, part.identity, positions, indices, surface.get(), part.receiver, part.caster))
						continue;
					auto& record = receiverTable->records.back();
					record.flags |= ReceiverGeometry::kSkinned | (part.firstPerson ? ReceiverGeometry::kFirstPerson : 0u);
					if (part.firstPerson)
						record.flags &= ~ReceiverGeometry::kReceiver;
					else
						++worldCount;
					record.skinnedPositionOffset = part.firstVertex;
					surfaces.push_back(std::move(surface));
					D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
					geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
					// Mixed visibility flags in a merged actor BLAS need programmable admission.
					geometry.Flags = part.receiver && part.caster && !part.firstPerson &&
						part.material.material.kind == ReceiverGeometry::MaterialKind::Opaque ?
						D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
					geometry.Triangles.VertexCount = UINT(snapshot.vertices.size());
					geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
					geometry.Triangles.VertexBuffer.StrideInBytes = 12;
					geometry.Triangles.IndexCount = part.indexCount;
					geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
					geometries.push_back(geometry);
					indexStarts.push_back(part.firstIndex);
				}
				if (geometries.empty())
					return;

				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottomInput{};
				bottomInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
				bottomInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				bottomInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				bottomInput.NumDescs = worldCount;
				bottomInput.pGeometryDescs = geometries.data();
				const uint32_t firstCount = uint32_t(geometries.size()) - worldCount;
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS firstInput = bottomInput;
				firstInput.NumDescs = firstCount;
				firstInput.pGeometryDescs = firstCount ? geometries.data() + worldCount : nullptr;
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS topInput{};
				topInput.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				topInput.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				topInput.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				topInput.NumDescs = uint32_t(worldCount != 0u) + uint32_t(firstCount != 0u);
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottomInfo{}, firstInfo{}, topInfo{};
				if (worldCount)
					device->GetRaytracingAccelerationStructurePrebuildInfo(&bottomInput, &bottomInfo);
				if (firstCount)
					device->GetRaytracingAccelerationStructurePrebuildInfo(&firstInput, &firstInfo);
				device->GetRaytracingAccelerationStructurePrebuildInfo(&topInput, &topInfo);
				if ((worldCount && (!bottomInfo.ResultDataMaxSizeInBytes || !bottomInfo.ScratchDataSizeInBytes)) ||
					(firstCount && (!firstInfo.ResultDataMaxSizeInBytes || !firstInfo.ScratchDataSizeInBytes)) ||
					!topInfo.ResultDataMaxSizeInBytes || !topInfo.ScratchDataSizeInBytes)
					throw std::runtime_error("Character caster AS unsupported");
				const uint64_t scratchBytes = std::max({ bottomInfo.ScratchDataSizeInBytes, firstInfo.ScratchDataSizeInBytes, topInfo.ScratchDataSizeInBytes });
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
				if (worldCount) add(bottomInfo.ResultDataMaxSizeInBytes, uav);
				if (firstCount) add(firstInfo.ResultDataMaxSizeInBytes, uav);
				add(topInfo.ResultDataMaxSizeInBytes, uav);
				add(scratchBytes, uav);
				add(positionBytes, uav);
				add(snapshot.vertices.size() * sizeof(Vertex), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.bones.size() * sizeof(Bone), D3D12_RESOURCE_FLAG_NONE);
				add(snapshot.indices.size() * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE);
				add(2 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE);
				const auto fits = [](const auto& resource, uint64_t bytes) {
					return resource && resource->GetDesc().Width >= bytes;
				};
				const bool reuse = *selected && (*selected)->allocator && (*selected)->commands &&
				                   (!worldCount || fits((*selected)->bottom, bottomInfo.ResultDataMaxSizeInBytes)) && (!firstCount || fits((*selected)->firstPersonBottom, firstInfo.ResultDataMaxSizeInBytes)) && fits((*selected)->acceleration, topInfo.ResultDataMaxSizeInBytes) &&
				                   fits((*selected)->scratch, scratchBytes) && fits((*selected)->positions, positionBytes) &&
				                   fits((*selected)->bind, snapshot.vertices.size() * sizeof(Vertex)) && fits((*selected)->palette, snapshot.bones.size() * sizeof(Bone)) &&
				                   fits((*selected)->indices, snapshot.indices.size() * sizeof(uint32_t)) && fits((*selected)->instance, 2 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
				uint64_t tracked = 0;
				for (const auto& slot : slots)
					if (slot)
						tracked += slot->allocationBytes;
				const auto allowance = budget.Query(device.get(), tracked);
				if (!reuse && (!allowance.localBudget || required > allowance.effectiveBytes ||
								  tracked > allowance.effectiveBytes - required)) {
					failure = "Character caster DXGI budget deferred";
					return;
				}

				reusedUnsubmitted = reuse;
				auto next = reuse ? *selected : std::make_shared<CharacterCasterFrame>();
				next->frame = frame;
				next->scope = scope;
				next->allowedAge = 0u;
				next->parts = uint32_t(geometries.size());
				next->firstPersonRecord = worldCount;
				next->receiverGeometry = ReceiverGeometry::GpuTable::Create(device.get(), *receiverTable);
				next->receiverTable = std::move(receiverTable);
				next->receiverSurfaces = std::move(surfaces);
				next->vertices = uint32_t(snapshot.vertices.size());
				next->triangles = uint32_t(snapshot.indices.size() / 3);
				if (!reuse)
					next->allocationBytes = required;
				next->root = root;
				next->pipeline = pipeline;
				next->readyFence = completion;
				if (!reuse) {
					next->bind = Table(device.get(), snapshot.vertices);
					next->palette = Table(device.get(), snapshot.bones);
					next->indices = Table(device.get(), snapshot.indices);
					const auto buffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES state) {
						return Buffer(device.get(), bytes, D3D12_HEAP_TYPE_DEFAULT, state, uav);
					};
					next->positions = buffer(positionBytes, D3D12_RESOURCE_STATE_COMMON);
					next->scratch = buffer(scratchBytes, D3D12_RESOURCE_STATE_COMMON);
					if (worldCount) next->bottom = buffer(bottomInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
					if (firstCount) next->firstPersonBottom = buffer(firstInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
					next->acceleration = buffer(topInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
				} else {
					UpdateTable(next->bind.get(), snapshot.vertices);
					UpdateTable(next->palette.get(), snapshot.bones);
					UpdateTable(next->indices.get(), snapshot.indices);
				}
				if (!worldCount) next->bottom = nullptr;
				if (!firstCount) next->firstPersonBottom = nullptr;
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				const auto append = [&](ID3D12Resource* blas, uint32_t record, uint8_t mask) {
					if (!blas) return;
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
					instance.InstanceID = record;
					instance.InstanceMask = mask;
					instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
					instance.AccelerationStructure = blas->GetGPUVirtualAddress();
					instances.push_back(instance);
				};
				append(next->bottom.get(), 0, 7);
				append(next->firstPersonBottom.get(), worldCount, 8);
				if (reuse) {
					UpdateTable(next->instance.get(), instances);
					DX::ThrowIfFailed(next->allocator->Reset());
					DX::ThrowIfFailed(next->commands->Reset(next->allocator.get(), pipeline.get()));
				} else {
					next->instance = Buffer(device.get(), 2 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
						D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
					UpdateTable(next->instance.get(), instances);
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
				for (size_t i = 0; i < geometries.size(); ++i) {
					geometries[i].Triangles.VertexBuffer.StartAddress = next->positions->GetGPUVirtualAddress();
					geometries[i].Triangles.IndexBuffer = next->indices->GetGPUVirtualAddress() + uint64_t(indexStarts[i]) * sizeof(uint32_t);
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
				build.ScratchAccelerationStructureData = next->scratch->GetGPUVirtualAddress();
				const auto buildBottom = [&](const auto& input, ID3D12Resource* blas) {
					if (!blas) return;
					build.Inputs = input;
					build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
					cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
					const std::array barriers{ CD3DX12_RESOURCE_BARRIER::UAV(blas), CD3DX12_RESOURCE_BARRIER::UAV(next->scratch.get()) };
					cmd->ResourceBarrier(UINT(barriers.size()), barriers.data());
				};
				buildBottom(bottomInput, next->bottom.get());
				buildBottom(firstInput, next->firstPersonBottom.get());
				build.Inputs = topInput;
				build.Inputs.InstanceDescs = next->instance->GetGPUVirtualAddress();
				build.DestAccelerationStructureData = next->acceleration->GetGPUVirtualAddress();
				cmd->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
				const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(next->acceleration.get());
				cmd->ResourceBarrier(1, &ready);
				DX::ThrowIfFailed(cmd->Close());
				next->readyValue = UINT64_MAX;
				*selected = next;
				reusedUnsubmitted = false;
				ID3D12CommandList* lists[]{ cmd };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				next->readyValue = value;
				current = std::move(next);
				failure.clear();
			} catch (const std::exception& e) {
				// A failed recording may leave the reused command list open. The
				// old GPU work has retired; discard that slot rather than reset it again.
				if (reusedUnsubmitted && selected)
					selected->reset();
				failure = e.what();
			}
		}

		void PublishMovers(const GraphicsBackend& backend, uint32_t frame, uint32_t scope, const std::vector<RigidInstance>& frameMovers)
		{
			if (frameMovers.empty())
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
				next->actorSource = current && current->Submitted(frame, scope) ? current : nullptr;
				next->parts = next->actorSource ? next->actorSource->parts : 0;
				next->vertices = next->actorSource ? next->actorSource->vertices : 0;
				next->triangles = next->actorSource ? next->actorSource->triangles : 0;
				next->rigidResources.clear();
				next->rigidInstances = 0;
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
				// Publish the slot before recording. A failed submission is
				// never reused until a rescue fence retires the recorded work.
				*selected = next;
				auto* cmd = next->commands.get();
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				instances.reserve(frameMovers.size() + 2);
				auto receiverTable = std::make_shared<ReceiverGeometry::Table>();
				next->receiverSurfaces.clear();
				if (next->actorSource && next->actorSource->receiverTable) {
					*receiverTable = *next->actorSource->receiverTable;
					next->receiverSurfaces = next->actorSource->receiverSurfaces;
					const auto appendActor = [&](ID3D12Resource* blas, uint32_t record, uint8_t mask) {
						if (!blas) return;
						D3D12_RAYTRACING_INSTANCE_DESC instance{};
						instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
						instance.InstanceID = record;
						instance.InstanceMask = mask;
						instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
						instance.AccelerationStructure = blas->GetGPUVirtualAddress();
						instances.push_back(instance);
					};
					appendActor(next->actorSource->bottom.get(), 0, 7);
					appendActor(next->actorSource->firstPersonBottom.get(), next->actorSource->firstPersonRecord, 8);
				}
				std::vector<std::pair<std::shared_ptr<RigidMesh>, winrt::com_ptr<ID3D12Resource>>> built;
				for (const auto& mover : frameMovers) {
					auto& mesh = *mover.mesh;
					auto surface = std::make_shared<ReceiverGeometry::Surface>();
					surface->material = mesh.part.material.material;
					surface->roomIdentity = mover.roomIdentity;
					surface->attributes = mesh.part.attributes;
					if (surface->material.kind == ReceiverGeometry::MaterialKind::AlphaTest) {
						surface->opacity = ReceiverGeometry::LoadOpacity(mesh.part.material.opacityPath);
						if (!surface->opacity)
							continue;
					}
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
							geometry.Flags = surface->material.kind == ReceiverGeometry::MaterialKind::AlphaTest ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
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
					instance.InstanceID = UINT(receiverTable->records.size());
					if (!ReceiverGeometry::AppendSurface(*receiverTable, mesh.part.identity, mesh.positions, mesh.indices, surface.get()))
						continue;
					next->receiverSurfaces.push_back(std::move(surface));
					instance.InstanceMask = mesh.part.material.material.kind == ReceiverGeometry::MaterialKind::AlphaTest ? 0x03 : 0x07;
					instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
					instance.AccelerationStructure = blas->GetGPUVirtualAddress();
					instances.push_back(instance);
					++next->rigidInstances;
				}
				if (!next->rigidInstances) {
					DX::ThrowIfFailed(cmd->Close());
					return;
				}
				next->receiverGeometry = ReceiverGeometry::GpuTable::Create(device.get(), *receiverTable);
				next->receiverTable = std::move(receiverTable);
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
					next->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
					next->scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON);
					next->instance = makeBuffer(uint64_t(kMaxMovers + 2) * sizeof(instances.front()), D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD);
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
				}
				combined = std::move(next);
			} catch (const std::exception& error) {
				failure = error.what();
				// Drop failed, unsubmitted recording contexts. Submitted but
				// untracked ones stay quarantined until shutdown/device loss.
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
			std::vector<uint32_t> indices;
			Part part;
			winrt::com_ptr<ID3D12Resource> blas;
			uint32_t lastFrame = 0;
		};
		struct RigidInstance
		{
			std::shared_ptr<RigidMesh> mesh;
			Bone transform;
			uint64_t roomIdentity = 0;
		};
		struct FrameRequest
		{
			uint32_t frame = 0, scope = 0;
			Snapshot snapshot;
			std::vector<RigidInstance> instances;
			bool resolved = false; // worker-owned under producerMutex
			std::shared_ptr<const CharacterCasterFrame> result;
		};
		std::shared_ptr<FrameRequest> observed; // engine thread only
		std::mutex producerMutex;
		std::atomic<std::shared_ptr<const CharacterCasterFrame>> published;
		std::atomic<std::shared_ptr<const std::string>> publishedFailure;
		std::atomic<uint32_t> publishedRejected{ 0 };
		std::map<MeshKey, std::shared_ptr<RigidMesh>> moverMeshes;
		std::vector<RigidInstance> movers;
		std::array<std::shared_ptr<CharacterCasterFrame>, 4> moverSlots;
		std::shared_ptr<CharacterCasterFrame> combined;
		uint32_t moverScope = 0, newMoverMeshes = 0;
		GraphicsBackend owner;
		VideoMemoryBudget budget;
		std::array<std::shared_ptr<CharacterCasterFrame>, 3> slots;
		std::shared_ptr<CharacterCasterFrame> current;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion;
		uint64_t nextFence = 0;
		uint32_t attemptedFrame = UINT32_MAX, attemptedScope = 0, rejectedParts = 0;
		uint32_t moverFrame = UINT32_MAX;
		std::vector<const RE::BSGeometry*> seenMovers;
		std::string failure;
	};
}
