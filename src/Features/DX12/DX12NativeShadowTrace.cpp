#include "DX12NativeShadowTrace.h"
#include "Utils/TracyZones.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "NativeLightPublication.h"
#include "DX12TaskScheduler.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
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
		constexpr uint64_t kPrimaryGridRecordBytes = 4u * sizeof(uint32_t);
		struct Constants
		{
			Matrix projectionInverse, viewInverse, viewProjection;
			float4 positionAdjust;
			uint32_t width, height, lightCount, primaryDivisor;
			uint32_t physicalWidth, physicalHeight, lightSlotCount;
			float reach, nearExclusionRadius;
			uint32_t overdrive, characterCasters, useWorldClusters;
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
		primaryPipeline = std::move(job->prepared.primaryPipeline);
	}

	ShadowMaskTrace::~ShadowMaskTrace()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			dependencies.push_back(FencePoint(slot->readyFence ? slot->readyFence.get() : completion.get(), slot->readyValue));
			RetireAfterFences(std::tuple{ roots[slot->pipelineVariant >= kShadowVariantCount], pipelines[slot->pipelineVariant], primaryPipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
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
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 0, 0 };
		D3D12_ROOT_PARAMETER params[8]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;  // t0 TLAS
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = { 1, &ranges[0] };  // u1 primary receiver depth output
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &ranges[1] };  // u0 light visibility words
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 2;  // t2 light records
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[4].Descriptor.ShaderRegister = 0;  // b0 camera and sample settings
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 3;  // t3 dynamic caster TLAS
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[6].DescriptorTable = { 1, &ranges[2] };  // t4 completed world cluster words
		params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[7].Descriptor.ShaderRegister = 2;  // u2 private primary grid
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
		const auto primaryShader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "TracePrimaryReceiverGrid.dxil", kMaxShadowBytecodeBytes);
		pipelineDesc.CS = { primaryShader.data(), primaryShader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPrimaryPipeline;
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(newPrimaryPipeline.put())));
		auto newCompletion = completion;
		if (!newCompletion)
			DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newCompletion.put())));
		if (slices && !visibilityReady.fence12)
			visibilityReady.Create(device, backend.d3d11Device.get(), "DX12NativeScene::LightVisibilityReady");
		root = std::move(newRoot);
		pipelines[variant] = std::move(newPipeline);
		primaryPipeline = std::move(newPrimaryPipeline);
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
			slot->clusterOwner.reset();
			if (slot.use_count() == 1)
				slot->scene.reset();
		}
	}

	bool ShadowMaskTrace::Matches(uint32_t frame, const globals::FrameBuffer& camera, uint32_t width, uint32_t height, uint32_t divisor) const
	{
		const auto slot = Get(frame);
		return slot && slot->width == width && slot->height == height && slot->primaryDivisor == SanitizePrimaryReceiverDivisor(divisor) &&
			std::memcmp(&slot->camera.CameraProjInverse, &camera.CameraProjInverse, sizeof(Matrix)) == 0 &&
			std::memcmp(&slot->camera.CameraViewInverse, &camera.CameraViewInverse, sizeof(Matrix)) == 0 &&
			std::memcmp(&slot->camera.CameraViewProj, &camera.CameraViewProj, sizeof(Matrix)) == 0 &&
			slot->camera.CameraPosAdjust.x == camera.CameraPosAdjust.x &&
			slot->camera.CameraPosAdjust.y == camera.CameraPosAdjust.y &&
			slot->camera.CameraPosAdjust.z == camera.CameraPosAdjust.z;
	}

	void ShadowMaskTrace::Dispatch(const GraphicsBackend& requested,
		const globals::FrameBuffer& worldCamera, std::shared_ptr<const TopLevel> scene,
		const NativeLLF::Frame& inventory, uint32_t frame, const ShadowTraceControls& controls)
	{
		const auto& lights = inventory.shadowLights;
		const uint32_t divisor = SanitizePrimaryReceiverDivisor(controls.primaryDivisor);
		if (Matches(frame, worldCamera, controls.viewportWidth, controls.viewportHeight, divisor))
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
		if (!scene || !scene->acceleration || !scene->producerFence) {
			return ReportSkipped(Outcome::NoScene);
		}
		if (lights.empty() || inventory.shadowEmitters.size() != lights.size()) {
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
			if (!width || !height) {
				return ReportSkipped(Outcome::ViewportMismatch);
			}
			const uint32_t primaryWidth = PrimaryReceiverExtent(width, divisor);
			const uint32_t primaryHeight = PrimaryReceiverExtent(height, divisor);
			// Reserve the largest reduced grid once per output slot. Mode changes
			// only alter dispatch dimensions, never recreate the DX11 outputs.
			const uint64_t gridBytes = uint64_t(PrimaryReceiverExtent(width, 2u)) * PrimaryReceiverExtent(height, 2u) * kPrimaryGridRecordBytes;
			const uint32_t maskWidth = ShadowPhysicalWidth(ShadowLogicalExtent(width, quality), quality);
			const uint32_t maskHeight = ShadowLogicalExtent(height, quality);
			const uint32_t lightCount = ShadowVisibilityCount(uint32_t(std::min(lights.size(), size_t(kMaxShadowLights))), slices);
			const uint64_t lightBytes = uint64_t(std::bit_ceil(lightCount)) * kRecords * sizeof(std::array<float, 4>);
			const uint32_t lightSlotCount = ShadowVisibilityCount(lightCount, slices);
			// Always create an array SRV, including when only one light is submitted.
			const uint32_t lightCapacity = ShadowVisibilityCapacity(lightSlotCount);
			const bool fresh = !slot || slot->maskWidth != maskWidth || slot->maskHeight != maskHeight ||
			                   slot->pipelineVariant != variant || slot->lightVisibilityCapacity != lightCapacity;
			if (fresh) {
				auto replacement = std::make_shared<ShadowMaskFrame>();
				const auto receiverDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, maskWidth, maskHeight,
					1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
				const auto receiverBytes = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &receiverDesc).SizeInBytes;
				if (!receiverBytes || receiverBytes == UINT64_MAX)
					throw std::runtime_error("Native primary receiver allocation unsupported");
				const auto gridDesc = CD3DX12_RESOURCE_DESC::Buffer(gridBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const uint64_t gridAllocation = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &gridDesc).SizeInBytes;
				if (!gridAllocation || gridAllocation == UINT64_MAX || gridAllocation > UINT64_MAX - receiverBytes)
					throw std::runtime_error("Native primary grid allocation unsupported");
				uint64_t allocation = receiverBytes + gridAllocation;
				if (slices) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT sliceSupport{ DXGI_FORMAT_R32_UINT };
					DX::ThrowIfFailed(requested.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sliceSupport, sizeof(sliceSupport)));
					if (!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
						!(sliceSupport.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
						throw std::runtime_error("Native light visibility format unavailable");
					const auto sliceDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, maskWidth, maskHeight,
						static_cast<UINT16>(lightCapacity), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
					const uint64_t sliceBytes = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &sliceDesc).SizeInBytes;
					if (!sliceBytes || sliceBytes == UINT64_MAX)
						throw std::runtime_error("Native light visibility allocation unsupported");
					if (sliceBytes > UINT64_MAX - allocation)
						throw std::runtime_error("Native visibility allocation overflow");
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
				const auto gridHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				DX::ThrowIfFailed(requested.d3d12Device->CreateCommittedResource(&gridHeap, D3D12_HEAP_FLAG_NONE,
					&gridDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(replacement->primaryGrid.put())));
				replacement->primaryGrid->SetName(L"DX12NativeScene::PrimaryReceiverGrid");
				replacement->pipelineVariant = variant;
				replacement->lightVisibilityCapacity = lightCapacity;
				const D3D11_TEXTURE2D_DESC receiverTexture{ maskWidth, maskHeight, 1, 1, DXGI_FORMAT_R32_FLOAT,
					{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
				replacement->receiverDepth = std::make_unique<WrappedResource>(receiverTexture,
					requested.d3d11Device.get(), requested.d3d12Device.get(), "DX12NativeScene::PrimaryReceiverDepth");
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
				descriptors.NumDescriptors = 3u;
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
			// Keep the exact world camera associated with the primary visibility publication.
			slot->camera = worldCamera;
			slot->scene = scene;
			slot->characters = controls.characters && controls.characters->Submitted(frame, scene->scope) ? controls.characters : nullptr;
			slot->frame = frame;
			slot->width = width;
			slot->height = height;
			slot->maskWidth = maskWidth;
			slot->maskHeight = maskHeight;
			slot->quality = quality;
			slot->primaryDivisor = divisor;
			slot->primaryWidth = primaryWidth;
			slot->primaryHeight = primaryHeight;
			slot->lightVisibilityValue = 0;
			slot->visibilityLightCount = lightSlotCount;
			// Acquire only completed, compatible membership. Shared simultaneous-access
			// textures may be implicitly promoted for read-only access and decay to COMMON.
			// Hold the producer slot through our completion fence, even if DX11 retires it.
			auto cluster = NativeLLF::GetRenderer().GetCompletedClusterResource(inventory);
			const bool useClusters = controls.overdrive && cluster.resource && cluster.owner && cluster.size[0] &&
				lightCount <= kClusterLightLimit && controls.reach > 0.0f && controls.reach <= kNativeSurfaceShadowReach &&
				(cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
			slot->clusterOwner = useClusters ? std::move(cluster.owner) : nullptr;
			const Constants camera{
				worldCamera.CameraProjInverse,
				worldCamera.CameraViewInverse,
				worldCamera.CameraViewProj,
				worldCamera.CameraPosAdjust,
				width, height, lightCount, divisor, maskWidth, maskHeight, lightSlotCount,
				controls.reach, controls.nearExclusionRadius, controls.overdrive ? 1u : 0u, slot->characters ? 1u : 0u, useClusters ? 1u : 0u
			};
			WriteUpload(slot->cameraUpload.get(), &camera, sizeof(camera));

			// The asynchronous NativeLLF producer already packed the records.
			if (slot->uploadedInventoryRevision != inventory.revision) {
				WriteUpload(slot->lightUpload.get(), inventory.shadowEmitters.data(), size_t(lightCount) * sizeof(PackedNativeLight));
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
			D3D12_UNORDERED_ACCESS_VIEW_DESC depth{};
			depth.Format = DXGI_FORMAT_R32_FLOAT;
			depth.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			requested.d3d12Device->CreateUnorderedAccessView(slot->receiverDepth->resource.get(), nullptr, &depth, cpu);
			cpu.ptr += step;

			ID3D12Resource* lightMask = slices ? slot->lightVisibility->resource.get() : nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE clearCpu{};
			if (slices) {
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
			requested.d3d12Device->CreateShaderResourceView(useClusters ? cluster.resource : nullptr, &clusterView, cpu);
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
			gpu.ptr += step;
			command->SetComputeRootDescriptorTable(6, gpu);
			command->SetComputeRootShaderResourceView(3, slot->lightUpload->GetGPUVirtualAddress());
			command->SetComputeRootConstantBufferView(4, slot->cameraUpload->GetGPUVirtualAddress());
			command->SetComputeRootShaderResourceView(5, (slot->characters ? slot->characters->acceleration : slot->scene->acceleration)->GetGPUVirtualAddress());

			command->SetComputeRootUnorderedAccessView(7, slot->primaryGrid->GetGPUVirtualAddress());

			const auto depthStart = CD3DX12_RESOURCE_BARRIER::Transition(
				slot->receiverDepth->resource.get(), D3D12_RESOURCE_STATE_COMMON,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &depthStart);
			if (slices) {
				const auto start = CD3DX12_RESOURCE_BARRIER::Transition(lightMask, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				command->ResourceBarrier(1, &start);
				auto lightGpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
				lightGpu.ptr += step;
				constexpr UINT lit[4]{};
				command->ClearUnorderedAccessViewUint(lightGpu, clearCpu, lightMask, lit, 0, nullptr);
				const auto cleared = CD3DX12_RESOURCE_BARRIER::UAV(lightMask);
				command->ResourceBarrier(1, &cleared);
			}
			if (divisor > 1u) {
				command->SetPipelineState(primaryPipeline.get());
				command->Dispatch((primaryWidth + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize,
					(primaryHeight + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize, 1);
				const auto gridReady = CD3DX12_RESOURCE_BARRIER::UAV(slot->primaryGrid.get());
				command->ResourceBarrier(1, &gridReady);
				command->SetPipelineState(pipeline.get());
			}
			command->Dispatch((maskWidth + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize,
				(maskHeight + kShadowThreadGroupSize - 1) / kShadowThreadGroupSize, 1);
			if (slices) {
				// The UAV-to-COMMON transition orders the completed UAV writes.
				const auto end = CD3DX12_RESOURCE_BARRIER::Transition(lightMask, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				command->ResourceBarrier(1, &end);
			}
			const std::array end{
				CD3DX12_RESOURCE_BARRIER::Transition(slot->receiverDepth->resource.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
			};
			command->ResourceBarrier(UINT(end.size()), end.data());
			DX::ThrowIfFailed(command->Close());

			// These are queue-side dependencies, never CPU waits or render-thread stalls.
			const auto waitIfPending = [&](ID3D12Fence* fence, uint64_t value) {
				const auto completed = fence->GetCompletedValue();
				if (completed == UINT64_MAX)
					throw std::runtime_error("Native shadow producer device removed");
				if (completed < value)
					DX::ThrowIfFailed(requested.commandQueue->Wait(fence, value));
			};
			waitIfPending(slot->scene->producerFence.get(), slot->scene->producerValue);
			// Character casters are submitted on this exact queue by the caller,
			// before Dispatch. Queue order already provides the dependency.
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
			TracyPlot("NativeLLF.visibilityWords", int64_t((lightSlotCount + 31u) / 32u));
			TracyPlot("NativeLLF.tracedEmitters", int64_t(lightCount));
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
					attempted->scene.reset();
					attempted->characters.reset();
					attempted->clusterOwner.reset();
					// The command list may still be open here, so reusing this slot would fail its Reset.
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
