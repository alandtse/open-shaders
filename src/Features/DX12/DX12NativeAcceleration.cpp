#include "DX12NativeAcceleration.h"
#include "AccelerationBatchPolicy.h"
#include "DX12GpuRetirement.h"
#include "GraphicsInterop.h"
#include "IlluminationCapture.h"
#include "IlluminationCoverage.h"
#include "IlluminationGeometry.h"
#include "IlluminationMotionData.h"
#include "NativeResourceUpload.h"
#include "SurfaceVisibilityDeadline.h"
#include "Utils/Logging.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <cstring>
#include <directx/d3dx12.h>
#include <limits>
#include <ranges>
#include <span>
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

		std::shared_ptr<const SceneInputs> InitialShadowScene(const std::shared_ptr<const SceneInputs>& source, bool coreOnly)
		{
			const auto base = source->ShadowShapes().size();
			auto initial = std::make_shared<SceneInputs>();
			initial->residency = source->residency;
			initial->preparedInstanceCount = initial->preparedShapes = source->preparedInstanceCount;
			initial->observedShapes = base - initial->preparedShapes;
			for (size_t index = 0; index < source->geometry.size(); ++index) {
				const auto& shape = source->geometry[index];
				const auto* material = shape->illumination.get();
				const bool cutout = !shape->alphaBaked && material && material->HasCutout();
				if (index >= base) {
					if (coreOnly || cutout || material->motion || !material->extraPlacements.empty())
						continue;
					++initial->illuminationOnly;
				}
				if (shape->casterSource.Valid())
					initial->casterSources.emplace(shape->casterSource.geometry, initial->geometry.size());
				initial->geometry.push_back(shape);
				initial->triangles += shape->indices.size() / 3;
				initial->movingVegetation += material && material->motion;
				initial->illuminationCutouts += cutout;
			}
			initial->pendingInstances = source->InstanceCount() - initial->InstanceCount();
			if (!initial->pendingInstances || initial->geometry.empty())
				return source;
			initial->geometryRevision = DX12::NextGeometryRevision();
			return initial;
		}
	}

	AccelerationScene::~AccelerationScene()
	{
		if (!completion)
			return;
		const uint64_t completed = completion->GetCompletedValue();
		if (completed == UINT64_MAX)
			return;

		std::array<Build, 2> retiring{};
		uint64_t lastSignalled = 0;
		bool needsDrain = false;
		bool inFlight = false;
		for (size_t i = 0; i < builds.size(); ++i) {
			const uint64_t fenceValue = builds[i].fence;
			if (!fenceValue || (fenceValue != UINT64_MAX && fenceValue <= completed))
				continue;
			if (fenceValue == UINT64_MAX)
				needsDrain = true;
			else
				lastSignalled = std::max(lastSignalled, fenceValue);
			retiring[i] = std::move(builds[i]);
			inFlight = true;
		}
		if (!inFlight)
			return;

		// A tail marker tracks ExecuteCommandLists whose Signal failed; if even the rescue marker fails, retain until device removal.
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
			if (Util::CaughtOutOfMemory())
				throw;
			Util::StoreFailure(failure, error.what());
			return false;
		}
	}

	winrt::com_ptr<ID3D12Resource> AccelerationScene::Buffer(uint64_t a_size, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_STATES a_state, const wchar_t* a_name) const
	{
		if (!a_size)
			throw std::runtime_error("Zero-size native acceleration allocation");
		const auto flags = a_heap == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(a_size, flags);
		const uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		if (!bytes || bytes == UINT64_MAX)
			throw std::runtime_error("Invalid native acceleration allocation");
		if (bytes > VideoMemoryBudget::Query(device.get(), 0).effectiveBytes)
			throw AllocationDeferred{};
		return Util::CreateNativeResource(device.get(), a_heap, desc, a_state, a_name);
	}

	void AccelerationScene::ReleaseReserve()
	{
		recent.clear();
		spareUpload = nullptr;
		spareScratch = nullptr;
	}

	winrt::com_ptr<ID3D12Resource> AccelerationScene::BuildBuffer(uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, const wchar_t* name)
	{
		if (illumination) {
			auto& spare = heap == D3D12_HEAP_TYPE_UPLOAD ? spareUpload : spareScratch;
			if (spare && spare->GetDesc().Width >= bytes)
				return std::move(spare);
			spare = nullptr;
		}
		return Buffer(bytes, heap, state, name);
	}

	void AccelerationScene::Begin(Build& a_build)
	{
		a_build.generation = generation;
		DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(a_build.allocator.put())));
		a_build.allocator->SetName(L"DX12NativeScene::AccelerationAllocator");
		DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_build.allocator.get(), nullptr, IID_PPV_ARGS(a_build.commands.put())));
		a_build.commands->SetName(L"DX12NativeScene::AccelerationCommands");
	}

	void AccelerationScene::Submit(Build& a_build)
	{
		ZoneScopedN("DX12::Acceleration::Submit");
		DX::ThrowIfFailed(a_build.commands->Close());
		ID3D12CommandList* commands[] = { a_build.commands.get() };
		backend.commandQueue->ExecuteCommandLists(1, commands);
		const uint64_t signalValue = nextFence + 1;
		const HRESULT signalResult = backend.commandQueue->Signal(completion.get(), signalValue);
		if (FAILED(signalResult)) {
			// A queued submission with a failed Signal has no valid completion marker, so retain Build and drain the direct queue during owned asynchronous retirement.
			a_build.fence = UINT64_MAX;
			DX::ThrowIfFailed(signalResult);
		}
		a_build.fence = signalValue;
		nextFence = signalValue;
	}

	bool AccelerationScene::BuildBottoms(Build& a_build, std::span<const std::shared_ptr<const DX12::Shape>> a_shapes)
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
		const uint64_t transientLimit = PendingSurfaceVisibilityDeadline() ? kBottomBatchDuringSurfaceBytes : kBottomBatchTransientBytes;
		const uint64_t allowance = VideoMemoryBudget::Query(device.get(), 0).effectiveBytes;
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

		a_build.sourceUpload = BuildBuffer(batch.sourceBytes, D3D12_HEAP_TYPE_UPLOAD,
			D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12NativeScene::RigidGeometryUpload");
		{
			Util::NativeUploadMapping mapping(a_build.sourceUpload.get());
			const D3D12_GPU_VIRTUAL_ADDRESS sourceAddress = a_build.sourceUpload->GetGPUVirtualAddress();
			for (size_t i = 0; i < planned.size(); ++i) {
				auto& entry = planned[i];
				const uint64_t source = batch.slices[i].source;
				mapping.Write(size_t(source), entry.shape->positions.data(), size_t(entry.vertexBytes));
				mapping.Write(size_t(source + entry.vertexBytes), entry.shape->indices.data(), entry.shape->indices.size() * sizeof(uint32_t));
				entry.triangle.Triangles.VertexBuffer.StartAddress = sourceAddress + source;
				entry.triangle.Triangles.IndexBuffer = sourceAddress + source + entry.vertexBytes;
			}
		}

		a_build.scratch = BuildBuffer(batch.scratchBytes, D3D12_HEAP_TYPE_DEFAULT,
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
		if (!target || target->geometry.empty() || target->InstanceCount() > kMaximumInstances)
			return false;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
		auto top = std::make_shared<TopLevel>();
		top->inputs = target;
		top->geometryRevision = targetRevision;
		top->scope = targetScope;
		top->producerFence = completion;
		const auto* previous = published && published->scope == targetScope ? published.get() : nullptr;
		instances.reserve(target->InstanceCount());
		top->bottoms.reserve(target->geometry.size());

		std::unordered_set<const BottomLevel*> counted;
		std::unordered_set<const ID3D12Resource*> resident, alphaResident;
		std::unordered_set<const BottomLevel*> alphaCounted;
		std::shared_ptr<VegetationInstances> vegetation;
		if (target->movingVegetation) {
			vegetation = std::make_shared<VegetationInstances>();
			vegetation->fixed.reserve(target->InstanceCount() - target->movingVegetation);
		}
		bool hasHitMaterials = false;
		UINT geometryIndex = 0;
		for (const auto& input : target->geometry) {
			const auto found = bottoms.find(input->mesh);
			if (found == bottoms.end())
				return false;
			D3D12_RAYTRACING_INSTANCE_DESC desc{};
			std::memcpy(desc.Transform, input->transform.data(), sizeof(desc.Transform));
			const bool prepared = geometryIndex < target->preparedInstanceCount;
			desc.InstanceID = geometryIndex++;
			desc.InstanceMask = StaticGeometryMask(prepared, input->primaryReceiver, input->shadowCaster, bool(input->illumination),
				input->illumination && input->illumination->HasTranslucent());
			desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
			if (!input->alphaBaked && input->illumination && input->illumination->HasCutout())
				desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
			desc.AccelerationStructure = found->second->acceleration->GetGPUVirtualAddress() + found->second->offset;
			const size_t first = instances.size();
			instances.push_back(desc);
			// Static hit records are indexed by InstanceID so all placements use one material and one BLAS.
			if (desc.InstanceMask == kIlluminationReceiver) {
				for (const auto& placement : input->illumination->extraPlacements) {
					std::memcpy(desc.Transform, placement.data(), sizeof(desc.Transform));
					instances.push_back(desc);
				}
			}
			if (vegetation)
				vegetation->Append(std::span(instances).subspan(first), input->illumination ? input->illumination->motion.get() : nullptr);
			hasHitMaterials |= bool(input->illumination);
			if (input->alphaBaked) {
				++top->alphaInstances;
				if (alphaCounted.insert(found->second.get()).second)
					++top->alphaUniqueBlas;
				if (alphaResident.insert(found->second->acceleration.get()).second)
					top->alphaBlasBytes += found->second->acceleration->GetDesc().Width;
			}
			if (counted.insert(found->second.get()).second)
				top->bottoms.push_back(found->second);
			if (resident.insert(found->second->acceleration.get()).second)
				top->blasBytes += found->second->acceleration->GetDesc().Width;
		}

		top->vegetation = std::move(vegetation);
		const uint64_t bytes = uint64_t(instances.size()) * sizeof(instances.front());
		a_build.sourceUpload = BuildBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD,
			D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12NativeScene::InstanceUpload");
		Util::WriteNativeUpload(a_build.sourceUpload.get(), instances.data(), size_t(bytes));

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
		a_build.scratch = BuildBuffer(info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_COMMON, L"DX12NativeScene::TLASScratch");
		a_build.top = std::move(top);
		Begin(a_build);
		if (hasHitMaterials) {
			try {
				if (previous && previous->inputs == target && previous->illumination)
					a_build.top->illumination = previous->illumination;
				else
					a_build.top->illumination = IlluminationGeometry::Build(device.get(), a_build.commands.get(), *target,
						hitGeometry.get(), a_build.hitUploads);
			} catch (const std::exception& error) {
				logger::warn("[Raytraced Illumination] Static hit data unavailable: {}", error.what());
			}
		}
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
		build.Inputs = inputs;
		build.DestAccelerationStructureData = a_build.top->acceleration->GetGPUVirtualAddress();
		build.ScratchAccelerationStructureData = a_build.scratch->GetGPUVirtualAddress();
		a_build.commands->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
		const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(a_build.top->acceleration.get());
		a_build.commands->ResourceBarrier(1, &barrier);
		Submit(a_build);
		a_build.top->producerValue = a_build.fence;
		// Shadow publication is cleared on placement changes. Keep immutable pages on the same producer queue.
		hitGeometry = a_build.top->illumination;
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
			if (!build.compacted.empty())
				ApplyCompaction(build);
			else if (build.generation == generation) {
				for (const auto& bottom : build.bottomLevels)
					bottoms[bottom->shape->mesh] = bottom;
				if (build.top)
					published = build.top;
				QueueCompaction(build);
			}
			if (illumination && build.generation == generation) {
				const auto retain = [](auto& spare, auto& resource) {
					if (resource && resource->GetDesc().Width <= kBottomBatchTransientBytes &&
					    (!spare || spare->GetDesc().Width < resource->GetDesc().Width))
						spare = std::move(resource);
				};
				retain(spareUpload, build.sourceUpload);
				retain(spareScratch, build.scratch);
			}
			build = {};
		}
	}

	void AccelerationScene::Reset()
	{
		++generation;
		target.reset();
		bottoms.clear();
		ReleaseReserve();
		pendingBottoms.clear();
		nextBottom = 0;
		compactions.clear();
		topStale = false;
		published.reset();
		hitGeometry.reset();
		targetRevision = 0;
		targetScope = 0;
		stalled = false;
	}

	bool AccelerationScene::CanRetryCore(const SceneInputs& inputs) const
	{
		return stalled && !published && target && target->residency == inputs.residency &&
		       target->illuminationOnly && !inputs.ShadowShapes().empty();
	}

	void AccelerationScene::Advance(std::shared_ptr<const SceneInputs> a_inputs)
	{
		budgetDeferred = false;
		if (!completion || !failure.empty())
			return;
		Retire();
		if (!failure.empty())
			return;
		if (!a_inputs || !a_inputs->residency || !a_inputs->residency->requested.front().scope)
			return;
		const uint32_t scope = a_inputs->residency->requested.front().scope;
		const auto isCurrent = [&] { return published && published->geometryRevision == targetRevision && published->scope == targetScope; };
		// A scene that changes faster than it builds would otherwise never be shown.
		const bool retryCore = CanRetryCore(*a_inputs);
		const bool retainCore = stalled && !published && target && target->residency == a_inputs->residency &&
		                        target->pendingInstances && !target->illuminationOnly;
		const bool unfinished = target && targetScope == scope && !stalled && !a_inputs->geometry.empty() && !isCurrent();
		if (!unfinished && !retainCore && (retryCore || !target || targetRevision != a_inputs->geometryRevision || targetScope != scope)) {
			if (targetScope && targetScope != scope)
				Reset();
			else {
				++generation;
				if (a_inputs->geometry.empty())
					published.reset();
			}
			stalled = false;
			// Publish solid blockers before vegetation. A budget stall can still fall back to the original shadow set.
			target = !published && a_inputs->illuminationOnly ? InitialShadowScene(a_inputs, retryCore) : std::move(a_inputs);
			targetRevision = target->geometryRevision;
			targetScope = scope;
			std::unordered_set<Util::ContentHash::Hash128, DX12::MeshKeyHash> wanted;
			if (illumination) {
				pendingBottoms.clear();
				nextBottom = 0;
				wanted.reserve(target->geometry.size());
				for (const auto& input : target->geometry) {
					if (!input || !wanted.insert(input->mesh).second || bottoms.contains(input->mesh))
						continue;
					if (auto cached = recent.extract(input->mesh); !cached.empty())
						bottoms.insert(std::move(cached));
					else
						pendingBottoms.push_back(input);
				}
				// One previous generation is enough for edge oscillation. Charge whole shared BLAS allocations.
				recent.clear();
				const auto freeBytes = VideoMemoryBudget::Query(device.get(), 0).effectiveBytes;
				constexpr uint64_t kRecentBytes = 64 * VideoMemoryBudget::kMiB, kReserveFactor = 8;
				auto remaining = std::min(kRecentBytes, freeBytes / kReserveFactor);
				std::unordered_set<ID3D12Resource*> retained;
				for (auto it = bottoms.begin(); it != bottoms.end();) {
					if (wanted.contains(it->first)) {
						++it;
						continue;
					}
					const auto& bottom = *it->second;
					const auto& shape = *bottom.shape;
					const uint64_t cost = (retained.contains(bottom.acceleration.get()) ? 0 : bottom.acceleration->GetDesc().Width) +
					                      shape.positions.size() * sizeof(float3) + shape.indices.size() * sizeof(uint32_t) + shape.ShadingBytes();
					if (cost <= remaining) {
						remaining -= cost;
						retained.insert(bottom.acceleration.get());
						recent.insert(bottoms.extract(it++));
					} else {
						it = bottoms.erase(it);
					}
				}
				TracyPlot("DX12.Illumination.RetainedBLAS", int64_t(recent.size()));
			} else {
				for (const auto& input : target->geometry)
					if (input)
						wanted.insert(input->mesh);
				std::erase_if(bottoms, [&](const auto& pair) {
					return !wanted.contains(pair.first);
				});
			}
			std::erase_if(compactions, [&](const Compaction& pending) {
				return std::ranges::none_of(pending.sources, [&](const auto& source) { return IsLive(source); });
			});
		}
		if (!target)
			return;
		const bool current = isCurrent();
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
			if (illumination) {
				const auto remaining = std::span(pendingBottoms).subspan(nextBottom);
				TracyPlot("DX12.Illumination.MissingBLAS", int64_t(remaining.size()));
				if (!remaining.empty()) {
					constexpr size_t kMaxPlanned = 1024;
					if (!BuildBottoms(*available, remaining.first(std::min(kMaxPlanned, remaining.size())))) {
						*available = {};
						stalled = true;
					} else {
						nextBottom += available->bottomLevels.size();
					}
					return;
				}
				if (std::ranges::any_of(builds, [&](const auto& build) {
						return build.generation == generation && !build.bottomLevels.empty() && build.compacted.empty();
					}))
					return;
			} else {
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
					if (!BuildBottoms(*available, missing)) {
						*available = {};
						stalled = true;
					}
					return;
				}
				if (pending)
					return;
			}
			if (current) {
				while (!compactions.empty()) {
					const auto compaction = std::move(compactions.back());
					compactions.pop_back();
					try {
						if (BuildCompaction(*available, compaction))
							return;
					} catch (const AllocationDeferred&) {
						*available = {};
					}
				}
				if (!topStale || std::ranges::any_of(builds, [](const auto& build) { return !build.compacted.empty(); }))
					return;
			}
			if (!std::ranges::any_of(builds, [&](const auto& build) {
					return build.generation == generation && build.top != nullptr;
				})) {
				if (BuildTop(*available)) {
					topStale = false;
				} else {
					*available = {};
					stalled = true;
				}
			}
		} catch (const AllocationDeferred&) {
			if (illumination)
				ReleaseReserve();
			budgetDeferred = !current;
			stalled = true;
			if (!available->fence)
				*available = {};
		} catch (const std::exception& error) {
			stalled = true;
			if (Util::CaughtOutOfMemory())
				budgetDeferred = !current;
			else
				Util::StoreFailure(failure, error.what());
			if (!available->fence)
				*available = {};
		}
	}

}
