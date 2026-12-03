#include "DX12NativeShadowTrace.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "NativeLightPublication.h"
#include "DX12TaskScheduler.h"
#include "../NativeLLF/NativeLLF.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <directx/d3dx12.h>
#include <ranges>
#include <stdexcept>
#include <tuple>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kRecords = kSurfaceLightRecordsPerEmitter;
		constexpr uint64_t kMaxShadowBytecodeBytes = 4 * VideoMemoryBudget::kMiB;
		constexpr uint32_t kShadowThreadGroupSize = 8;
		struct Constants
		{
			Matrix projectionInverse, viewInverse;
			float4 positionAdjust;
			uint32_t width, height, lightCount, frameIndex;
			uint32_t physicalWidth, physicalHeight, lightSlotCount;
			float reach, nearExclusionRadius;
			uint32_t overdrive, unifiedSurface;
		};
		static_assert(sizeof(Constants) <= D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		winrt::com_ptr<ID3D12Resource> UploadBuffer(ID3D12Device* device, UINT64 bytes)
		{
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
			winrt::com_ptr<ID3D12Resource> result;
			DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
				&desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(result.put())));
			return result;
		}
		void WriteUpload(ID3D12Resource* resource, const void* bytes, size_t count)
		{
			const D3D12_RANGE noRead{ 0, 0 };
			void* mapped = nullptr;
			DX::ThrowIfFailed(resource->Map(0, &noRead, &mapped));
			std::memcpy(mapped, bytes, count);
			resource->Unmap(0, nullptr);
		}
	}


	// GPU allocations are reusable independently of the BLAS owners in a
	// published frame. A consumer retains the latter through its trace fence.
	struct UnifiedSurfaceStorage
	{
		winrt::com_ptr<ID3D12Resource> acceleration, scratch, instances;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
		uint64_t readyValue = 0;
	};

	struct UnifiedSurfaceFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<UnifiedSurfaceStorage> storage;
		winrt::com_ptr<ID3D12Fence> fence;

		bool Completed() const
		{
			const auto finished = fence->GetCompletedValue();
			return finished != UINT64_MAX && storage->readyValue != 0 &&
				storage->readyValue != UINT64_MAX && finished >= storage->readyValue;
		}
	};

	struct UnifiedSurfaceState
	{
		GraphicsBackend backend;
		VideoMemoryBudget budget;
		winrt::com_ptr<ID3D12Fence> completion;
		uint64_t nextFence = 0;
		std::array<std::shared_ptr<UnifiedSurfaceStorage>, 4> slots;
		std::atomic<std::shared_ptr<const UnifiedSurfaceFrame>> submitted, published;
		std::atomic<bool> busy{ false };
		bool failureLogged = false;

		~UnifiedSurfaceState()
		{
			published.store(nullptr);
			if (auto pending = submitted.exchange(nullptr)) {
				const auto dependency = FencePoint(pending->fence.get(), pending->storage->readyValue);
				RetireAfterFences(std::pair{ backend.commandQueue, std::move(pending) },
					backend.d3d12Device, { dependency });
			}
			for (auto& slot : slots) {
				if (slot) {
					const auto dependency = FencePoint(completion.get(), slot->readyValue);
					RetireAfterFences(std::pair{ backend.commandQueue, std::move(slot) },
						backend.d3d12Device, { dependency });
				}
			}
		}

		void Build(std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> characters)
		{
			std::shared_ptr<UnifiedSurfaceStorage>* selected = nullptr;
			std::shared_ptr<UnifiedSurfaceFrame> next;
			bool executed = false;
			try {
				// One GPU build in flight; never wait for it on a CPU worker.
				if (const auto pending = submitted.load(std::memory_order_acquire)) {
					if (!pending->Completed())
						return;
					published.store(pending, std::memory_order_release);
					submitted.store(nullptr, std::memory_order_release);
				}
				auto device = backend.d3d12Device.try_as<ID3D12Device5>();
				if (!device || !backend.commandQueue || !scene || !characters || characters->casterInstances.empty())
					return;
				if (!completion)
					DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(completion.put())));
				if (completion->GetCompletedValue() == UINT64_MAX)
					return;
				for (auto& slot : slots)
					if (!slot || (slot.use_count() == 1 && GpuFenceRetired(completion.get(), slot->readyValue))) {
						selected = &slot;
						break;
					}
				if (!selected)
					return;

				// Reuse the existing static/actor/mover BLASes, never rebuild
				// geometry here. Static instances require a candidate test
				// for emitter exclusion. Dynamic instances remain opaque.
				const auto count = scene->bottoms.size() + characters->casterInstances.size();
				if (!count || count > ((1u << 24u) - 1u))
					return;
				std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
				instances.reserve(count);
				for (const auto& bottom : scene->bottoms) {
					if (!bottom || !bottom->shape || !bottom->acceleration)
						return;
					D3D12_RAYTRACING_INSTANCE_DESC instance{};
					std::memcpy(instance.Transform, bottom->shape->transform.data(), sizeof(instance.Transform));
					instance.InstanceMask = 0xff;
					instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE |
						D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
					instance.AccelerationStructure = bottom->acceleration->GetGPUVirtualAddress();
					instances.push_back(instance);
				}
				instances.insert(instances.end(), characters->casterInstances.begin(), characters->casterInstances.end());
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS input{};
				input.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
				input.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
				input.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				input.NumDescs = UINT(instances.size());
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
				device->GetRaytracingAccelerationStructurePrebuildInfo(&input, &info);
				if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
					return;
				const uint64_t instanceBytes = instances.size() * sizeof(instances.front());
				auto storage = *selected ? *selected : std::make_shared<UnifiedSurfaceStorage>();
				const auto fits = [](const auto& buffer, uint64_t bytes) {
					return buffer && buffer->GetDesc().Width >= bytes;
				};
				const bool newAcceleration = !fits(storage->acceleration, info.ResultDataMaxSizeInBytes);
				const bool newScratch = !fits(storage->scratch, info.ScratchDataSizeInBytes);
				const bool newInstances = !fits(storage->instances, instanceBytes);
				uint64_t required = 0;
				const auto add = [&](uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
					const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!allocation || allocation == UINT64_MAX || allocation > UINT64_MAX - required)
						throw std::runtime_error("Unified surface TLAS allocation unsupported");
					required += allocation;
				};
				constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				if (newAcceleration) add(info.ResultDataMaxSizeInBytes, uav);
				if (newScratch) add(info.ScratchDataSizeInBytes, uav);
				if (newInstances) add(instanceBytes, D3D12_RESOURCE_FLAG_NONE);
				if (required > 0 && required > budget.Query(device.get(), 0).effectiveBytes)
					return;

				const auto makeBuffer = [&](uint64_t bytes, D3D12_RESOURCE_STATES resourceState) {
					const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
					const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, uav);
					winrt::com_ptr<ID3D12Resource> result;
					DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
						&desc, resourceState, nullptr, IID_PPV_ARGS(result.put())));
					return result;
				};
				if (newAcceleration)
					storage->acceleration = makeBuffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
				if (newScratch)
					storage->scratch = makeBuffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				if (newInstances)
					storage->instances = UploadBuffer(device.get(), instanceBytes);
				WriteUpload(storage->instances.get(), instances.data(), size_t(instanceBytes));
				input.InstanceDescs = storage->instances->GetGPUVirtualAddress();
				next = std::make_shared<UnifiedSurfaceFrame>();
				next->scene = std::move(scene);
				next->characters = std::move(characters);
				next->storage = storage;
				next->fence = completion;
				storage->readyValue = 0;
				*selected = storage;
				if (!storage->allocator) {
					DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(storage->allocator.put())));
					DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
						storage->allocator.get(), nullptr, IID_PPV_ARGS(storage->commands.put())));
				} else {
					DX::ThrowIfFailed(storage->allocator->Reset());
					DX::ThrowIfFailed(storage->commands->Reset(storage->allocator.get(), nullptr));
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
				build.Inputs = input;
				build.DestAccelerationStructureData = storage->acceleration->GetGPUVirtualAddress();
				build.ScratchAccelerationStructureData = storage->scratch->GetGPUVirtualAddress();
				storage->commands->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
				const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(storage->acceleration.get());
				storage->commands->ResourceBarrier(1, &barrier);
				DX::ThrowIfFailed(storage->commands->Close());

				// Only producer dependencies. The static scene has already
				// completed and the actor/mover BLAS work was submitted.
				DX::ThrowIfFailed(backend.commandQueue->Wait(next->characters->readyFence.get(), next->characters->readyValue));
				storage->readyValue = UINT64_MAX;
				ID3D12CommandList* lists[]{ storage->commands.get() };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				executed = true;
				const auto value = ++nextFence;
				DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
				storage->readyValue = value;
				submitted.store(next, std::memory_order_release);
				failureLogged = false;
			} catch (...) {
				if (selected && *selected) {
					if (executed && next) {
						const auto rescue = ++nextFence;
						if (SUCCEEDED(backend.commandQueue->Signal(completion.get(), rescue)))
							next->storage->readyValue = rescue;
						const auto dependency = FencePoint(completion.get(), next->storage->readyValue);
						RetireAfterFences(std::move(next), backend.d3d12Device, { dependency });
					} else {
						selected->reset();
					}
				}
				if (!failureLogged) {
					failureLogged = true;
					logger::warn("[DX12NativeScene] Unified surface TLAS build failed: {}", Util::DescribeCurrentD3DException());
				}
			}
		}
	};

	namespace
	{
		std::shared_ptr<const UnifiedSurfaceFrame> AcquireUnifiedSurface(
			std::shared_ptr<UnifiedSurfaceState>& state, const GraphicsBackend& backend,
			const std::shared_ptr<const TopLevel>& scene,
			const std::shared_ptr<const CharacterCasterFrame>& characters, uint32_t frame)
		{
			if (!characters || !characters->Submitted(frame, scene->scope) || characters->casterInstances.empty()) {
				// Release old publications if no dynamic geometry is admitted.
				state.reset();
				return nullptr;
			}
			if (!state) {
				state = std::make_shared<UnifiedSurfaceState>();
				state->backend = backend;
			}
			const auto pending = state->submitted.load(std::memory_order_acquire);
			const auto completed = state->published.load(std::memory_order_acquire);
			const auto same = [&](const auto& p) { return p && p->scene == scene && p->characters == characters; };
			if (!same(pending) && !same(completed) && !state->busy.exchange(true, std::memory_order_acq_rel)) {
				try {
					const auto scheduler = DX12::GetTaskScheduler();
					if (!scheduler || !scheduler->TrySubmit(DX12::TaskLane::Acceleration,
						[retained = state, scene, characters] {
							retained->Build(scene, characters);
							retained->busy.store(false, std::memory_order_release);
						}))
						state->busy.store(false, std::memory_order_release);
				} catch (...) {
					state->busy.store(false, std::memory_order_release);
				}
			}
			const auto compatible = [&](const auto& p) {
				return p && p->scene == scene && p->characters &&
					frame - p->characters->frame <= 1u && p->Completed();
			};
			if (compatible(pending))
				return pending;
			return compatible(completed) ? completed : nullptr;
		}
	}

	struct ShadowMaskTrace::Warmup
	{
		ShadowMaskTrace prepared;
		std::atomic<bool> ready{ false };
	};

	void ShadowMaskTrace::Prepare(const GraphicsBackend& requested)
	{
		constexpr auto variant = ShadowTraceVariant(kShadowQualityRaw, true);
		if (pipelines[variant] || warmup)
			return;
		try {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return;
			auto job = std::make_shared<Warmup>();
			if (scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [job, requested] {
				try {
					job->prepared.Initialize(requested, ShadowTraceVariant(kShadowQualityRaw, true));
				} catch (...) {
					// Direct initialization remains available on first use.
				}
				job->ready.store(true, std::memory_order_release);
			}))
				warmup = std::move(job);
		} catch (...) {}
	}

	void ShadowMaskTrace::AdoptWarmup()
	{
		if (!warmup)
			return;
		auto job = std::move(warmup);
		constexpr auto variant = ShadowTraceVariant(kShadowQualityRaw, true);
		if (!job->ready.load(std::memory_order_acquire) || !job->prepared.pipelines[variant])
			return;
		// Transfer only initialized, immutable resources. No worker waits or joins.
		backend = std::move(job->prepared.backend);
		completion = std::move(job->prepared.completion);
		visibilityReady = std::move(job->prepared.visibilityReady);
		roots = std::move(job->prepared.roots);
		pipelines = std::move(job->prepared.pipelines);
	}

	ShadowMaskTrace::~ShadowMaskTrace()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			dependencies.push_back(FencePoint(slot->readyFence ? slot->readyFence.get() : completion.get(), slot->readyValue));
			RetireAfterFences(std::tuple{ roots[slot->pipelineVariant >= kShadowVariantCount], pipelines[slot->pipelineVariant], std::move(slot) }, backend.d3d12Device, std::move(dependencies));
		}
	}

	void ShadowMaskTrace::Initialize(const GraphicsBackend& requested, uint32_t variant)
	{
		if (pipelines[variant])
			return;
		if (!completion)
			backend = requested;
		auto* device = backend.d3d12Device.get();
		if (!device || !backend.commandQueue)
			throw std::runtime_error("DX12 Native Scene queue unavailable");
		const bool slices = variant >= kShadowVariantCount;
		auto& root = roots[slices];
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "ShadowRTRawSlices.dxil", kMaxShadowBytecodeBytes);

		D3D12_DESCRIPTOR_RANGE ranges[3]{};
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slices ? 2u : 1u, 0, 0, 0 };
		ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0 };
		D3D12_ROOT_PARAMETER params[6]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;  // t0 TLAS
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = { 1, &ranges[0] };  // t1 raster depth
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &ranges[1] };  // u0 raw mask
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 2;  // t2 light records
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[4].Descriptor.ShaderRegister = 0;  // b0 camera and sample settings
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[5].DescriptorTable = { 1, &ranges[2] };  // t3 immutable world-space cluster words
		const D3D12_ROOT_SIGNATURE_DESC signature{
			UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE
		};
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
			serialized.put(), errors.put()));
		auto newRoot = root;
		if (!newRoot)
			DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(),
				serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
		pipelineDesc.pRootSignature = newRoot.get();
		pipelineDesc.CS = { shader.data(), shader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(newPipeline.put())));
		auto newCompletion = completion;
		if (!newCompletion)
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newCompletion.put())));
		if (slices && !visibilityReady.fence12)
			visibilityReady.Create(device, backend.d3d11Device.get(), "DX12NativeScene::LightVisibilityReady");
		root = std::move(newRoot);
		pipelines[variant] = std::move(newPipeline);
		completion = std::move(newCompletion);
	}

	void ShadowMaskTrace::BeginFrame(uint32_t frame)
	{
		if (current && current->frame != frame)
			current.reset();
		if (!completion)
			return;
		const uint64_t finished = completion->GetCompletedValue();
		if (finished == UINT64_MAX)
			return;
		for (auto& slot : slots) {
			if (!slot || slot->readyValue == UINT64_MAX || slot->readyValue > finished)
				continue;
			// A completed visibility texture no longer needs its character TLAS.
			slot->characters.reset();
			slot->unified.reset();
			slot->clusterOwner.reset();
			if (slot.use_count() == 1) {
				slot->raster.reset();
				slot->scene.reset();
			}
		}
	}

	void ShadowMaskTrace::Dispatch(const GraphicsBackend& requested,
		std::shared_ptr<const RasterFrame> raster, std::shared_ptr<const TopLevel> scene,
		const NativeLLF::Frame& inventory, uint32_t frame, const ShadowTraceControls& controls)
	{
		const auto& lights = inventory.nativeLights;
		if (current && current->frame == frame)
			return;
		current.reset();
		ReportSkipped(Outcome::None);
		constexpr auto quality = kShadowQualityRaw;
		constexpr bool slices = true;
		const auto variant = ShadowTraceVariant(quality, slices);
		const auto& pipeline = pipelines[variant];
		if (initializationFailed[variant]) {
			return ReportSkipped(Outcome::InitializationFailed);
		}
		if (!raster || !raster->depth || !raster->depth->resource || !raster->readyFence ||
			!raster->cameraValid) {
			return ReportSkipped(Outcome::NoRaster);
		}
		if (!scene || !scene->acceleration || !scene->producerFence) {
			return ReportSkipped(Outcome::NoScene);
		}
		if (!controls.clusters.resource || !controls.clusters.owner)
			return ReportSkipped(Outcome::NoClusters);
		const auto unified = AcquireUnifiedSurface(unifiedState, requested, scene, controls.characters, frame);
		if (lights.empty() || inventory.surfaceEmitters.size() != lights.size()) {
			return ReportSkipped(Outcome::NoLights);
		}
		std::shared_ptr<ShadowMaskFrame> attempted;
		bool submitted = false;
		try {
			AdoptWarmup();
			Initialize(requested, variant);
			const uint64_t finished = completion->GetCompletedValue();
			if (finished == UINT64_MAX)
				return ReportSkipped(Outcome::Failed);
			// Retire idle experimental allocations when leaving the experiment.
			if (!slices) {
				for (auto& slot : slots)
					if (slot && slot->lightVisibility && slot.use_count() == 1 && slot->readyValue <= finished)
						slot.reset();
			}
			auto it = std::ranges::find_if(slots, [&](const auto& slot) {
				if (!slot)
					return true;
				return slot.use_count() == 1 && slot->readyValue <= finished;
			});
			if (it == slots.end()) {
				return ReportSkipped(Outcome::NoFreeSlot);
			}
			auto& slot = *it;
			const UINT width = controls.viewportWidth, height = controls.viewportHeight;
			if (!width || !height || width > raster->width || height > raster->height) {
				return ReportSkipped(Outcome::ViewportMismatch);
			}
			const uint32_t maskWidth = ShadowPhysicalWidth(ShadowLogicalExtent(width, quality), quality);
			const uint32_t maskHeight = ShadowLogicalExtent(height, quality);
			const uint32_t lightCount = uint32_t(std::min(lights.size(), size_t(kMaxShadowLights)));
			const uint64_t lightBytes = uint64_t(std::bit_ceil(lightCount)) * kRecords * sizeof(std::array<float, 4>);
			const uint32_t lightSlotCount = ShadowVisibilityCount(lightCount, slices);
			// Always create an array SRV, including when only one light is submitted.
			const uint32_t lightCapacity = ShadowVisibilityCapacity(lightSlotCount);
			const bool fresh = !slot || slot->maskWidth != maskWidth || slot->maskHeight != maskHeight ||
			                   slot->pipelineVariant != variant || slot->lightVisibilityCapacity != lightCapacity;
			if (fresh) {
				auto replacement = std::make_shared<ShadowMaskFrame>();
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R32G32_FLOAT };
				DX::ThrowIfFailed(requested.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
					throw std::runtime_error("Offload mask format unavailable");
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(
					DXGI_FORMAT_R32G32_FLOAT, maskWidth, maskHeight, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				uint64_t allocation = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!allocation || allocation == UINT64_MAX)
					throw std::runtime_error("Native shadowmask allocation unsupported");
				if (slices) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT sliceSupport{ DXGI_FORMAT_R32_UINT };
					DX::ThrowIfFailed(requested.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sliceSupport, sizeof(sliceSupport)));
					if (!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
						!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS) || !(sliceSupport.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
						throw std::runtime_error("Native light visibility format unavailable");
					const auto sliceDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, maskWidth, maskHeight,
						static_cast<UINT16>(lightCapacity), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
					const uint64_t sliceBytes = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &sliceDesc).SizeInBytes;
					if (!sliceBytes || sliceBytes == UINT64_MAX || allocation > UINT64_MAX - sliceBytes)
						throw std::runtime_error("Native light visibility allocation unsupported");
					allocation += sliceBytes;
				}
				uint64_t tracked = 0;
				for (const auto& existing : slots) {
					if (!existing)
						continue;
					if (tracked > UINT64_MAX - existing->allocationBytes)
						throw std::runtime_error("Native shadowmask size overflow");
					tracked += existing->allocationBytes;
				}
				const uint64_t allowance = videoBudget.Query(requested.d3d12Device.get(), tracked).effectiveBytes;
				if (allocation > allowance || tracked > allowance - allocation)
					throw std::runtime_error("Native shadowmask allocation deferred by DXGI budget");
				replacement->allocationBytes = allocation;
				replacement->pipelineVariant = variant;
				replacement->lightVisibilityCapacity = lightCapacity;
				DX::ThrowIfFailed(requested.d3d12Device->CreateCommittedResource(&heap,
					D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					nullptr, IID_PPV_ARGS(replacement->mask.put())));
				replacement->mask->SetName(L"DX12NativeScene::RawShadowMask");
				if (slices) {
					D3D11_TEXTURE2D_DESC sliceDesc{};
					sliceDesc.Width = maskWidth;
					sliceDesc.Height = maskHeight;
					sliceDesc.MipLevels = 1;
					sliceDesc.ArraySize = lightCapacity;
					sliceDesc.Format = DXGI_FORMAT_R32_UINT;
					sliceDesc.SampleDesc.Count = 1;
					sliceDesc.Usage = D3D11_USAGE_DEFAULT;
					sliceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					replacement->lightVisibility = std::make_unique<WrappedResource>(sliceDesc,
						requested.d3d11Device.get(), requested.d3d12Device.get(), "DX12NativeScene::LightVisibility");
				}
				D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
				descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
				descriptors.NumDescriptors = slices ? 4u : 3u;
				DX::ThrowIfFailed(requested.d3d12Device->CreateDescriptorHeap(
					&descriptors, IID_PPV_ARGS(replacement->descriptors.put())));
				if (slices) {
					descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
					descriptors.NumDescriptors = 1;
					DX::ThrowIfFailed(requested.d3d12Device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(replacement->clearDescriptors.put())));
				}
				replacement->cameraUpload = UploadBuffer(requested.d3d12Device.get(), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
				replacement->lightUpload = UploadBuffer(requested.d3d12Device.get(), lightBytes);
				DX::ThrowIfFailed(requested.d3d12Device->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(replacement->allocator.put())));
				DX::ThrowIfFailed(requested.d3d12Device->CreateCommandList(0,
					D3D12_COMMAND_LIST_TYPE_DIRECT, replacement->allocator.get(),
					pipeline.get(), IID_PPV_ARGS(replacement->commands.put())));
				slot = std::move(replacement);
			} else {
				if (!slot->lightUpload || slot->lightUpload->GetDesc().Width < lightBytes) {
					slot->uploadedInventoryRevision = 0;
					slot->lightUpload = UploadBuffer(requested.d3d12Device.get(), lightBytes);
				}
				DX::ThrowIfFailed(slot->allocator->Reset());
				DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			}
			slot->readyValue = UINT64_MAX;
			slot->readyFence = completion;
			attempted = slot;
			// Retain the arguments locally for a combined-mask retry if the optional producer fails.
			slot->raster = raster;
			slot->scene = scene;
			slot->unified = unified;
			slot->clusterOwner = controls.clusters.owner;
			slot->characters = unified ? unified->characters : nullptr;
			slot->frame = frame;
			slot->width = width;
			slot->height = height;
			slot->maskWidth = maskWidth;
			slot->maskHeight = maskHeight;
			slot->quality = quality;
			slot->lightVisibilityValue = 0;
			slot->visibilityLightCount = lightSlotCount;
			const Constants camera{
				slot->raster->camera.CameraProjInverse,
				slot->raster->camera.CameraViewInverse,
				slot->raster->camera.CameraPosAdjust,
				width, height, lightCount, frame, maskWidth, maskHeight, lightSlotCount,
				controls.reach, controls.nearExclusionRadius, controls.overdrive ? 1u : 0u, slot->unified ? 1u : 0u
			};
			WriteUpload(slot->cameraUpload.get(), &camera, sizeof(camera));

			// The asynchronous NativeLLF producer already packed the records.
			if (slot->uploadedInventoryRevision != inventory.revision) {
				WriteUpload(slot->lightUpload.get(), inventory.surfaceEmitters.data(), size_t(lightCount) * sizeof(PackedNativeSurfaceLight));
				slot->uploadedInventoryRevision = inventory.revision;
			}
			slot->debugLights.clear();
			slot->debugPreparedCount = 0;
			if (controls.captureDebugLights) {
				slot->debugLights.assign(lights.begin(), lights.begin() + lightCount);
				slot->debugPreparedCount = std::min(controls.debugPreparedCount, lightCount);
			}

			const UINT step = requested.d3d12Device->GetDescriptorHandleIncrementSize(
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC depth{};
			depth.Format = DXGI_FORMAT_R32_FLOAT;
			depth.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			depth.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			depth.Texture2D.MipLevels = 1;
			requested.d3d12Device->CreateShaderResourceView(
				slot->raster->depth->resource.get(), &depth, cpu);
			cpu.ptr += step;
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = DXGI_FORMAT_R32G32_FLOAT;
			uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			requested.d3d12Device->CreateUnorderedAccessView(slot->mask.get(), nullptr, &uav, cpu);

			ID3D12Resource* lightMask = slices ? slot->lightVisibility->resource.get() : nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE clearCpu{};
			if (slices) {
				cpu.ptr += step;
				D3D12_UNORDERED_ACCESS_VIEW_DESC lightUav{};
				lightUav.Format = DXGI_FORMAT_R32_UINT;
				lightUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				lightUav.Texture2DArray.ArraySize = lightCapacity;
				clearCpu = slot->clearDescriptors->GetCPUDescriptorHandleForHeapStart();
				requested.d3d12Device->CreateUnorderedAccessView(lightMask, nullptr, &lightUav, cpu);
				requested.d3d12Device->CreateUnorderedAccessView(lightMask, nullptr, &lightUav, clearCpu);
			}
			cpu.ptr += step;
			D3D12_SHADER_RESOURCE_VIEW_DESC clusterView{};
			clusterView.Format = DXGI_FORMAT_R32_UINT;
			clusterView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			clusterView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			clusterView.Texture2D.MipLevels = 1;
			requested.d3d12Device->CreateShaderResourceView(controls.clusters.resource, &clusterView, cpu);
			auto* command = slot->commands.get();
			ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
			command->SetDescriptorHeaps(1, heaps);
			command->SetComputeRootSignature(roots[slices].get());
			command->SetPipelineState(pipeline.get());
			command->SetComputeRootShaderResourceView(0, (slot->unified ? slot->unified->storage->acceleration : slot->scene->acceleration)->GetGPUVirtualAddress());
			auto gpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
			command->SetComputeRootDescriptorTable(1, gpu);
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(2, gpu);
			command->SetComputeRootShaderResourceView(3, slot->lightUpload->GetGPUVirtualAddress());
			command->SetComputeRootConstantBufferView(4, slot->cameraUpload->GetGPUVirtualAddress());
			gpu.ptr += (slices ? 2ull : 1ull) * step;
			command->SetComputeRootDescriptorTable(5, gpu);

			const auto depthStart = CD3DX12_RESOURCE_BARRIER::Transition(
				slot->raster->depth->resource.get(), D3D12_RESOURCE_STATE_COMMON,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			command->ResourceBarrier(1, &depthStart);
			if (!fresh) {
				const auto maskStart = CD3DX12_RESOURCE_BARRIER::Transition(
					slot->mask.get(), D3D12_RESOURCE_STATE_COMMON,
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				command->ResourceBarrier(1, &maskStart);
			}
			if (slices) {
				const auto start = CD3DX12_RESOURCE_BARRIER::Transition(lightMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				command->ResourceBarrier(1, &start);
				auto lightGpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
				lightGpu.ptr += 2ull * step;
				constexpr UINT lit[4]{};
				command->ClearUnorderedAccessViewUint(lightGpu, clearCpu, lightMask, lit, 0, nullptr);
				const auto cleared = CD3DX12_RESOURCE_BARRIER::UAV(lightMask);
				command->ResourceBarrier(1, &cleared);
			}
			command->Dispatch((maskWidth + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize,
				(maskHeight + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize, 1);
			const auto uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(slot->mask.get());
			command->ResourceBarrier(1, &uavBarrier);
			if (slices) {
				const auto written = CD3DX12_RESOURCE_BARRIER::UAV(lightMask);
				command->ResourceBarrier(1, &written);
				const auto end = CD3DX12_RESOURCE_BARRIER::Transition(lightMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				command->ResourceBarrier(1, &end);
			}
			const std::array end{
				CD3DX12_RESOURCE_BARRIER::Transition(slot->mask.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->raster->depth->resource.get(),
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
			};
			command->ResourceBarrier(UINT(end.size()), end.data());
			DX::ThrowIfFailed(command->Close());

			// These are queue-side dependencies, never CPU waits or render-thread stalls.
			DX::ThrowIfFailed(requested.commandQueue->Wait(slot->raster->readyFence.get(), slot->raster->readyValue));
			DX::ThrowIfFailed(requested.commandQueue->Wait(slot->scene->producerFence.get(), slot->scene->producerValue));
			ID3D12CommandList* lists[]{ command };
			requested.commandQueue->ExecuteCommandLists(1, lists);
			submitted = true;
			if (slices) {
				const auto ready = visibilityReady.Next();
				DX::ThrowIfFailed(requested.commandQueue->Signal(visibilityReady.fence12.get(), ready));
				slot->lightVisibilityFence = visibilityReady.fence11;
				slot->lightVisibilityValue = ready;
			}
			const uint64_t value = nextFence + 1;
			DX::ThrowIfFailed(requested.commandQueue->Signal(completion.get(), value));
			nextFence = value;
			slot->readyValue = value;
			current = slot;
			lastLightCount.store(lightCount, std::memory_order_relaxed);
			lastVisibilityCount.store(lightSlotCount, std::memory_order_relaxed);
			lastOutcome.store(Outcome::Dispatched, std::memory_order_relaxed);
			failureLogged = false;
		} catch (...) {
			ReportSkipped(Outcome::Failed);
			initializationFailed[variant] = !pipeline;
			if (attempted) {
				if (submitted && completion && backend.commandQueue) {
					// ExecuteCommandLists succeeded. A queue-tail marker retires the
					// submission even if its original Signal failed.
					const uint64_t rescue = nextFence + 1;
					if (const HRESULT hr = backend.commandQueue->Signal(completion.get(), rescue); SUCCEEDED(hr)) {
						nextFence = rescue;
						attempted->readyValue = rescue;
					} else {
						logger::warn("[DX12NativeScene] Shadow recovery signal failed; retaining slot: {}", DX::com_exception(hr).what());
					}
				} else if (!submitted) {
					attempted->readyValue = 0;
					attempted->raster.reset();
					attempted->scene.reset();
					attempted->characters.reset();
					attempted->unified.reset();
					attempted->clusterOwner.reset();
					// A recorded but unsubmitted fresh resource still has its initial state.
					// Drop this slot rather than reuse it with the submitted-state assumption.
					if (slices) {
						for (auto& entry : slots)
							if (entry == attempted)
								entry.reset();
					}
				}
			}
			if (!failureLogged) {
				failureLogged = true;
				logger::warn("[DX12NativeScene] Shadow dispatch failed: {}", Util::DescribeCurrentD3DException());
			}
		}
	}

}
