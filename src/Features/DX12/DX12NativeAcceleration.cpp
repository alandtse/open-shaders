#include "DX12NativeAcceleration.h"
#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "SurfaceVisibilityDeadline.h"
#include "AccelerationBatchPolicy.h"
#include "AdaptiveWorkloadBudget.h"
#include "DX12GpuRetirement.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <cstring>
#include <directx/d3dx12.h>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kMaximumInstances = (1u << 24u) - 1u;
		struct AllocationDeferred
		{};

	}

	AccelerationScene::~AccelerationScene()
	{
		if (!completion)
			return;
		const uint64_t completed = completion->GetCompletedValue();
		if (completed == UINT64_MAX)
			return;  // Device removed; submitted GPU work cannot continue.

		std::array<Build, 2> retiring{};
		uint64_t lastSignalled = 0;
		bool needsDrain = false;
		bool inFlight = false;
		for (size_t i = 0; i < builds.size(); ++i) {
			const uint64_t fenceValue = builds[i].fence;
			if (!fenceValue || (fenceValue != UINT64_MAX && fenceValue <= completed))
				continue;
			if (fenceValue == UINT64_MAX)
				needsDrain = true;  // ExecuteCommandLists succeeded, Signal failed.
			else
				lastSignalled = std::max(lastSignalled, fenceValue);
			retiring[i] = std::move(builds[i]);
			inFlight = true;
		}
		if (!inFlight)
			return;

		// A tail marker tracks any ExecuteCommandLists whose original Signal failed. If even the rescue marker fails, retain until device removal.
		std::vector<FenceDependency> dependencies;
		if (lastSignalled)
			dependencies.push_back(FencePoint(completion.get(), lastSignalled));
		if (needsDrain) {
			winrt::com_ptr<ID3D12Fence> drain;
			if (device && backend.commandQueue &&
				SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(drain.put()))) &&
				SUCCEEDED(backend.commandQueue->Signal(drain.get(), 1))) {
				drain->SetName(L"DX12NativeScene::AccelerationRetirementFence");
				dependencies.push_back(FencePoint(drain.get(), 1));
			} else {
				dependencies.push_back(FencePoint(completion.get(), UINT64_MAX));
			}
		}
		winrt::com_ptr<ID3D12Device> retainedDevice;
		if (device)
			retainedDevice.copy_from(device.get());
		RetireAfterFences(std::pair{ backend.commandQueue, std::move(retiring) }, std::move(retainedDevice), std::move(dependencies));
	}

	bool AccelerationScene::Initialize(const GraphicsBackend& a_backend)
	{
		if (completion)
			return backend.d3d12Device.get() == a_backend.d3d12Device.get() &&
			       backend.commandQueue.get() == a_backend.commandQueue.get();
		if (!a_backend.d3d12Device || !a_backend.commandQueue)
			return false;
		try {
			backend = a_backend;
			DX::ThrowIfFailed(backend.d3d12Device->QueryInterface(IID_PPV_ARGS(device.put())));
			D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
			DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
			if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
				return false;
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(completion.put())));
			completion->SetName(L"DX12NativeScene::AccelerationFence");
			failure.clear();
			return true;
		} catch (const std::exception& error) {
			failure = error.what();
			return false;
		}
	}

	winrt::com_ptr<ID3D12Resource> AccelerationScene::Buffer(uint64_t a_size, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_STATES a_state, const wchar_t* a_name) const
	{
		if (!a_size)
			throw std::runtime_error("Zero-size native acceleration allocation");
		const auto heap = CD3DX12_HEAP_PROPERTIES(a_heap);
		const auto flags = a_heap == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(a_size, flags);
		const uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		if (!bytes || bytes == UINT64_MAX)
			throw std::runtime_error("Invalid native acceleration allocation");
		if (bytes > videoBudget.Query(device.get(), 0).effectiveBytes)
			throw AllocationDeferred{};
		winrt::com_ptr<ID3D12Resource> resource;
		DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, a_state, nullptr, IID_PPV_ARGS(resource.put())));
		resource->SetName(a_name);
		return resource;
	}

	void AccelerationScene::Begin(Build& a_build)
	{
		a_build.generation = generation;
		DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(a_build.allocator.put())));
		DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_build.allocator.get(), nullptr, IID_PPV_ARGS(a_build.commands.put())));
		auto& timing = buildTimings[&a_build - builds.data()];
		if (!timing) {
			auto next = std::make_shared<BuildTiming>();
			D3D12_QUERY_HEAP_DESC query{};
			query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			query.Count = 2;
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(2 * sizeof(uint64_t));
			if (SUCCEEDED(backend.commandQueue->GetTimestampFrequency(&next->frequency)) &&
				SUCCEEDED(device->CreateQueryHeap(&query, IID_PPV_ARGS(next->heap.put()))) &&
				SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(next->readback.put()))))
				timing = std::move(next);
		}
		a_build.timing = timing;
		if (timing)
			a_build.commands->EndQuery(timing->heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
	}

	void AccelerationScene::Submit(Build& a_build)
	{
		ZoneScopedN("DX12::Acceleration::Submit");
		if (a_build.timing) {
			a_build.commands->EndQuery(a_build.timing->heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
			a_build.commands->ResolveQueryData(a_build.timing->heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, a_build.timing->readback.get(), 0);
		}
		DX::ThrowIfFailed(a_build.commands->Close());
		ID3D12CommandList* commands[] = { a_build.commands.get() };
		backend.commandQueue->ExecuteCommandLists(1, commands);
		const uint64_t signalValue = nextFence + 1;
		const HRESULT signalResult = backend.commandQueue->Signal(completion.get(), signalValue);
		if (FAILED(signalResult)) {
			// A queued submission has no valid completion marker. Retain Build and drain the direct queue during owned asynchronous retirement.
			a_build.fence = UINT64_MAX;
			DX::ThrowIfFailed(signalResult);
		}
		a_build.fence = signalValue;
		nextFence = signalValue;
	}

	bool AccelerationScene::BuildBottoms(Build& a_build, const std::vector<std::shared_ptr<const DX12::Shape>>& a_shapes)
	{
		ZoneScopedN("DX12::Acceleration::BuildBLAS");
		const auto allocation = [&](uint64_t a_bytes, bool a_unorderedAccess) {
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(a_bytes, a_unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
			const uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
			if (!bytes || bytes == UINT64_MAX)
				throw std::runtime_error("Invalid native acceleration allocation");
			return bytes;
		};
		struct Planned
		{
			std::shared_ptr<const DX12::Shape> shape;
			D3D12_RAYTRACING_GEOMETRY_DESC triangle{};
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
			uint64_t vertexBytes = 0;
		};
		std::vector<Planned> planned;
		planned.reserve(a_shapes.size());
		BottomBatch batch;
		const uint64_t transientLimit = DX12::AdaptiveGpuBatchBytes(
			PendingSurfaceVisibilityDeadline() ? kBottomBatchDuringSurfaceBytes : kBottomBatchTransientBytes,
			DX12::WorkloadBudget().Snapshot().gpuScale);
		const uint64_t allowance = videoBudget.Query(device.get(), 0).effectiveBytes;
		for (const auto& shape : a_shapes) {
			if (!shape || !shape->identity || shape->positions.empty() ||
				shape->indices.empty() || shape->indices.size() % 3u ||
				shape->positions.size() > UINT32_MAX || shape->indices.size() > UINT32_MAX)
				break;
			auto& next = planned.emplace_back();
			next.shape = shape;
			next.vertexBytes = uint64_t(shape->positions.size()) * sizeof(float3);
			next.triangle.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			next.triangle.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			next.triangle.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			next.triangle.Triangles.VertexCount = UINT(shape->positions.size());
			next.triangle.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
			next.triangle.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
			next.triangle.Triangles.IndexCount = UINT(shape->indices.size());
			next.inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			next.inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
			                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
			                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;
			next.inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			next.inputs.NumDescs = 1;
			next.inputs.pGeometryDescs = &next.triangle;
			device->GetRaytracingAccelerationStructurePrebuildInfo(&next.inputs, &next.info);
			if (!next.info.ResultDataMaxSizeInBytes || !next.info.ScratchDataSizeInBytes ||
				!batch.Add({ next.vertexBytes + uint64_t(shape->indices.size()) * sizeof(uint32_t), next.info.ScratchDataSizeInBytes,
							   next.info.ResultDataMaxSizeInBytes },
					D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT, allowance, allocation, transientLimit)) {
				planned.pop_back();
				break;
			}
		}
		if (batch.slices.empty()) {
			if (batch.overBudget)
				throw AllocationDeferred{};
			return false;
		}

		a_build.sourceUpload = Buffer(batch.sourceBytes, D3D12_HEAP_TYPE_UPLOAD,
			D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12NativeScene::RigidGeometryUpload");
		void* mapped = nullptr;
		const D3D12_RANGE noRead{ 0, 0 };
		DX::ThrowIfFailed(a_build.sourceUpload->Map(0, &noRead, &mapped));
		const D3D12_GPU_VIRTUAL_ADDRESS sourceAddress = a_build.sourceUpload->GetGPUVirtualAddress();
		for (size_t i = 0; i < planned.size(); ++i) {
			auto& entry = planned[i];
			const uint64_t source = batch.slices[i].source;
			auto* destination = static_cast<uint8_t*>(mapped) + source;
			std::memcpy(destination, entry.shape->positions.data(), size_t(entry.vertexBytes));
			std::memcpy(destination + entry.vertexBytes, entry.shape->indices.data(), entry.shape->indices.size() * sizeof(uint32_t));
			entry.triangle.Triangles.VertexBuffer.StartAddress = sourceAddress + source;
			entry.triangle.Triangles.IndexBuffer = sourceAddress + source + entry.vertexBytes;
		}
		a_build.sourceUpload->Unmap(0, nullptr);

		a_build.scratch = Buffer(batch.scratchBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COMMON, L"DX12NativeScene::BLASScratch");
		const auto results = Buffer(batch.resultBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12NativeScene::BLAS");
		a_build.bottomLevels.reserve(planned.size());
		for (size_t i = 0; i < planned.size(); ++i) {
			auto bottom = std::make_shared<BottomLevel>();
			bottom->shape = planned[i].shape;
			bottom->acceleration = results;
			bottom->offset = batch.slices[i].result;
			a_build.bottomLevels.push_back(std::move(bottom));
		}
		using CompactedSize = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC;
		const uint64_t sizeBytes = planned.size() * sizeof(CompactedSize);
		a_build.compactedSizes = Buffer(sizeBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COMMON, L"DX12NativeScene::BLASCompactedSizes");
		a_build.compactedSizeReadback = Buffer(sizeBytes, D3D12_HEAP_TYPE_READBACK,
			D3D12_RESOURCE_STATE_COPY_DEST, L"DX12NativeScene::BLASCompactedSizeReadback");
		Begin(a_build);
		for (size_t i = 0; i < planned.size(); ++i) {
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
			build.Inputs = planned[i].inputs;
			build.DestAccelerationStructureData = results->GetGPUVirtualAddress() + batch.slices[i].result;
			build.ScratchAccelerationStructureData = a_build.scratch->GetGPUVirtualAddress() + batch.slices[i].scratch;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC size{};
			size.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
			size.DestBuffer = a_build.compactedSizes->GetGPUVirtualAddress() + i * sizeof(CompactedSize);
			a_build.commands->BuildRaytracingAccelerationStructure(&build, 1, &size);
		}
		const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
		a_build.commands->ResourceBarrier(1, &barrier);
		const auto readable = CD3DX12_RESOURCE_BARRIER::Transition(a_build.compactedSizes.get(),
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		a_build.commands->ResourceBarrier(1, &readable);
		a_build.commands->CopyResource(a_build.compactedSizeReadback.get(), a_build.compactedSizes.get());
		Submit(a_build);
		return true;
	}

	void AccelerationScene::QueueCompaction(const Build& a_build)
	{
		if (!a_build.compactedSizeReadback)
			return;
		using CompactedSize = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC;
		const D3D12_RANGE read{ 0, a_build.bottomLevels.size() * sizeof(CompactedSize) };
		void* mapped = nullptr;
		if (FAILED(a_build.compactedSizeReadback->Map(0, &read, &mapped)))
			return;
		Compaction compaction;
		for (size_t i = 0; i < a_build.bottomLevels.size(); ++i) {
			compaction.sources.push_back(a_build.bottomLevels[i]);
			compaction.sizes.push_back(static_cast<const CompactedSize*>(mapped)[i].CompactedSizeInBytes);
		}
		const D3D12_RANGE noWrite{ 0, 0 };
		a_build.compactedSizeReadback->Unmap(0, &noWrite);
		compactions.push_back(std::move(compaction));
	}

	bool AccelerationScene::BuildCompaction(Build& a_build, const Compaction& a_compaction)
	{
		ZoneScopedN("DX12::Acceleration::CompactBLAS");
		std::vector<std::shared_ptr<const BottomLevel>> sources;
		std::vector<uint64_t> sizes;
		for (size_t i = 0; i < a_compaction.sources.size(); ++i) {
			if (!IsLive(a_compaction.sources[i]))
				continue;
			sources.push_back(a_compaction.sources[i]);
			sizes.push_back(a_compaction.sizes[i]);
		}
		if (sources.empty())
			return false;
		const auto plan = PlanCompaction(sizes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT,
			sources.front()->acceleration->GetDesc().Width, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
		if (plan.offsets.empty())
			return false;

		const auto results = Buffer(plan.bytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12NativeScene::CompactedBLAS");
		a_build.bottomLevels.reserve(sources.size());
		for (size_t i = 0; i < sources.size(); ++i) {
			auto bottom = std::make_shared<BottomLevel>();
			bottom->shape = sources[i]->shape;
			bottom->acceleration = results;
			bottom->offset = plan.offsets[i];
			a_build.bottomLevels.push_back(std::move(bottom));
		}
		a_build.compacted = std::move(sources);
		Begin(a_build);
		for (size_t i = 0; i < a_build.compacted.size(); ++i) {
			const auto& source = *a_build.compacted[i];
			a_build.commands->CopyRaytracingAccelerationStructure(results->GetGPUVirtualAddress() + plan.offsets[i],
				source.acceleration->GetGPUVirtualAddress() + source.offset,
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
		}
		const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
		a_build.commands->ResourceBarrier(1, &barrier);
		Submit(a_build);
		return true;
	}

	void AccelerationScene::ApplyCompaction(const Build& a_build)
	{
		for (size_t i = 0; i < a_build.compacted.size(); ++i) {
			if (!IsLive(a_build.compacted[i]))
				continue;
			bottoms[a_build.compacted[i]->shape->mesh] = a_build.bottomLevels[i];
			topStale = true;
		}
	}

	bool AccelerationScene::IsLive(const std::shared_ptr<const BottomLevel>& a_bottom) const
	{
		const auto found = bottoms.find(a_bottom->shape->mesh);
		return found != bottoms.end() && found->second == a_bottom;
	}

	bool AccelerationScene::BuildTop(Build& a_build)
	{
		ZoneScopedN("DX12::Acceleration::BuildTLAS");
		if (!target || target->geometry.empty() || target->geometry.size() > kMaximumInstances)
			return false;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
		auto top = std::make_shared<TopLevel>();
		top->inputs = target;
		top->geometryRevision = targetRevision;
		top->scope = targetScope;
		top->producerFence = completion;
		instances.reserve(target->geometry.size());
		top->bottoms.reserve(target->geometry.size());

		std::unordered_set<const BottomLevel*> counted;
		std::unordered_set<const ID3D12Resource*> resident, alphaResident;
		std::unordered_set<const BottomLevel*> alphaCounted;
		for (const auto& input : target->geometry) {
			const auto found = bottoms.find(input->mesh);
			if (found == bottoms.end())
				return false;
			D3D12_RAYTRACING_INSTANCE_DESC desc{};
			std::memcpy(desc.Transform, input->transform.data(), sizeof(desc.Transform));
			desc.InstanceID = UINT(instances.size());
			const bool prepared = instances.size() < target->preparedInstanceCount;
			desc.InstanceMask = (input->primaryReceiver ? (prepared ? kPreparedReceiver : kRuntimeReceiver) : 0u) |
				(input->shadowCaster ? (prepared ? kPreparedCaster : kRuntimeCaster) : 0u);
			desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
			desc.AccelerationStructure = found->second->acceleration->GetGPUVirtualAddress() + found->second->offset;
			instances.push_back(desc);
			if (input->alphaBaked) {
				++top->alphaInstances;
				if (alphaCounted.insert(found->second.get()).second)
					++top->alphaUniqueBlas;
				if (alphaResident.insert(found->second->acceleration.get()).second)
					top->alphaBlasBytes += found->second->acceleration->GetDesc().Width;
			}
			if (counted.insert(found->second.get()).second)
				top->bottoms.push_back(found->second);
			// A batch's result buffer stays resident while any of its meshes is used, so it is counted whole.
			if (resident.insert(found->second->acceleration.get()).second)
				top->blasBytes += found->second->acceleration->GetDesc().Width;
		}

		const uint64_t bytes = uint64_t(instances.size()) * sizeof(instances.front());
		a_build.sourceUpload = Buffer(bytes, D3D12_HEAP_TYPE_UPLOAD,
			D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12NativeScene::InstanceUpload");
		void* mapped = nullptr;
		const D3D12_RANGE noRead{ 0, 0 };
		DX::ThrowIfFailed(a_build.sourceUpload->Map(0, &noRead, &mapped));
		std::memcpy(mapped, instances.data(), size_t(bytes));
		a_build.sourceUpload->Unmap(0, nullptr);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
		inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		inputs.NumDescs = UINT(instances.size());
		inputs.InstanceDescs = a_build.sourceUpload->GetGPUVirtualAddress();
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
		device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
		if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
			return false;

		top->tlasBytes = info.ResultDataMaxSizeInBytes;
		top->acceleration = Buffer(info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12NativeScene::TLAS");
		a_build.scratch = Buffer(info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COMMON, L"DX12NativeScene::TLASScratch");
		a_build.top = std::move(top);
		Begin(a_build);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
		build.Inputs = inputs;
		build.DestAccelerationStructureData = a_build.top->acceleration->GetGPUVirtualAddress();
		build.ScratchAccelerationStructureData = a_build.scratch->GetGPUVirtualAddress();
		a_build.commands->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
		const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(a_build.top->acceleration.get());
		a_build.commands->ResourceBarrier(1, &barrier);
		Submit(a_build);
		a_build.top->producerValue = a_build.fence;
		return true;
	}

	void AccelerationScene::Retire()
	{
		ZoneScopedN("DX12::Acceleration::Retire");
		const uint64_t done = completion->GetCompletedValue();
		if (done == UINT64_MAX) {
			failure = "DX12 native acceleration device removed before completion";
			return;
		}
		for (auto& build : builds) {
			if (!build.fence || build.fence > done)
				continue;
			if (build.timing && build.timing->frequency) {
				void* mapped = nullptr;
				const D3D12_RANGE read{ 0, 2 * sizeof(uint64_t) };
				if (SUCCEEDED(build.timing->readback->Map(0, &read, &mapped))) {
					const auto* ticks = static_cast<const uint64_t*>(mapped);
					if (ticks[1] >= ticks[0])
						DX12::WorkloadBudget().RecordGpu(DX12::BudgetGpuLane::Acceleration, double(ticks[1] - ticks[0]) * 1000.0 / double(build.timing->frequency));
					const D3D12_RANGE noWrite{ 0, 0 };
					build.timing->readback->Unmap(0, &noWrite);
				}
			}
			// A copy stays valid across revisions while its source is still the mesh's bottom level.
			if (!build.compacted.empty())
				ApplyCompaction(build);
			else if (build.generation == generation) {
				for (const auto& bottom : build.bottomLevels)
					bottoms[bottom->shape->mesh] = bottom;
				if (build.top)
					published = build.top;
				QueueCompaction(build);
			}
			build = {};
		}
	}

	void AccelerationScene::Reset()
	{
		++generation;
		target.reset();
		bottoms.clear();
		compactions.clear();
		topStale = false;
		published.reset();
		targetRevision = 0;
		targetScope = 0;
	}

	void AccelerationScene::Advance(std::shared_ptr<const SceneInputs> a_inputs)
	{
		budgetDeferred = false;
		workloadDeferred = false;
		if (!completion || !failure.empty())
			return;
		Retire();
		if (!failure.empty())
			return;
		if (!a_inputs || !a_inputs->residency || !a_inputs->residency->requested.front().scope)
			return;
		const uint32_t scope = a_inputs->residency->requested.front().scope;
		if (!target || targetRevision != a_inputs->geometryRevision || targetScope != scope) {
			if (targetScope && targetScope != scope)
				Reset();
			else {
				++generation;
				published.reset();
			}
			target = std::move(a_inputs);
			targetRevision = target->geometryRevision;
			targetScope = scope;
			std::unordered_set<Util::ContentHash::Hash128, DX12::MeshKeyHash> wanted;
			for (const auto& input : target->geometry)
				if (input)
					wanted.insert(input->mesh);
			std::erase_if(bottoms, [&](const auto& pair) {
				return !wanted.contains(pair.first);
			});
			// A dead entry holds its batch's buffer until the scene is current, which a refused allocation can prevent.
			std::erase_if(compactions, [&](const Compaction& pending) {
				return std::ranges::none_of(pending.sources, [&](const auto& source) { return IsLive(source); });
			});
		}
		if (!target)
			return;
		const bool current = published && published->geometryRevision == targetRevision && published->scope == targetScope;
		if (current && !topStale && compactions.empty())
			return;

		Build* available = nullptr;
		for (auto& build : builds)
			if (!build.allocator) {
				available = &build;
				break;
			}
		if (!available)
			return;
		try {
			std::unordered_set<Util::ContentHash::Hash128, DX12::MeshKeyHash> building, queued;
			for (const auto& build : builds)
				if (build.generation == generation)
					for (const auto& bottom : build.bottomLevels)
						building.insert(bottom->shape->mesh);
			std::vector<std::shared_ptr<const DX12::Shape>> missing;
			bool pending = false;
			for (const auto& input : target->geometry) {
				if (!input || bottoms.contains(input->mesh))
					continue;
				if (building.contains(input->mesh))
					pending = true;
				else if (queued.insert(input->mesh).second)
					missing.push_back(input);
			}
			if (!missing.empty()) {
				if (!DX12::WorkloadBudget().TryReserveGpu(DX12::BudgetGpuLane::Acceleration, true)) {
					workloadDeferred = true;
					return;
				}
				if (!BuildBottoms(*available, missing))
					*available = {};
				return;
			}
			if (pending)
				return;
			if (current) {
				const bool allowCompaction = compactions.empty() || DX12::WorkloadBudget().TryReserveGpu(DX12::BudgetGpuLane::Acceleration);
				if (!allowCompaction && !topStale) {
					workloadDeferred = true;
					return;
				}
				while (allowCompaction && !compactions.empty()) {
					const auto compaction = std::move(compactions.back());
					compactions.pop_back();
					try {
						if (BuildCompaction(*available, compaction))
							return;
					} catch (const AllocationDeferred&) {
						*available = {};  // A batch the budget refuses stays uncompacted.
					}
				}
				// One rebuild picks up every compacted batch.
				if (!topStale || std::ranges::any_of(builds, [](const auto& build) { return !build.compacted.empty(); }))
					return;
			}
			if (!std::ranges::any_of(builds, [&](const auto& build) {
					return build.generation == generation && build.top != nullptr;
				})) {
				if (BuildTop(*available))
					topStale = false;
				else
					*available = {};
			}
		} catch (const AllocationDeferred&) {
			// A refused rebuild of a published TLAS leaves the revision served.
			budgetDeferred = !current;
			if (!available->fence)
				*available = {};
		} catch (const std::exception& error) {
			failure = error.what();
			if (!available->fence)
				*available = {};
		}
	}

}
