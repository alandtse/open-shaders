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
#include <cstddef>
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
			Matrix projectionInverse, viewInverse, viewProjection;
			float4 positionAdjust;
			uint32_t width, height, lightCount, atlasWords;
			float reach, nearExclusionRadius;
			uint32_t overdrive, unifiedSurface, halfAtlasWords;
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
		if (pipeline || warmup)
			return;
		try {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return;
			auto job = std::make_shared<Warmup>();
			if (scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [job, requested] {
				try {
					job->prepared.Initialize(requested);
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
		if (!job->ready.load(std::memory_order_acquire) || !job->prepared.pipeline)
			return;
		// Transfer only initialized, immutable resources. No worker waits or joins.
		backend = std::move(job->prepared.backend);
		completion = std::move(job->prepared.completion);
		root = std::move(job->prepared.root);
		pipeline = std::move(job->prepared.pipeline);
		halfPipeline = std::move(job->prepared.halfPipeline);
		spatialPipeline = std::move(job->prepared.spatialPipeline);
	}

	ShadowMaskTrace::~ShadowMaskTrace()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			dependencies.push_back(FencePoint(slot->readyFence ? slot->readyFence.get() : completion.get(), slot->readyValue));
			RetireAfterFences(std::tuple{ root, pipeline, halfPipeline, spatialPipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
		}
	}

	void ShadowMaskTrace::Initialize(const GraphicsBackend& requested)
	{
		if (pipeline)
			return;
		if (!completion)
			backend = requested;
		auto* device = backend.d3d12Device.get();
		if (!device || !backend.commandQueue)
			throw std::runtime_error("DX12 Native Scene queue unavailable");
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "ShadowRTCompact.dxil", kMaxShadowBytecodeBytes);

		D3D12_DESCRIPTOR_RANGE ranges[4]{};
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0 };
		ranges[3] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 0, 0 };
		D3D12_ROOT_PARAMETER params[7]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;  // t0 TLAS
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = { 1, &ranges[0] };  // t1 raster depth
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &ranges[1] };  // u0 compact atlas
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 2;  // t2 light records
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[4].Descriptor.ShaderRegister = 0;  // b0 camera and sample settings
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[5].DescriptorTable = { 1, &ranges[2] };  // t3 immutable world-space cluster words
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[6].DescriptorTable = { 1, &ranges[3] };  // t4 half atlas (reconstruction only)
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
		const auto makePipeline = [&](const char* name) {
			const auto code = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / name, kMaxShadowBytecodeBytes);
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			desc.pRootSignature = newRoot.get();
			desc.CS = { code.data(), code.size() };
			winrt::com_ptr<ID3D12PipelineState> result;
			DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(result.put())));
			return result;
		};
		auto newHalf = makePipeline("ShadowRTPerformance.dxil");
		auto newSpatial = makePipeline("ShadowRTSpatial3x3.dxil");
		auto newCompletion = completion;
		if (!newCompletion)
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newCompletion.put())));
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
		halfPipeline = std::move(newHalf);
		spatialPipeline = std::move(newSpatial);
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
		// Keep the newest completed publication, plus any frame already
		// borrowed by DX11. Older cluster/depth leases must not occupy the
		// entire three-slot world-cluster producer pool.
		const ShadowMaskFrame* newest = nullptr;
		for (const auto& slot : slots) {
			if (slot && slot->published && slot->generation == generation &&
				slot->readyValue && slot->readyValue <= finished && frame - slot->frame <= kSurfaceHistoryFrames &&
				(!newest || frame - slot->frame < frame - newest->frame))
				newest = slot.get();
		}
		for (auto& slot : slots) {
			if (!slot || slot->readyValue == UINT64_MAX || slot->readyValue > finished)
				continue;
			slot->characters.reset();
			slot->unified.reset();
			slot->scene.reset();
			if (slot->published && slot->generation == generation && !slot->demandSampled && slot->demandReadback) {
				const D3D12_RANGE read{ 0, slot->performance ? D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT + sizeof(uint32_t) : sizeof(uint32_t) };
				void* mapped = nullptr;
				if (SUCCEEDED(slot->demandReadback->Map(0, &read, &mapped))) {
					uint32_t demand = 0;
					std::memcpy(&demand, mapped, sizeof(demand));
					uint32_t halfDemand = 0;
					if (slot->performance)
						std::memcpy(&halfDemand, static_cast<const std::byte*>(mapped) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, sizeof(halfDemand));
					const D3D12_RANGE noWrite{ 0, 0 };
					slot->demandReadback->Unmap(0, &noWrite);
					slot->demandSampled = true;
					if (requestedWidth == slot->width && requestedHeight == slot->height) {
						requestedWords = std::max(requestedWords, uint64_t(demand));
						if (slot->performance)
							requestedHalfWords = std::max(requestedHalfWords, uint64_t(halfDemand));
						lastDemandWords.store(demand, std::memory_order_relaxed);
						lastCapacityWords.store(slot->atlasRows * kSurfaceAtlasWidth -
							kSurfaceHeaderWords - slot->width * slot->height, std::memory_order_relaxed);
					}
				}
			}
			// Historical depth and cluster leases must survive DX11 consumption.
			if (slot.use_count() == 1 && slot.get() != newest) {
				slot->published = false;
				slot->raster.reset();
				slot->clusterOwner.reset();
				slot->clusterView = nullptr;
			}
		}
	}

	std::shared_ptr<const ShadowMaskFrame> ShadowMaskTrace::GetCompleted(uint32_t frame,
		const NativeLLF::Frame& inventory, const TopLevel& scene) const
	{
		std::shared_ptr<const ShadowMaskFrame> best;
		for (const auto& slot : slots) {
			if (!slot || !slot->published || slot->generation != generation ||
				frame - slot->frame > kSurfaceHistoryFrames || slot->scope != inventory.scope ||
				slot->cell != inventory.cell || slot->sceneIdentity != inventory.sceneIdentity ||
				slot->contextEpoch != inventory.contextEpoch || slot->geometryRevision != scene.geometryRevision ||
				!slot->raster || !slot->clusterOwner || !slot->clusterView || !slot->lightVisibility ||
				!slot->readyFence || !slot->readyValue || slot->readyValue == UINT64_MAX)
				continue;
			const auto finished = slot->readyFence->GetCompletedValue();
			if (finished == UINT64_MAX || finished < slot->readyValue)
				continue;
			if (!best || frame - slot->frame < frame - best->frame)
				best = slot;
		}
		return best;
	}

	void ShadowMaskTrace::Dispatch(const GraphicsBackend& requested,
		std::shared_ptr<const RasterFrame> raster, std::shared_ptr<const TopLevel> scene,
		const NativeLLF::Frame& inventory, uint32_t frame, const ShadowTraceControls& controls)
	{
		if (current && current->frame == frame)
			return;
		current.reset();
		ReportSkipped(Outcome::None);
		if (initializationFailed)
			return ReportSkipped(Outcome::InitializationFailed);
		if (!raster || !raster->depth || !raster->depth->resource || !raster->readyFence || !raster->cameraValid)
			return ReportSkipped(Outcome::NoRaster);
		if (!scene || !scene->acceleration || !scene->producerFence)
			return ReportSkipped(Outcome::NoScene);
		if (!controls.clusters.resource || !controls.clusters.owner || !controls.clusters.srv)
			return ReportSkipped(Outcome::NoClusters);
		const auto& lights = inventory.nativeLights;
		if (lights.empty() || inventory.surfaceEmitters.size() != lights.size())
			return ReportSkipped(Outcome::NoLights);
		const auto unified = AcquireUnifiedSurface(unifiedState, requested, scene, controls.characters, frame);
		std::shared_ptr<ShadowMaskFrame> attempted;
		bool submitted = false;
		try {
			AdoptWarmup();
			Initialize(requested);
			const uint64_t finished = completion->GetCompletedValue();
			if (finished == UINT64_MAX)
				return ReportSkipped(Outcome::Failed);
			auto it = slots.end();
			for (auto candidate = slots.begin(); candidate != slots.end(); ++candidate) {
				if (!*candidate) {
					it = candidate;
					break;
				}
				if (candidate->use_count() == 1 && (*candidate)->readyValue <= finished &&
					(it == slots.end() || frame - (*candidate)->frame > frame - (*it)->frame))
					it = candidate;
			}
			if (it == slots.end())
				return ReportSkipped(Outcome::NoFreeSlot);
			auto& slot = *it;
			const uint32_t width = controls.viewportWidth, height = controls.viewportHeight;
			if (!width || !height || width > raster->width || height > raster->height)
				return ReportSkipped(Outcome::ViewportMismatch);
			const uint64_t pixels = uint64_t(width) * height;
			const uint64_t maxWords = uint64_t(kSurfaceAtlasWidth) * kSurfaceMaxAtlasRows;
			if (pixels + kSurfaceHeaderWords >= maxWords || pixels * (1u + kMaxLightVisibilitySlots / 32u) + kSurfaceHeaderWords > UINT32_MAX)
				return ReportSkipped(Outcome::ViewportMismatch);
			const uint32_t lightCount = uint32_t(std::min({ lights.size(), size_t(kMaxShadowLights), size_t(kMaxLightVisibilitySlots) }));
			const uint64_t lightBytes = uint64_t(std::bit_ceil(lightCount)) * kRecords * sizeof(std::array<float, 4>);
			if (requestedWidth != width || requestedHeight != height) {
				requestedWidth = width;
				requestedHeight = height;
				requestedWords = pixels;
				requestedHalfWords = 0;
			}
			const uint64_t demand = std::max(pixels, requestedWords);
			const uint32_t rows = SurfaceAtlasRows(pixels, demand + demand / 8u);
			bool fresh = !slot || slot->width != width || slot->height != height || slot->atlasRows < rows;
			if (fresh) {
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kSurfaceAtlasWidth, rows,
					1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
				const auto allocation = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				const auto allowance = videoBudget.Query(requested.d3d12Device.get(), 0).effectiveBytes;
				if (!allocation || allocation == UINT64_MAX || allocation > allowance) {
					// Under pressure keep a compatible allocation. Overflow
					// receivers are explicitly unavailable, never misaddressed.
					if (!slot || slot->width != width || slot->height != height)
						return ReportSkipped(Outcome::Failed);
					fresh = false;
				} else {
					auto replacement = std::make_shared<ShadowMaskFrame>();
					D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R32_UINT };
					DX::ThrowIfFailed(requested.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
					if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
						!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD) ||
						!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
						throw std::runtime_error("Compact surface visibility format unavailable");
					const D3D11_TEXTURE2D_DESC atlasDesc{ kSurfaceAtlasWidth, rows, 1, 1, DXGI_FORMAT_R32_UINT,
						{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
					replacement->lightVisibility = std::make_unique<WrappedResource>(atlasDesc,
						requested.d3d11Device.get(), requested.d3d12Device.get(), "DX12NativeScene::CompactVisibility");
					replacement->atlasRows = rows;
					replacement->allocationBytes = allocation;
					D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
					descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
					descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
					descriptors.NumDescriptors = 5;
					DX::ThrowIfFailed(requested.d3d12Device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(replacement->descriptors.put())));
					descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
					descriptors.NumDescriptors = 2;
					DX::ThrowIfFailed(requested.d3d12Device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(replacement->clearDescriptors.put())));
					replacement->cameraUpload = UploadBuffer(requested.d3d12Device.get(), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
					replacement->lightUpload = UploadBuffer(requested.d3d12Device.get(), lightBytes);
					const auto readbackHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
					const auto readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
					DX::ThrowIfFailed(requested.d3d12Device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE,
						&readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(replacement->demandReadback.put())));
					DX::ThrowIfFailed(requested.d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
						IID_PPV_ARGS(replacement->allocator.put())));
					DX::ThrowIfFailed(requested.d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
						replacement->allocator.get(), pipeline.get(), IID_PPV_ARGS(replacement->commands.put())));
					slot = std::move(replacement);
				}
			}
			if (!fresh) {
				attempted = slot;
				slot->published = false;
				if (!slot->lightUpload || slot->lightUpload->GetDesc().Width < lightBytes) {
					slot->uploadedInventoryRevision = 0;
					slot->lightUpload = UploadBuffer(requested.d3d12Device.get(), lightBytes);
				}
				DX::ThrowIfFailed(slot->allocator->Reset());
				DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			}
			attempted = slot;
			slot->published = false;
			const uint32_t halfWidth = ShadowLogicalExtent(width, kShadowQualityOffloading), halfHeight = ShadowLogicalExtent(height, kShadowQualityOffloading);
			if (controls.performance) {
				const uint64_t halfPixels = uint64_t(halfWidth) * halfHeight;
				const uint64_t halfDemand = std::max({ halfPixels, requestedHalfWords, requestedWords / 4u });
				const uint32_t halfRows = SurfaceAtlasRows(halfPixels, halfDemand + halfDemand / 4u);
				if (!slot->halfAtlas || slot->halfRows < halfRows) {
					const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kSurfaceAtlasWidth, halfRows,
						1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const auto allocation = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!allocation || allocation == UINT64_MAX ||
						allocation > videoBudget.Query(requested.d3d12Device.get(), 0).effectiveBytes) {
						if (!slot->halfAtlas || uint64_t(slot->halfRows) * kSurfaceAtlasWidth <= kSurfaceHeaderWords + halfPixels)
							throw std::runtime_error("Half-resolution shadow atlas allocation deferred by DXGI budget");
					} else {
						const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
						winrt::com_ptr<ID3D12Resource> replacement;
						DX::ThrowIfFailed(requested.d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
							&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(replacement.put())));
						replacement->SetName(L"DX12NativeScene::HalfVisibility");
						slot->halfAtlas = std::move(replacement);
						slot->halfRows = halfRows;
					}
				}
			} else {
				slot->halfAtlas = nullptr;
				slot->halfRows = 0;
			}
			slot->performance = controls.performance;
			slot->demandSampled = false;
			slot->readyValue = UINT64_MAX;
			slot->readyFence = completion;
			attempted = slot;
			slot->raster = raster;
			slot->scene = scene;
			slot->unified = unified;
			slot->characters = unified ? unified->characters : nullptr;
			slot->clusterOwner = controls.clusters.owner;
			slot->clusterView = controls.clusters.srv;
			slot->frame = frame;
			slot->width = width;
			slot->height = height;
			slot->scope = inventory.scope;
			slot->cell = inventory.cell;
			slot->sceneIdentity = inventory.sceneIdentity;
			slot->contextEpoch = inventory.contextEpoch;
			slot->geometryRevision = scene->geometryRevision;
			slot->generation = generation;
			slot->visibilityLightCount = lightCount;
			const uint32_t atlasWords = slot->atlasRows * kSurfaceAtlasWidth;
			const Constants camera{ raster->camera.CameraProjInverse, raster->camera.CameraViewInverse,
				raster->camera.CameraViewProj, raster->camera.CameraPosAdjust, width, height, lightCount, atlasWords,
				controls.reach, controls.nearExclusionRadius, controls.overdrive ? 1u : 0u, unified ? 1u : 0u,
				slot->halfRows * kSurfaceAtlasWidth };
			WriteUpload(slot->cameraUpload.get(), &camera, sizeof(camera));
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

			auto* device = requested.d3d12Device.get();
			const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC input{};
			input.Format = DXGI_FORMAT_R32_FLOAT;
			input.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			input.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			input.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(raster->depth->resource.get(), &input, cpu);
			cpu.ptr += step;
			auto* atlas = slot->lightVisibility->resource.get();
			D3D12_UNORDERED_ACCESS_VIEW_DESC output{};
			output.Format = DXGI_FORMAT_R32_UINT;
			output.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			const auto clearCpu = slot->clearDescriptors->GetCPUDescriptorHandleForHeapStart();
			device->CreateUnorderedAccessView(atlas, nullptr, &output, cpu);
			device->CreateUnorderedAccessView(atlas, nullptr, &output, clearCpu);
			cpu.ptr += step;
			input.Format = DXGI_FORMAT_R32_UINT;
			device->CreateShaderResourceView(controls.clusters.resource, &input, cpu);
			cpu.ptr += step;
			auto halfClearCpu = clearCpu;
			halfClearCpu.ptr += step;
			device->CreateUnorderedAccessView(slot->halfAtlas.get(), nullptr, &output, cpu);
			device->CreateUnorderedAccessView(slot->halfAtlas.get(), nullptr, &output, halfClearCpu);
			cpu.ptr += step;
			device->CreateShaderResourceView(slot->halfAtlas.get(), &input, cpu);

			auto* command = slot->commands.get();
			ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
			command->SetDescriptorHeaps(1, heaps);
			command->SetComputeRootSignature(root.get());
			command->SetPipelineState(pipeline.get());
			command->SetComputeRootShaderResourceView(0, (unified ? unified->storage->acceleration : scene->acceleration)->GetGPUVirtualAddress());
			auto gpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
			command->SetComputeRootDescriptorTable(1, gpu);
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(2, gpu);
			const auto clearGpu = gpu;
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(5, gpu);
			gpu.ptr += step;
			const auto halfGpu = gpu;
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(6, gpu);
			command->SetComputeRootShaderResourceView(3, slot->lightUpload->GetGPUVirtualAddress());
			command->SetComputeRootConstantBufferView(4, slot->cameraUpload->GetGPUVirtualAddress());
			const std::array begin{
				CD3DX12_RESOURCE_BARRIER::Transition(raster->depth->resource.get(), D3D12_RESOURCE_STATE_COMMON,
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(atlas, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			command->ResourceBarrier(UINT(begin.size()), begin.data());
			// Only the allocator counter is cleared. Every receiver pointer
			// and every allocated visibility word is overwritten by its owner.
			constexpr UINT zero[4]{};
			const D3D12_RECT counter{ 0, 0, 1, 1 };
			command->ClearUnorderedAccessViewUint(clearGpu, clearCpu, atlas, zero, 1, &counter);
			const auto cleared = CD3DX12_RESOURCE_BARRIER::UAV(atlas);
			command->ResourceBarrier(1, &cleared);
			if (controls.performance) {
				auto* half = slot->halfAtlas.get();
				const auto halfBegin = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				command->ResourceBarrier(1, &halfBegin);
				command->ClearUnorderedAccessViewUint(halfGpu, halfClearCpu, half, zero, 1, &counter);
				const auto halfCleared = CD3DX12_RESOURCE_BARRIER::UAV(half);
				command->ResourceBarrier(1, &halfCleared);
				command->SetPipelineState(halfPipeline.get());
				command->SetComputeRootDescriptorTable(2, halfGpu);
				command->Dispatch((halfWidth + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize,
					(halfHeight + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize, 1);
				const auto halfRead = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				command->ResourceBarrier(1, &halfRead);
				command->SetPipelineState(spatialPipeline.get());
				command->SetComputeRootDescriptorTable(2, clearGpu);
			}
			command->Dispatch((width + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize,
				(height + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize, 1);
			if (controls.performance) {
				auto* half = slot->halfAtlas.get();
				const auto halfCopy = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
				command->ResourceBarrier(1, &halfCopy);
				D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
				source.pResource = half;
				source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				destination.pResource = slot->demandReadback.get();
				destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				destination.PlacedFootprint.Offset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
				destination.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_UINT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT };
				const D3D12_BOX box{ 0, 0, 0, 1, 1, 1 };
				command->CopyTextureRegion(&destination, 0, 0, 0, &source, &box);
				const auto halfEnd = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
				command->ResourceBarrier(1, &halfEnd);
			}
			const auto copy = CD3DX12_RESOURCE_BARRIER::Transition(atlas, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			command->ResourceBarrier(1, &copy);
			D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
			source.pResource = atlas;
			source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			destination.pResource = slot->demandReadback.get();
			destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			destination.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_UINT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT };
			const D3D12_BOX counterBox{ 0, 0, 0, 1, 1, 1 };
			command->CopyTextureRegion(&destination, 0, 0, 0, &source, &counterBox);
			const std::array end{
				CD3DX12_RESOURCE_BARRIER::Transition(atlas, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(raster->depth->resource.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					D3D12_RESOURCE_STATE_COMMON)
			};
			command->ResourceBarrier(UINT(end.size()), end.data());
			DX::ThrowIfFailed(command->Close());

			// Producer dependencies remain. DX11 never waits for this dispatch.
			DX::ThrowIfFailed(requested.commandQueue->Wait(raster->readyFence.get(), raster->readyValue));
			DX::ThrowIfFailed(requested.commandQueue->Wait(scene->producerFence.get(), scene->producerValue));
			ID3D12CommandList* lists[]{ command };
			requested.commandQueue->ExecuteCommandLists(1, lists);
			submitted = true;
			const auto value = ++nextFence;
			DX::ThrowIfFailed(requested.commandQueue->Signal(completion.get(), value));
			slot->readyValue = value;
			slot->published = true;
			current = slot;
			lastLightCount.store(lightCount, std::memory_order_relaxed);
			lastVisibilityCount.store(lightCount, std::memory_order_relaxed);
			lastOutcome.store(Outcome::Dispatched, std::memory_order_relaxed);
			failureLogged = false;
		} catch (...) {
			ReportSkipped(Outcome::Failed);
			initializationFailed = !pipeline;
			if (attempted) {
				attempted->published = false;
				if (submitted && completion && backend.commandQueue) {
					const auto rescue = ++nextFence;
					if (SUCCEEDED(backend.commandQueue->Signal(completion.get(), rescue)))
						attempted->readyValue = rescue;
				} else {
					attempted->readyValue = 0;
					for (auto& entry : slots)
						if (entry == attempted)
							entry.reset();
				}
			}
			if (!failureLogged) {
				failureLogged = true;
				logger::warn("[DX12NativeScene] Compact visibility dispatch failed: {}", Util::DescribeCurrentD3DException());
			}
		}
	}
}
