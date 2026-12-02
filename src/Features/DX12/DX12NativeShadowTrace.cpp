#include "DX12NativeShadowTrace.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Features/NativeLLF/NativeLLF.h"
#include "DX12NativeCharacterCasters.h"
#include "NativeLightPublication.h"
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
		constexpr uint32_t kRecords = kLightRecordsPerEmitter;
		constexpr uint64_t kMaxShadowBytecodeBytes = 4 * VideoMemoryBudget::kMiB;
		constexpr uint32_t kShadowThreadGroupSize = 8;
		struct Constants
		{
			Matrix projectionInverse, viewInverse, viewProjection;
			float4 positionAdjust;
			uint32_t width, height, lightCount, frameIndex;
			uint32_t physicalWidth, physicalHeight, lightSlotCount;
			float reach, nearExclusionRadius;
			uint32_t overdrive, characterCasters;
		};
		constexpr uint64_t kCameraUploadBytes = (sizeof(Constants) + 255u) & ~uint64_t(255u);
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

	struct ShadowMaskTrace::State : std::enable_shared_from_this<State>
	{
		struct Input
		{
			std::shared_ptr<const RasterFrame> raster;
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<const NativeLLF::Frame> inventory;
			uint32_t frame;
			ShadowTraceControls controls;
		};
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		GraphicsBackend backend;
		winrt::com_ptr<ID3D12Fence> completion;
		std::array<winrt::com_ptr<ID3D12RootSignature>, 2> roots;
		std::array<winrt::com_ptr<ID3D12PipelineState>, kShadowTracePipelineCount> pipelines;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<ShadowMaskFrame> current; // Worker-local recording result.
		std::atomic<std::shared_ptr<const Input>> requested{};
		std::atomic<std::shared_ptr<ShadowMaskFrame>> submitted{}, completed{};
		std::atomic<bool> scheduled{}, closing{}, warmed{};
		std::atomic<uint64_t> publications{}, coalesced{}, misses{}, acquisitions{};
		uint64_t nextFence = 0;
		VideoMemoryBudget videoBudget;
		std::array<bool, kShadowTracePipelineCount> initializationFailed{};
		bool failureLogged = false;
		std::atomic<Outcome> lastOutcome{ Outcome::None };
		std::atomic<uint32_t> lastLightCount{}, lastVisibilityCount{};
		void ReportSkipped(Outcome outcome)
		{
			lastLightCount.store(0, std::memory_order_relaxed);
			lastVisibilityCount.store(0, std::memory_order_relaxed);
			lastOutcome.store(outcome, std::memory_order_relaxed);
		}
		~State();
		void Initialize(const GraphicsBackend& nativeBackend, uint32_t variant);
		void BeginFrame(uint32_t frame);
		void Dispatch(const GraphicsBackend& nativeBackend, std::shared_ptr<const RasterFrame> raster,
			std::shared_ptr<const TopLevel> scene, const NativeLLF::Frame& inventory,
			uint32_t frame, const ShadowTraceControls& controls);
		void Advance(std::shared_ptr<ShadowMaskFrame> slot = {})
		{
			if (!slot)
				slot = submitted.load(std::memory_order_acquire);
			if (!slot || !slot->readyFence)
				return;
			const auto finished = slot->readyFence->GetCompletedValue();
			if (finished == UINT64_MAX) {
				if (submitted.compare_exchange_strong(slot, nullptr, std::memory_order_acq_rel)) {
					closing.store(true, std::memory_order_release);
					completed.store(nullptr, std::memory_order_release);
					requested.store(nullptr, std::memory_order_release);
					scheduled.store(false, std::memory_order_release);
					ReportSkipped(Outcome::Failed);
				}
				return;
			}
			if (!FenceValueCompleted(true, finished, slot->readyValue))
				return;
			if (!submitted.compare_exchange_strong(slot, nullptr, std::memory_order_acq_rel))
				return;
			slot->scene.reset();
			slot->characters.reset();
			if (!closing.load(std::memory_order_acquire)) {
				completed.store(slot, std::memory_order_release);
				publications.fetch_add(1, std::memory_order_relaxed);
				scheduler->RecordPublication(DX12::TaskLane::SurfaceVisibility);
			}
			scheduled.store(false, std::memory_order_release);
			Kick();
		}
		void Kick()
		{
			if (closing.load(std::memory_order_acquire) || scheduled.exchange(true, std::memory_order_acq_rel))
				return;
			if (!requested.load(std::memory_order_acquire) && warmed.load(std::memory_order_acquire)) {
				scheduled.store(false, std::memory_order_release);
				if (requested.load(std::memory_order_acquire))
					Kick();
				return;
			}
			const auto self = shared_from_this();
			try {
				if (scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [self] {
					if (self->closing.load(std::memory_order_acquire)) {
						self->scheduler->RecordCancellation(DX12::TaskLane::SurfaceVisibility);
						self->scheduled.store(false, std::memory_order_release);
						return;
					}
					const auto request = self->requested.exchange(nullptr, std::memory_order_acq_rel);
					try {
						if (!self->completion) {
							std::string reason;
							const auto native = GraphicsBackend::Create(self->device.get(), self->context.get(), reason);
							if (!native)
								throw std::runtime_error(reason);
							self->Initialize(*native, ShadowTraceVariant(kShadowQualityRaw, true));
							self->backend.commandQueue->SetName(L"NativeLLF::SurfaceVisibilityQueue");
						}
						self->warmed.store(true, std::memory_order_release);
						if (request) {
							self->BeginFrame(request->frame);
							self->Dispatch(self->backend, request->raster, request->scene, *request->inventory, request->frame, request->controls);
						}
					} catch (...) {
						self->ReportSkipped(Outcome::Failed);
					}
					auto slot = std::move(self->current);
					if (slot) {
						self->submitted.store(slot, std::memory_order_release);
						try {
							NotifyOnFence(FencePoint(slot->readyFence.get(), slot->readyValue),
								[self, slot] { self->Advance(slot); });
						} catch (...) {}
						return;
					}
					self->scheduled.store(false, std::memory_order_release);
					if (self->requested.load(std::memory_order_acquire))
						self->Kick();
				}))
					return;
			} catch (...) {}
			scheduled.store(false, std::memory_order_release);
		}
	};

	ShadowMaskTrace::State::~State()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			dependencies.push_back(FencePoint(slot->readyFence ? slot->readyFence.get() : completion.get(), slot->readyValue));
			RetireAfterFences(std::tuple{ backend.commandQueue, roots[slot->pipelineVariant >= kShadowVariantCount], pipelines[slot->pipelineVariant], std::move(slot) }, backend.d3d12Device, std::move(dependencies));
		}
	}

	void ShadowMaskTrace::State::Initialize(const GraphicsBackend& nativeBackend, uint32_t variant)
	{
		if (pipelines[variant])
			return;
		if (!completion)
			backend = nativeBackend;
		auto* nativeDevice = backend.d3d12Device.get();
		if (!nativeDevice || !backend.commandQueue)
			throw std::runtime_error("DX12 Native Scene queue unavailable");
		const bool slices = variant >= kShadowVariantCount;
		auto& root = roots[slices];
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "ShadowRTRawSlices.dxil", kMaxShadowBytecodeBytes);

		D3D12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slices ? 2u : 1u, 0, 0, 0 };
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
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 3;  // t3 dynamic caster TLAS
		const D3D12_ROOT_SIGNATURE_DESC signature{
			UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE
		};
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
			serialized.put(), errors.put()));
		auto newRoot = root;
		if (!newRoot)
			DX::ThrowIfFailed(nativeDevice->CreateRootSignature(0, serialized->GetBufferPointer(),
				serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
		pipelineDesc.pRootSignature = newRoot.get();
		pipelineDesc.CS = { shader.data(), shader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(nativeDevice->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(newPipeline.put())));
		auto newCompletion = completion;
		if (!newCompletion)
			DX::ThrowIfFailed(nativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newCompletion.put())));
		root = std::move(newRoot);
		pipelines[variant] = std::move(newPipeline);
		completion = std::move(newCompletion);
	}

	void ShadowMaskTrace::State::BeginFrame(uint32_t frame)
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
			if (slot.use_count() == 1) {
				slot->characters.reset();
				slot->raster.reset();
				slot->scene.reset();
			}
		}
	}

	void ShadowMaskTrace::State::Dispatch(const GraphicsBackend& nativeBackend,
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
		if (lights.empty() || inventory.packedEmitters.size() != lights.size()) {
			return ReportSkipped(Outcome::NoLights);
		}
		std::shared_ptr<ShadowMaskFrame> attempted;
		bool executed = false;
		try {
			Initialize(nativeBackend, variant);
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
			const uint32_t lightCapacity = ShadowVisibilityCapacity(lightSlotCount) + 1u;
			if (uint64_t(maskWidth) * maskHeight < kSurfaceHeaderWords + 2ull * lightSlotCount)
				return ReportSkipped(Outcome::ViewportMismatch);
			const bool fresh = !slot || slot->maskWidth != maskWidth || slot->maskHeight != maskHeight ||
			                   slot->pipelineVariant != variant || slot->lightVisibilityCapacity != lightCapacity;
			if (fresh) {
				auto replacement = std::make_shared<ShadowMaskFrame>();
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R32G32_FLOAT };
				DX::ThrowIfFailed(nativeBackend.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
					throw std::runtime_error("Offload mask format unavailable");
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(
					DXGI_FORMAT_R32G32_FLOAT, maskWidth, maskHeight, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				uint64_t allocation = nativeBackend.d3d12Device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (!allocation || allocation == UINT64_MAX)
					throw std::runtime_error("Native shadowmask allocation unsupported");
				if (slices) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT sliceSupport{ DXGI_FORMAT_R32_UINT };
					DX::ThrowIfFailed(nativeBackend.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sliceSupport, sizeof(sliceSupport)));
					if (!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
						!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS) || !(sliceSupport.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
						throw std::runtime_error("Native light visibility format unavailable");
					const auto sliceDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, maskWidth, maskHeight,
						static_cast<UINT16>(lightCapacity), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
					const uint64_t sliceBytes = nativeBackend.d3d12Device->GetResourceAllocationInfo(0, 1, &sliceDesc).SizeInBytes;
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
				const uint64_t allowance = videoBudget.Query(nativeBackend.d3d12Device.get(), tracked).effectiveBytes;
				if (allocation > allowance || tracked > allowance - allocation)
					throw std::runtime_error("Native shadowmask allocation deferred by DXGI budget");
				replacement->allocationBytes = allocation;
				replacement->pipelineVariant = variant;
				replacement->lightVisibilityCapacity = lightCapacity;
				DX::ThrowIfFailed(nativeBackend.d3d12Device->CreateCommittedResource(&heap,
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
						nativeBackend.d3d11Device.get(), nativeBackend.d3d12Device.get(), "DX12NativeScene::LightVisibility");
				}
				D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
				descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
				descriptors.NumDescriptors = slices ? 3u : 2u;
				DX::ThrowIfFailed(nativeBackend.d3d12Device->CreateDescriptorHeap(
					&descriptors, IID_PPV_ARGS(replacement->descriptors.put())));
				if (slices) {
					descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
					descriptors.NumDescriptors = 1;
					DX::ThrowIfFailed(nativeBackend.d3d12Device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(replacement->clearDescriptors.put())));
				}
				replacement->cameraUpload = UploadBuffer(nativeBackend.d3d12Device.get(), kCameraUploadBytes);
				replacement->lightUpload = UploadBuffer(nativeBackend.d3d12Device.get(), lightBytes);
				DX::ThrowIfFailed(nativeBackend.d3d12Device->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(replacement->allocator.put())));
				DX::ThrowIfFailed(nativeBackend.d3d12Device->CreateCommandList(0,
					D3D12_COMMAND_LIST_TYPE_DIRECT, replacement->allocator.get(),
					pipeline.get(), IID_PPV_ARGS(replacement->commands.put())));
				slot = std::move(replacement);
			} else {
				if (!slot->lightUpload || slot->lightUpload->GetDesc().Width < lightBytes) {
					slot->lightUpload = UploadBuffer(nativeBackend.d3d12Device.get(), lightBytes);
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
			slot->characters = controls.characters && controls.characters->Submitted(frame, scene->scope) ? controls.characters : nullptr;
			slot->frame = frame;
			slot->width = width;
			slot->height = height;
			slot->maskWidth = maskWidth;
			slot->maskHeight = maskHeight;
			slot->quality = quality;
			slot->visibilityLightCount = lightSlotCount;
			slot->scope = scene->scope;
			slot->geometryRevision = scene->geometryRevision;
			slot->cell = inventory.cell;
			slot->contextEpoch = inventory.contextEpoch;
			slot->sceneIdentity = inventory.sceneIdentity;
			slot->hasCharacters = bool(slot->characters);
			slot->characterFrame = slot->characters ? slot->characters->frame : UINT32_MAX;
			const Constants camera{
				slot->raster->camera.CameraProjInverse,
				slot->raster->camera.CameraViewInverse,
				slot->raster->camera.CameraViewProj,
				slot->raster->camera.CameraPosAdjust,
				width, height, lightCount, frame, maskWidth, maskHeight, lightSlotCount,
				controls.reach, controls.nearExclusionRadius, controls.overdrive ? 1u : 0u, slot->characters ? 1u : 0u
			};
			WriteUpload(slot->cameraUpload.get(), &camera, sizeof(camera));

			// NativeLLF already produced the packed emitter ABI and occlusion tokens.
			WriteUpload(slot->lightUpload.get(), inventory.packedEmitters.data(), size_t(lightCount) * sizeof(PackedNativeLight));
			slot->debugLights.clear();
			slot->debugPreparedCount = 0;
			if (controls.captureDebugLights) {
				slot->debugLights.assign(lights.begin(), lights.begin() + lightCount);
				slot->debugPreparedCount = std::min(controls.debugPreparedCount, lightCount);
			}

			const UINT step = nativeBackend.d3d12Device->GetDescriptorHandleIncrementSize(
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC depth{};
			depth.Format = DXGI_FORMAT_R32_FLOAT;
			depth.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			depth.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			depth.Texture2D.MipLevels = 1;
			nativeBackend.d3d12Device->CreateShaderResourceView(
				slot->raster->depth->resource.get(), &depth, cpu);
			cpu.ptr += step;
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = DXGI_FORMAT_R32G32_FLOAT;
			uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			nativeBackend.d3d12Device->CreateUnorderedAccessView(slot->mask.get(), nullptr, &uav, cpu);

			ID3D12Resource* lightMask = slices ? slot->lightVisibility->resource.get() : nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE clearCpu{};
			if (slices) {
				cpu.ptr += step;
				D3D12_UNORDERED_ACCESS_VIEW_DESC lightUav{};
				lightUav.Format = DXGI_FORMAT_R32_UINT;
				lightUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				lightUav.Texture2DArray.ArraySize = lightCapacity;
				clearCpu = slot->clearDescriptors->GetCPUDescriptorHandleForHeapStart();
				nativeBackend.d3d12Device->CreateUnorderedAccessView(lightMask, nullptr, &lightUav, cpu);
				nativeBackend.d3d12Device->CreateUnorderedAccessView(lightMask, nullptr, &lightUav, clearCpu);
			}
			auto* command = slot->commands.get();
			ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
			command->SetDescriptorHeaps(1, heaps);
			command->SetComputeRootSignature(roots[slices].get());
			command->SetPipelineState(pipeline.get());
			command->SetComputeRootShaderResourceView(0, slot->scene->acceleration->GetGPUVirtualAddress());
			auto gpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
			command->SetComputeRootDescriptorTable(1, gpu);
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(2, gpu);
			command->SetComputeRootShaderResourceView(3, slot->lightUpload->GetGPUVirtualAddress());
			command->SetComputeRootConstantBufferView(4, slot->cameraUpload->GetGPUVirtualAddress());
			command->SetComputeRootShaderResourceView(5, (slot->characters ? slot->characters->acceleration : slot->scene->acceleration)->GetGPUVirtualAddress());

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
			DX::ThrowIfFailed(nativeBackend.commandQueue->Wait(slot->raster->readyFence.get(), slot->raster->readyValue));
			DX::ThrowIfFailed(nativeBackend.commandQueue->Wait(slot->scene->producerFence.get(), slot->scene->producerValue));
			if (slot->characters)
				DX::ThrowIfFailed(nativeBackend.commandQueue->Wait(slot->characters->readyFence.get(), slot->characters->readyValue));
			ID3D12CommandList* lists[]{ command };
			nativeBackend.commandQueue->ExecuteCommandLists(1, lists);
			executed = true;
			const uint64_t value = nextFence + 1;
			DX::ThrowIfFailed(nativeBackend.commandQueue->Signal(completion.get(), value));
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
				if (executed && completion && backend.commandQueue) {
					// ExecuteCommandLists succeeded. A queue-tail marker retires the
					// submission even if its original Signal failed.
					const uint64_t rescue = nextFence + 1;
					if (const HRESULT hr = backend.commandQueue->Signal(completion.get(), rescue); SUCCEEDED(hr)) {
						nextFence = rescue;
						attempted->readyValue = rescue;
					} else {
						logger::warn("[DX12NativeScene] Shadow recovery signal failed; retaining slot: {}", DX::com_exception(hr).what());
					}
				} else if (!executed) {
					attempted->readyValue = 0;
					attempted->raster.reset();
					attempted->scene.reset();
					attempted->characters.reset();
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

	ShadowMaskTrace::~ShadowMaskTrace() { Reset(); }

	std::shared_ptr<ShadowMaskTrace::State> ShadowMaskTrace::EnsureState(ID3D11Device* device, ID3D11DeviceContext* context)
	{
		if (!device || !context)
			return {};
		auto worker = state.load(std::memory_order_acquire);
		if (!worker) {
			auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return {};
			worker = std::make_shared<State>();
			worker->scheduler = std::move(scheduler);
			worker->device.copy_from(device);
			worker->context.copy_from(context);
			state.store(worker, std::memory_order_release);
		}
		return worker;
	}

	void ShadowMaskTrace::Prepare(ID3D11Device* device, ID3D11DeviceContext* context)
	{
		try {
			if (auto worker = EnsureState(device, context)) {
				worker->Advance();
				worker->Kick();
			}
		} catch (...) {}
	}

	void ShadowMaskTrace::Request(ID3D11Device* device, ID3D11DeviceContext* context,
		std::shared_ptr<const RasterFrame> raster, std::shared_ptr<const TopLevel> scene,
		std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t frame, const ShadowTraceControls& controls)
	{
		if (!scene || !inventory)
			return;
		try {
			if (auto worker = EnsureState(device, context)) {
				auto request = std::make_shared<const State::Input>(State::Input{
					std::move(raster), std::move(scene), std::move(inventory), frame, controls });
				if (worker->requested.exchange(std::move(request), std::memory_order_acq_rel))
					worker->coalesced.fetch_add(1, std::memory_order_relaxed);
				worker->Advance();
				worker->Kick();
			}
		} catch (...) { ReportSkipped(Outcome::Failed); }
	}

	std::shared_ptr<const ShadowMaskFrame> ShadowMaskTrace::Get(uint32_t frame) const
	{
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker)
			return {};
		const auto slot = worker->completed.load(std::memory_order_acquire);
		if (!slot || frame - slot->frame > kMaxSurfacePublicationAge) {
			worker->misses.fetch_add(1, std::memory_order_relaxed);
			return {};
		}
		worker->acquisitions.fetch_add(1, std::memory_order_relaxed);
		return slot;
	}

	void ShadowMaskTrace::Reset()
	{
		if (const auto worker = state.exchange(nullptr, std::memory_order_acq_rel)) {
			worker->closing.store(true, std::memory_order_release);
			worker->requested.store(nullptr, std::memory_order_release);
		}
		skipped.store(Outcome::None, std::memory_order_relaxed);
	}

	void ShadowMaskTrace::ReportSkipped(Outcome outcome)
	{
		skipped.store(outcome, std::memory_order_relaxed);
		if (auto worker = state.load(std::memory_order_acquire))
			worker->ReportSkipped(outcome);
	}
	ShadowMaskTrace::Outcome ShadowMaskTrace::LastOutcome() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		return worker ? worker->lastOutcome.load(std::memory_order_relaxed) : skipped.load(std::memory_order_relaxed);
	}
	uint32_t ShadowMaskTrace::LastLightCount() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		return worker ? worker->lastLightCount.load(std::memory_order_relaxed) : 0;
	}
	uint32_t ShadowMaskTrace::LastVisibilityCount() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		return worker ? worker->lastVisibilityCount.load(std::memory_order_relaxed) : 0;
	}
	json ShadowMaskTrace::GetStatus() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker)
			return json::object();
		return { { "publications", worker->publications.load() }, { "coalesced", worker->coalesced.load() },
			{ "ageMisses", worker->misses.load() }, { "acquisitions", worker->acquisitions.load() },
			{ "scheduled", worker->scheduled.load() }, { "warmed", worker->warmed.load() } };
	}
}
