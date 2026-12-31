#include "DX12NativeShadowTrace.h"
#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "../../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "../../../package/Shaders/Common/NativeReceiverGrid.hlsli"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "DX12ControlMode.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12TaskScheduler.h"
#include "GpuPass.h"
#include "IlluminationAtlas.h"
#include "IlluminationShadowFilter.h"
#include "NativeLightPublication.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "ShadowSlotPolicy.h"
#include "SurfaceVisibilityDeadline.h"
#include "Utils/D3D.h"
#include "Utils/PerfUtils.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <directx/d3dx12.h>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kReceiverDescriptor = 3u;
		constexpr UINT kRawShadowDescriptor = kReceiverDescriptor + 1u;
		constexpr UINT kFirstGuideDescriptor = kRawShadowDescriptor + 1u;
		constexpr UINT kShadowAuxiliaryUAVs = 3u;
		constexpr auto kRawShadowFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr uint32_t kReceiverRetryUses = 60;
		constexpr UINT kGuideRoots = 4;
		constexpr UINT kShadowRoots = 10;
		constexpr UINT kShadowGeometry = kFirstGuideDescriptor + kMaxLightVisibilitySlots;
		enum CutoutRoot : UINT
		{
			StaticDirectory,
			MovingDirectory,
			StaticAlpha,
			MovingAlpha,
			DirectorySize,
			GeometryPages,
			CutoutRoots
		};

		void AddCutoutRoots(D3D12_ROOT_PARAMETER* roots, D3D12_DESCRIPTOR_RANGE& range)
		{
			constexpr UINT kCutoutSpace = 2, kGeometrySpace = 1;
			for (UINT i = StaticDirectory; i <= MovingAlpha; ++i) {
				roots[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				roots[i].Descriptor = { i, kCutoutSpace };
			}
			roots[DirectorySize].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			roots[DirectorySize].Constants = { 0, kCutoutSpace, 2 };
			roots[GeometryPages].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kHitGeometrySlots, 0, kGeometrySpace, 0 };
			roots[GeometryPages].DescriptorTable = { 1, &range };
		}

		void BindCutouts(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12DescriptorHeap* heap, UINT firstDescriptor, UINT firstRoot,
			const TopLevel& scene, const CharacterCasterFrame* moving, HitUpload& upload,
			std::shared_ptr<const CutoutSet>& cutouts, CutoutCache* cache)
		{
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const CD3DX12_CPU_DESCRIPTOR_HANDLE cpu(heap->GetCPUDescriptorHandleForHeapStart(), firstDescriptor, step);
			const CD3DX12_GPU_DESCRIPTOR_HANDLE gpu(heap->GetGPUDescriptorHandleForHeapStart(), firstDescriptor, step);
			const auto geometry = scene.inputs->illuminationCutouts ? scene.illumination : nullptr;
			const auto surfaces = moving && moving->HasCutout() ? std::span(moving->surfaces) : std::span<const CharacterSurface>{};
			auto* dynamic = upload.BindGeometry(device, cpu, geometry, surfaces, false, true);
			if (cache)
				cutouts = cache->Update(device, scene.illumination, upload.movingPaths);
			const auto fallback = dynamic->GetGPUVirtualAddress();
			const uint32_t counts[]{ geometry ? uint32_t(scene.inputs->geometry.size()) : 0u, uint32_t(surfaces.size()) };
			list->SetComputeRootShaderResourceView(firstRoot + StaticDirectory, geometry ? geometry->directory->GetGPUVirtualAddress() : fallback);
			list->SetComputeRootShaderResourceView(firstRoot + MovingDirectory, fallback);
			cutouts->Bind(list, firstRoot + StaticAlpha, fallback);
			list->SetComputeRoot32BitConstants(firstRoot + DirectorySize, UINT(std::size(counts)), counts, 0);
			list->SetComputeRootDescriptorTable(firstRoot + GeometryPages, gpu);
		}

		void ConfigureMaterials(ShadowMaskFrame& slot, const GraphicsBackend& backend, uint64_t tracked)
		{
			if (!slot.materialsRequested || !slot.receiverDepth || slot.materialHits)
				return;
			auto* device = backend.d3d12Device.get();
			const uint64_t bytes = uint64_t(slot.width) * slot.height * kPrimaryRecordBytes;
			const auto allowance = VideoMemoryBudget::Query(device, tracked).effectiveBytes;
			slot.materialRetryUses = kReceiverRetryUses;
			if (bytes > UINT32_MAX || bytes > allowance || tracked > allowance - bytes)
				return;
			try {
				slot.materialHits = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_COMMON, L"RaytracedIllumination::PrimaryMaterials");
				slot.allocationBytes += bytes;
				slot.materialRetryUses = 0;
				slot.unusedMaterialUAV = nullptr;
			} catch (...) {
				logger::warn("[Raytraced Illumination] Primary material records unavailable, retaining matched raster attributes");
			}
		}

		// An optional receiver allocation must never displace or suppress the direct visibility mask.
		void ConfigureReceiver(ShadowMaskFrame& slot, const GraphicsBackend& backend, bool enabled, uint64_t tracked)
		{
			auto* device = backend.d3d12Device.get();
			slot.receiverRequested = enabled;
			slot.allocationBytes -= slot.receiverBytes;
			slot.receiverBytes = 0;
			slot.receiverDepth.reset();
			if (enabled) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Format = DXGI_FORMAT_R32_UINT;
				desc.MipLevels = desc.SampleDesc.Count = 1;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.Width = slot.width;
				desc.Height = slot.height;
				desc.ArraySize = 1;
				const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
				const auto bytes = device->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
				const auto allowance = VideoMemoryBudget::Query(device, tracked).effectiveBytes;
				if (bytes && bytes != UINT64_MAX && bytes <= allowance && tracked <= allowance - bytes) {
					try {
						slot.receiverDepth = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "DX12NativeScene::ReceiverDepth");
						slot.receiverBytes = bytes;
						slot.allocationBytes += bytes;
					} catch (...) {
						logger::warn("[DX12NativeScene] Shared receiver distance unavailable");
					}
				}
			}
			slot.receiverRetryUses = enabled && !slot.receiverDepth ? kReceiverRetryUses : 0;
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			auto handle = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += SIZE_T(kReceiverDescriptor) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			device->CreateUnorderedAccessView(slot.receiverDepth ? slot.receiverDepth->resource.get() : nullptr, nullptr, &view, handle);
		}

		struct Constants
		{
			Matrix projectionInverse, viewInverse;
			float4 positionAdjust;
			uint32_t width, height, lightCount, projectionMode;
			float reach, nearExclusionRadius;
			uint32_t characterCasters, useWorldClusters;
			float4 dynamicBoundsMin, dynamicBoundsMax;
			uint32_t staticValidationPhase, shareReceiver;
			uint32_t diagnosticStride, diagnosticLight, staticGeometryMask, guideEnabled;
			float softness, emitterRadius;
			float4 dominantLight;
		};
		static_assert(sizeof(Constants) <= D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		static_assert(offsetof(Constants, dynamicBoundsMin) == 176 && offsetof(Constants, staticValidationPhase) == 208 &&
					  offsetof(Constants, shareReceiver) == 212 && offsetof(Constants, diagnosticStride) == 216 &&
					  offsetof(Constants, staticGeometryMask) == 224 && offsetof(Constants, softness) == 232 &&
					  offsetof(Constants, emitterRadius) == 236 && offsetof(Constants, dominantLight) == 240);
		uint32_t ProjectionMode(const Matrix& m)
		{
			if (m._31 != 0.0f || m._32 != 0.0f || m._41 != 0.0f || m._42 != 0.0f)
				return 0;
			const float z0 = m._34, w0 = m._44;
			const float z1 = m._33 + m._34, w1 = m._43 + m._44;
			const float order0 = std::abs(z0) * std::abs(w1), order1 = std::abs(z1) * std::abs(w0);
			if (!std::isfinite(order0) || !std::isfinite(order1))
				return 0;
			const bool reversed = order0 > order1;
			return ((reversed ? w0 : w1) == 0.0f ? 3u : 1u) + uint32_t(reversed);
		}
		winrt::com_ptr<ID3D12Resource> UploadBuffer(ID3D12Device* device, UINT64 bytes, const wchar_t* name = nullptr)
		{
			return Util::CreateNativeResource(device, D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(bytes),
				D3D12_RESOURCE_STATE_GENERIC_READ, name);
		}
		winrt::com_ptr<ID3D12Resource> LocalBuffer(ID3D12Device* device, UINT64 bytes, const wchar_t* name = nullptr)
		{
			return Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(bytes),
				D3D12_RESOURCE_STATE_COMMON, name);
		}
	}

	Startup::Program Startup::BuildGuides(ID3D12Device* device, bool illumination)
	{
		Program program;
		D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER params[kGuideRoots + CutoutRoots]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 2;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[2].Constants = { 0, 0, 6 };
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[3].DescriptorTable = { 1, &range };
		D3D12_DESCRIPTOR_RANGE geometry{};
		if (illumination)
			AddCutoutRoots(params + kGuideRoots, geometry);
		const D3D12_ROOT_SIGNATURE_DESC signature{ illumination ? UINT(std::size(params)) : kGuideRoots, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		winrt::com_ptr<ID3D12PipelineState> newState;
		if (illumination) {
			program.rays.Create(device, newRoot.get(), IlluminationPipeline::Program::StaticGuide);
		} else {
			const auto bytes = Shaders::kStaticGuide.Read();
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = newRoot.get();
			description.CS = { bytes.data(), bytes.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(newState.put())));
			newState->SetName(L"NativeLLF::StaticGuidePipeline");
		}
		newRoot->SetName(L"NativeLLF::StaticGuideRoot");
		program.root = std::move(newRoot);
		program.pipeline = std::move(newState);
		return program;
	}

	// Each immutable guide owns its GPU production resources until the producer fence retires.
	struct ShadowMaskTrace::StaticGuideCache
	{
		static constexpr uint32_t kResolution = 128u;
		static constexpr uint32_t kGuideDescriptors = kMaxLightVisibilitySlots;
		static constexpr uint32_t kBuildInterval = 4u;
		struct Key
		{
			std::array<float, 4> light, cone;
			float exclusion, reach;
			uint32_t scope, mask;
			uint64_t revision, alphaRevision;
			bool operator==(const Key&) const = default;
		};
		struct KeyHash
		{
			size_t operator()(const Key& key) const noexcept
			{
				size_t value = std::hash<uint64_t>{}(key.revision);
				const auto add = [&value](size_t part) { value ^= part + (value << 6) + (value >> 2); };
				for (float component : key.light)
					add(std::hash<float>{}(component));
				for (float component : key.cone)
					add(std::hash<float>{}(component));
				add(std::hash<float>{}(key.exclusion));
				add(std::hash<float>{}(key.reach));
				add(std::hash<uint32_t>{}(key.scope));
				add(std::hash<uint32_t>{}(key.mask));
				add(std::hash<uint64_t>{}(key.alphaRevision));
				return value;
			}
		};
		struct Pipeline
		{
			winrt::com_ptr<ID3D12CommandQueue> queue;
			winrt::com_ptr<ID3D12RootSignature> root;
			winrt::com_ptr<ID3D12PipelineState> state;
			IlluminationPipeline guidePipeline;
			void Initialize(ID3D12Device* device, bool illumination)
			{
				if (root)
					return;
				auto program = Startup::AcquireOrBuild(device, Startup::Stage::Guides, Startup::BuildGuides, illumination);
				D3D12_COMMAND_QUEUE_DESC queueDesc{};
				queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
				winrt::com_ptr<ID3D12CommandQueue> newQueue;
				DX::ThrowIfFailed(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(newQueue.put())));
				newQueue->SetName(L"NativeLLF::StaticGuideQueue");
				queue = std::move(newQueue);
				root = std::move(program.root);
				state = std::move(program.pipeline);
				guidePipeline = std::move(program.rays);
			}
		};
		struct Entry
		{
			Key key{};
			uint64_t allocationBytes = 0;
			winrt::com_ptr<ID3D12Resource> texture;
		};
		struct Build
		{
			std::shared_ptr<Entry> entry = std::make_shared<Entry>();
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<Pipeline> pipeline;
			std::shared_ptr<const CutoutSet> cutouts;
			std::shared_ptr<HitUpload> hitUpload;
			winrt::com_ptr<ID3D12Resource> lights;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			winrt::com_ptr<ID3D12Fence> fence;
			std::atomic<bool> done{ false };
			bool submitted = false, success = false;
#ifdef TRACY_ENABLE
			winrt::com_ptr<ID3D12QueryHeap> timestamps;
			winrt::com_ptr<ID3D12Resource> timestampReadback;
			uint64_t timestampFrequency = 0;
#endif
			bool mayYield = true, yielded = false, illumination = false;

			/** @brief Reports whether to give way to a surface trace, which the build after one that did must not do. */
			bool Yields()
			{
				yielded = mayYield && PendingSurfaceVisibilityDeadline();
				return yielded;
			}

			void Run(const GraphicsBackend& backend, PackedNativeLight record, float nearRadius)
			{
				ZoneScopedN("NativeLLF::BuildStaticGuide");
				struct Notify
				{
					Build& job;
					~Notify() { job.done.store(true, std::memory_order_release); }
				} notify{ *this };
				try {
					if (Yields())
						return;
					auto* nativeDevice = backend.d3d12Device.get();
					const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, kResolution, kResolution, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const auto bytes = nativeDevice->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
					if (!bytes || bytes == UINT64_MAX || bytes > VideoMemoryBudget::Query(nativeDevice, 0).effectiveBytes)
						return;
					pipeline->Initialize(nativeDevice, illumination);
					entry->texture = Util::CreateNativeResource(nativeDevice, D3D12_HEAP_TYPE_DEFAULT, desc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NativeLLF::StaticGuideDepth");
					entry->allocationBytes = bytes;
					lights = UploadBuffer(nativeDevice, sizeof(record), L"NativeLLF::StaticGuideLight");
					Util::WriteNativeUpload(lights.get(), &record, sizeof(record));
					D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
					heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
					heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
					heapDesc.NumDescriptors = 1 + (illumination ? kHitGeometrySlots : 0u);
					DX::ThrowIfFailed(nativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
					heap->SetName(L"NativeLLF::StaticGuideDescriptors");
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = DXGI_FORMAT_R32_FLOAT;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
					view.Texture2DArray.ArraySize = 1;
					nativeDevice->CreateUnorderedAccessView(entry->texture.get(), nullptr, &view, heap->GetCPUDescriptorHandleForHeapStart());
					DX::ThrowIfFailed(nativeDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(allocator.put())));
					DX::ThrowIfFailed(nativeDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator.get(), pipeline->state.get(), IID_PPV_ARGS(commands.put())));
					DX::ThrowIfFailed(nativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
					allocator->SetName(L"NativeLLF::StaticGuideAllocator");
					commands->SetName(L"NativeLLF::StaticGuideCommands");
					fence->SetName(L"NativeLLF::StaticGuideFence");
					const uint32_t constants[]{ 0, 1, entry->key.mask, kResolution, std::bit_cast<uint32_t>(entry->key.reach), std::bit_cast<uint32_t>(nearRadius) };
					ID3D12DescriptorHeap* heaps[]{ heap.get() };
					commands->SetDescriptorHeaps(1, heaps);
					commands->SetComputeRootSignature(pipeline->root.get());
					commands->SetComputeRootShaderResourceView(0, scene->acceleration->GetGPUVirtualAddress());
					commands->SetComputeRootShaderResourceView(1, lights->GetGPUVirtualAddress());
					commands->SetComputeRoot32BitConstants(2, UINT(std::size(constants)), constants, 0);
					commands->SetComputeRootDescriptorTable(3, heap->GetGPUDescriptorHandleForHeapStart());
					if (illumination) {
						hitUpload = std::make_shared<HitUpload>();
						BindCutouts(nativeDevice, commands.get(), heap.get(), 1, kGuideRoots, *scene, nullptr, *hitUpload, cutouts, nullptr);
					}
#ifdef TRACY_ENABLE
					D3D12_QUERY_HEAP_DESC queryDesc{};
					queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
					queryDesc.Count = 2;
					const auto readHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
					const auto readDesc = CD3DX12_RESOURCE_DESC::Buffer(2 * sizeof(uint64_t));
					if (SUCCEEDED(pipeline->queue->GetTimestampFrequency(&timestampFrequency)) &&
						SUCCEEDED(nativeDevice->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(timestamps.put()))) &&
						SUCCEEDED(nativeDevice->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &readDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(timestampReadback.put())))) {
						timestamps->SetName(L"NativeLLF::StaticGuideTimestamps");
						timestampReadback->SetName(L"NativeLLF::StaticGuideTimestampReadback");
						commands->EndQuery(timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
					} else {
						timestamps = nullptr;
					}
#endif
					if (illumination)
						pipeline->guidePipeline.Dispatch(commands.as<ID3D12GraphicsCommandList4>().get(), kResolution, kResolution);
					else
						commands->Dispatch(kResolution / 8u, kResolution / 8u, 1);
#ifdef TRACY_ENABLE
					if (timestamps) {
						commands->EndQuery(timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
						commands->ResolveQueryData(timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, timestampReadback.get(), 0);
					}
#endif
					const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(entry->texture.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					commands->ResourceBarrier(1, &barrier);
					DX::ThrowIfFailed(commands->Close());
					if (Yields())
						return;
					const auto completed = scene->producerFence->GetCompletedValue();
					if (completed == UINT64_MAX || completed < scene->producerValue)
						return;
					ID3D12CommandList* lists[]{ commands.get() };
					pipeline->queue->ExecuteCommandLists(1, lists);
					submitted = true;
					DX::ThrowIfFailed(pipeline->queue->Signal(fence.get(), 1));
					success = true;
				} catch (...) {
					try {
						logger::warn("[DX12NativeScene] Static guide generation failed: {}", Util::DescribeCurrentD3DException());
					} catch (...) {}
				}
			}
		};
		struct Selection
		{
			std::vector<std::shared_ptr<const Entry>> entries;
			std::vector<uint32_t> mapping;
		};
		std::shared_ptr<Pipeline> pipeline = std::make_shared<Pipeline>();
		std::shared_ptr<Build> pending;
		struct CachedEntry
		{
			std::shared_ptr<const Entry> entry;
			uint32_t lastUsed;
		};
		std::unordered_map<Key, CachedEntry, KeyHash> entries;
		uint32_t lastBudgetFrame = UINT32_MAX;
		uint32_t lastRequest = UINT32_MAX;
		bool budgetAllowsBuild = true;
		bool lastYielded = false;
		bool failed = false;
		~StaticGuideCache()
		{
			if (pending && pending->done.load(std::memory_order_acquire) && pending->submitted)
				RetireAfterFences(pending, device, { FencePoint(pending->fence.get(), pending->success ? 1u : UINT64_MAX) });
		}
		winrt::com_ptr<ID3D12Device> device;
		std::shared_ptr<Selection> Select(const GraphicsBackend& backend, const std::shared_ptr<const TopLevel>& scene,
			const NativeLLF::Frame& inventory, uint32_t frame, const ShadowTraceControls& controls, uint32_t count,
			const std::shared_ptr<const CutoutSet>& cutouts)
		{
			auto selection = std::make_shared<Selection>();
			selection->mapping.resize(count, UINT32_MAX);
			if (!controls.UsesStaticGuides() || (controls.illumination &&
													(!cutouts || !cutouts->staticReady || cutouts->geometry.lock() != scene->illumination)))
				return selection;
			device = backend.d3d12Device;
			if (pending && pending->done.load(std::memory_order_acquire)) {
				const auto finished = pending->submitted ? pending->fence->GetCompletedValue() : 0u;
				lastYielded = pending->yielded;
				if (pending->success && finished != UINT64_MAX && finished >= 1u) {
#ifdef TRACY_ENABLE
					if (pending->timestamps && pending->timestampReadback && pending->timestampFrequency) {
						void* mapped = nullptr;
						const D3D12_RANGE read{ 0, 2 * sizeof(uint64_t) };
						if (SUCCEEDED(pending->timestampReadback->Map(0, &read, &mapped))) {
							const auto* ticks = static_cast<const uint64_t*>(mapped);
							if (ticks[1] >= ticks[0])
								TracyPlot("NativeLLF.staticGuideBuildGpuMs", double(ticks[1] - ticks[0]) * 1000.0 / double(pending->timestampFrequency));
							const D3D12_RANGE noWrite{ 0, 0 };
							pending->timestampReadback->Unmap(0, &noWrite);
						}
					}
#endif
					entries.insert_or_assign(pending->entry->key, CachedEntry{ pending->entry, frame });
					pending.reset();
				} else if (!pending->submitted) {
					pending.reset();
				} else if (!pending->success || finished == UINT64_MAX) {
					failed = true;
				}
			}
			const float reach = controls.reach > 0.0f ? controls.reach : kNativeSurfaceShadowReach;
			const auto shadowRevision = scene->geometryRevision;
			const uint64_t alphaRevision = controls.illumination ? cutouts->staticRevision : 0;
			const auto keyFor = [&](const PackedNativeLight& r) {
				return Key{ r[0], r[2], controls.EmitterExclusion() * std::max(1.0f, r[3][0]), reach,
					scene->scope, controls.illumination ? kIlluminationGeometry : kStaticCasters, shadowRevision, alphaRevision };
			};
			std::vector<std::optional<Key>> keys(count);
			std::unordered_set<Key, KeyHash> wanted;
			wanted.reserve(count);
			for (uint32_t i = 0; i < count; ++i) {
				const auto& record = inventory.shadowEmitters[i];
				if (!(record[1][0] > 0.0f))
					continue;
				const auto key = keyFor(record);
				if (!std::ranges::all_of(key.light, [](float v) { return std::isfinite(v); }) ||
					!std::ranges::all_of(key.cone, [](float v) { return std::isfinite(v); }) ||
					!std::isfinite(key.exclusion) || !std::isfinite(key.reach))
					continue;
				keys[i] = key;
				wanted.insert(key);
			}
			std::erase_if(entries, [&](const auto& item) {
				return item.first.scope != scene->scope || item.first.revision != shadowRevision || item.first.alphaRevision != alphaRevision;
			});
			for (const auto& key : wanted)
				if (const auto found = entries.find(key); found != entries.end())
					found->second.lastUsed = frame;
			uint64_t excess = 0;
			if (lastBudgetFrame != frame) {
				lastBudgetFrame = frame;
				const auto budget = VideoMemoryBudget::Query(device.get(), 0);
				if (budget.localBudget) {
					const auto reserve = VideoMemoryBudget::Reserve(budget.localBudget);
					const auto target = budget.localBudget - reserve;
					excess = budget.localUsage > target ? budget.localUsage - target : 0;
				}
				budgetAllowsBuild = excess == 0;
			}
			if (excess || entries.size() > kGuideDescriptors) {
				std::vector<Key> evictionOrder;
				evictionOrder.reserve(entries.size());
				for (const auto& item : entries)
					evictionOrder.push_back(item.first);
				std::ranges::sort(evictionOrder, [&](const Key& left, const Key& right) {
					const bool leftWanted = wanted.contains(left), rightWanted = wanted.contains(right);
					if (leftWanted != rightWanted)
						return !leftWanted;
					return uint32_t(frame - entries.at(left).lastUsed) > uint32_t(frame - entries.at(right).lastUsed);
				});
				for (const auto& key : evictionOrder) {
					if (!excess && entries.size() <= kGuideDescriptors)
						break;
					const auto found = entries.find(key);
					const auto bytes = found->second.entry->allocationBytes;
					entries.erase(found);
					excess = excess > bytes ? excess - bytes : 0;
				}
			}
			selection->entries.reserve(entries.size());
			std::unordered_map<Key, uint32_t, KeyHash> mapped;
			mapped.reserve(entries.size());
			uint32_t next = UINT32_MAX, matched = 0;
			for (uint32_t i = 0; i < count; ++i) {
				if (!keys[i])
					continue;
				const auto& key = *keys[i];
				const auto found = entries.find(key);
				if (found == entries.end()) {
					if (next == UINT32_MAX && inventory.shadowEmitters[i][1][2] > 0.0f)
						next = i;
					continue;
				}
				const auto [slot, inserted] = mapped.try_emplace(key, uint32_t(selection->entries.size()));
				if (inserted)
					selection->entries.push_back(found->second.entry);
				selection->mapping[i] = slot->second;
				++matched;
			}
			uint64_t residentBytes = 0;
			for (const auto& entry : entries)
				residentBytes += entry.second.entry->allocationBytes;
			TracyPlot("NativeLLF.staticGuideResident", int64_t(entries.size()));
			TracyPlot("NativeLLF.staticGuideResidentBytes", int64_t(residentBytes));
			TracyPlot("NativeLLF.staticGuideMappedLights", int64_t(matched));
			if (!failed && !pending && budgetAllowsBuild && next != UINT32_MAX &&
				(lastRequest == UINT32_MAX || uint32_t(frame - lastRequest) >= kBuildInterval)) {
				lastRequest = frame;
				auto job = std::make_shared<Build>();
				job->entry->key = *keys[next];
				job->scene = scene;
				job->pipeline = pipeline;
				job->illumination = controls.illumination;
				job->cutouts = cutouts;
				job->mayYield = !lastYielded;
				if (auto scheduler = DX12::GetTaskScheduler()) {
					const auto record = inventory.shadowEmitters[next];
					const float nearRadius = controls.EmitterExclusion();
					if (scheduler->TrySubmit(DX12::TaskLane::StaticGuide, [job, backend, record, nearRadius] {
							job->Run(backend, record, nearRadius);
							if (job->submitted)
								RetireAfterFences(job, backend.d3d12Device, { FencePoint(job->fence.get(), job->success ? 1u : UINT64_MAX) });
						}))
						pending = std::move(job);
				}
			}
			return selection;
		}
	};

	struct ShadowMaskTrace::InputPreparation
	{
		std::shared_ptr<const NativeLLF::Frame> inventory;
		std::atomic<bool> started{ false }, done{ false };
		static constexpr UINT64 kRecordsOffset = sizeof(NativeLLF::Frame::shadowSourceWords);
		static_assert(kRecordsOffset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0);
		winrt::com_ptr<ID3D12Resource> upload, local;
		bool resident = false;         // Only the serialized visibility submissions read or update this flag.
		ClusterResource earlyCluster;  // Render-owner lease; recording receives its own copy.

		static uint32_t Count(const NativeLLF::Frame& inventory)
		{
			return ShadowVisibilityCount(uint32_t(std::min(inventory.shadowEmitters.size(), size_t(kMaxShadowLights))));
		}

		void Run(const GraphicsBackend& requested)
		{
			if (started.exchange(true, std::memory_order_acq_rel))
				return;
			ZoneScopedN("NativeLLF::PrepareShadowInventory");
			struct Notify
			{
				InputPreparation& job;
				~Notify()
				{
					job.done.store(true, std::memory_order_release);
					job.done.notify_all();
				}
			} notify{ *this };
			try {
				const size_t lightBytes = size_t(Count(*inventory)) * sizeof(PackedNativeLight);
				const auto bytes = kRecordsOffset + lightBytes;
				auto* device = requested.d3d12Device.get();
				auto staging = UploadBuffer(device, bytes, L"NativeLLF::ShadowInputUpload");
				{
					Util::NativeUploadMapping mapping(staging.get());
					mapping.Write(0, inventory->shadowSourceWords.data(), kRecordsOffset);
					mapping.Write(kRecordsOffset, inventory->shadowEmitters.data(), lightBytes);
				}
				local = LocalBuffer(device, bytes, L"NativeLLF::ShadowInputLocal");
				upload = std::move(staging);
			} catch (...) {}
		}
	};

	std::shared_ptr<ShadowMaskTrace::InputPreparation> ShadowMaskTrace::SelectInputs(
		std::shared_ptr<const NativeLLF::Frame> inventory, const GraphicsBackend* prewarm)
	{
		if (inputPreparation && inputPreparation->inventory == inventory &&
			(!inputPreparation->done.load(std::memory_order_acquire) || inputPreparation->local)) {
			if (!inputPreparation->earlyCluster.resource && inventory->shadowClusterMappingValid)
				inputPreparation->earlyCluster = NativeLLF::GetRenderer().GetCompletedClusterResource(*inventory);
			return inputPreparation;
		}
		auto job = std::make_shared<InputPreparation>();
		job->inventory = std::move(inventory);
		if (job->inventory->shadowClusterMappingValid)
			job->earlyCluster = NativeLLF::GetRenderer().GetCompletedClusterResource(*job->inventory);
		inputPreparation = job;
		if (prewarm) {
			if (const auto scheduler = DX12::GetTaskScheduler())
				scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [job, requested = *prewarm] { job->Run(requested); });
		}
		return job;
	}

	struct ShadowMaskTrace::SlotPreparation
	{
		uint32_t width = 0, height = 0, capacity = 0;
		std::shared_ptr<ShadowMaskFrame> slot;
		std::atomic<bool> started{ false }, done{ false };
		std::function<void()> work;
	};

	uint64_t ShadowMaskTrace::TrackedSlotBytes() const
	{
		uint64_t tracked = 0;
		for (const auto& slot : slots) {
			if (!slot)
				continue;
			if (tracked > UINT64_MAX - slot->allocationBytes)
				throw std::runtime_error("Native shadowmask size overflow");
			tracked += slot->allocationBytes;
		}
		return tracked;
	}

	std::shared_ptr<ShadowMaskFrame> ShadowMaskTrace::CreateSlot(const GraphicsBackend& requested, ID3D12PipelineState* pipeline,
		uint32_t width, uint32_t height, uint32_t capacity, uint64_t tracked, bool shareReceiver, bool illumination, bool materials)
	{
		auto replacement = std::make_shared<ShadowMaskFrame>();
		const bool receiverOnly = illumination && !capacity;
		const auto layers = capacity + uint32_t(illumination);
		const auto rawDesc = CD3DX12_RESOURCE_DESC::Tex2D(kRawShadowFormat, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		uint64_t allocation = 0;
		if (illumination && !receiverOnly) {
			allocation = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &rawDesc).SizeInBytes;
			if (!allocation || allocation == UINT64_MAX)
				throw std::runtime_error("Illumination shadow allocation unsupported");
		}
		if (!receiverOnly) {
			D3D12_FEATURE_DATA_FORMAT_SUPPORT sliceSupport{ DXGI_FORMAT_R32_UINT };
			DX::ThrowIfFailed(requested.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sliceSupport, sizeof(sliceSupport)));
			if (!(sliceSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) ||
				!(sliceSupport.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD))
				throw std::runtime_error("Native light visibility format unavailable");
			const auto sliceDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, width, height,
				static_cast<UINT16>(layers), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
			const uint64_t sliceBytes = requested.d3d12Device->GetResourceAllocationInfo(0, 1, &sliceDesc).SizeInBytes;
			if (!sliceBytes || sliceBytes == UINT64_MAX)
				throw std::runtime_error("Native light visibility allocation unsupported");
			if (sliceBytes > UINT64_MAX - allocation)
				throw std::runtime_error("Native visibility allocation overflow");
			allocation += sliceBytes;
		}
		const uint64_t allowance = VideoMemoryBudget::Query(requested.d3d12Device.get(), tracked).effectiveBytes;
		if (allocation > allowance || tracked > allowance - allocation)
			throw std::runtime_error("Native shadowmask allocation deferred by DXGI budget");
		replacement->allocationBytes = allocation;
		replacement->lightVisibilityCapacity = capacity;
		if (!receiverOnly) {
			D3D11_TEXTURE2D_DESC sliceDesc{};
			sliceDesc.Width = width;
			sliceDesc.Height = height;
			sliceDesc.MipLevels = 1;
			sliceDesc.ArraySize = layers;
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
		descriptors.NumDescriptors = kShadowGeometry + (illumination ? kHitGeometrySlots : 0u);
		DX::ThrowIfFailed(requested.d3d12Device->CreateDescriptorHeap(
			&descriptors, IID_PPV_ARGS(replacement->descriptors.put())));
		replacement->descriptors->SetName(L"DX12NativeScene::LightVisibilityDescriptors");
		D3D12_SHADER_RESOURCE_VIEW_DESC nullGuide{};
		nullGuide.Format = DXGI_FORMAT_R32_FLOAT;
		nullGuide.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullGuide.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		nullGuide.Texture2DArray.MipLevels = 1;
		nullGuide.Texture2DArray.ArraySize = 1;
		const auto descriptorStep = requested.d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if (illumination && !receiverOnly)
			replacement->rawShadow = Util::CreateNativeResource(requested.d3d12Device.get(), D3D12_HEAP_TYPE_DEFAULT, rawDesc,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::RawShadow");
		D3D12_UNORDERED_ACCESS_VIEW_DESC rawView{};
		rawView.Format = kRawShadowFormat;
		rawView.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		auto rawHandle = replacement->descriptors->GetCPUDescriptorHandleForHeapStart();
		rawHandle.ptr += SIZE_T(kRawShadowDescriptor) * descriptorStep;
		requested.d3d12Device->CreateUnorderedAccessView(replacement->rawShadow.get(), nullptr, &rawView, rawHandle);
		auto guideHandle = replacement->descriptors->GetCPUDescriptorHandleForHeapStart();
		guideHandle.ptr += SIZE_T(kFirstGuideDescriptor) * descriptorStep;
		// The root table is shared with the fallback program. Initialize it once even on a depth-only slot.
		for (uint32_t i = 0; i < StaticGuideCache::kGuideDescriptors; ++i) {
			requested.d3d12Device->CreateShaderResourceView(nullptr, &nullGuide, guideHandle);
			guideHandle.ptr += descriptorStep;
		}
		replacement->cameraUpload = UploadBuffer(requested.d3d12Device.get(), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
			L"DX12NativeScene::LightVisibilityCameraUpload");
		DX::ThrowIfFailed(requested.d3d12Device->CreateCommandAllocator(
			requested.commandQueue->GetDesc().Type, IID_PPV_ARGS(replacement->allocator.put())));
		replacement->allocator->SetName(L"DX12NativeScene::LightVisibilityAllocator");
		DX::ThrowIfFailed(requested.d3d12Device->CreateCommandList(0,
			requested.commandQueue->GetDesc().Type, replacement->allocator.get(),
			pipeline, IID_PPV_ARGS(replacement->commands.put())));
		replacement->commands->SetName(L"DX12NativeScene::LightVisibilityCommands");
#ifdef TRACY_ENABLE
		D3D12_QUERY_HEAP_DESC timing{};
		timing.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		timing.Count = 3;
		const auto readHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
		const auto readBuffer = CD3DX12_RESOURCE_DESC::Buffer(3 * sizeof(uint64_t));
		if (SUCCEEDED(requested.commandQueue->GetTimestampFrequency(&replacement->timestampFrequency)) &&
			SUCCEEDED(requested.d3d12Device->CreateQueryHeap(&timing, IID_PPV_ARGS(replacement->timestamps.put())))) {
			replacement->timestamps->SetName(L"DX12NativeScene::LightVisibilityTimestamps");
			if (FAILED(requested.d3d12Device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &readBuffer,
					D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(replacement->timestampReadback.put()))))
				replacement->timestamps = nullptr;
			else
				replacement->timestampReadback->SetName(L"DX12NativeScene::LightVisibilityTimestampReadback");
		}
#endif
		replacement->width = width;
		replacement->height = height;
		ConfigureReceiver(*replacement, requested, shareReceiver, tracked + allocation);
		replacement->materialsRequested = materials;
		if (illumination) {
			ConfigureMaterials(*replacement, requested, tracked + replacement->allocationBytes);
			if (!replacement->materialHits)
				replacement->unusedMaterialUAV = Util::CreateNativeResource(requested.d3d12Device.get(), D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Buffer(kPrimaryRecordBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::UnusedMaterialUAV");
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_UINT;
		view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray.ArraySize = layers;
		requested.d3d12Device->CreateUnorderedAccessView(replacement->lightVisibility ? replacement->lightVisibility->resource.get() : nullptr, nullptr, &view,
			replacement->descriptors->GetCPUDescriptorHandleForHeapStart());
		DX::ThrowIfFailed(replacement->commands->Close());
		return replacement;
	}

	void ShadowMaskTrace::FinishSlotPreparation(bool wait, uint32_t width, uint32_t height, uint32_t lightCount)
	{
		if (!slotPreparation)
			return;
		if (wait && !slotPreparation->done.load(std::memory_order_acquire)) {
			slotPreparation->work();
			slotPreparation->done.wait(false, std::memory_order_acquire);
		}
		if (!slotPreparation->done.load(std::memory_order_acquire))
			return;
		auto& prepared = slotPreparation->slot;
		if (!prepared)
			oversizedChecks = 0;
		else if (prepared->width == width && prepared->height == height && ShadowVisibilityFits(prepared->lightVisibilityCapacity, lightCount)) {
			const auto finished = visibilityReady.fence12->GetCompletedValue();
			const bool keepOversized = oversizedChecks < kOversizedSlotChecks;
			const auto outdated = [&](const auto& slot) {
				return !slot || slot->width != width || slot->height != height || slot->materialsRequested != prepared->materialsRequested || !ShadowVisibilitySuits(slot->lightVisibilityCapacity, lightCount, keepOversized);
			};
			auto free = std::ranges::find_if(slots, [&](const auto& slot) { return slot && outdated(slot) && IsIdle(slot, finished); });
			if (free == slots.end())
				free = std::ranges::find_if(slots, [&](const auto& slot) { return outdated(slot) && IsIdle(slot, finished); });
			if (free != slots.end())
				*free = std::move(prepared);
			else if (std::ranges::any_of(slots, outdated))
				return;
		}
		slotPreparation.reset();
	}

	bool ShadowMaskTrace::IsIdle(const std::shared_ptr<ShadowMaskFrame>& slot, uint64_t finished)
	{
		return finished != UINT64_MAX && (!slot || (slot.use_count() == 1 && slot->readyValue <= finished));
	}

	struct ShadowMaskTrace::Warmup
	{
		ShadowMaskTrace prepared;
		std::atomic<bool> ready{ false };
	};

	void ShadowMaskTrace::Prepare(const GraphicsBackend& requested, uint32_t width, uint32_t height,
		std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t, bool shareReceiver, bool illumination, bool materials)
	{
		try {
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return;
			if (warmup && warmup->ready.load(std::memory_order_acquire))
				AdoptWarmup();
			if (illumination && !visibilityReady.fence12 && Startup::Pending(requested.d3d12Device.get(), Startup::Stage::Visibility))
				return;
			if (!visibilityReady.fence12 && !warmup && !initializationFailed) {
				auto job = std::make_shared<Warmup>();
				if (scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [job, requested, illumination] {
						try {
							job->prepared.Initialize(requested, illumination);
						} catch (...) {
							if (illumination) {
								job->prepared.initializationFailed = !Util::CaughtOutOfMemory();
								logger::error("[Raytraced Illumination] DXR shadow initialization failed: {}", Util::DescribeCurrentD3DException());
							}
						}
						job->ready.store(true, std::memory_order_release);
					}))
					warmup = std::move(job);
			}
			if ((!inventory && !(illumination && shareReceiver)) || !width || !height)
				return;
			const uint32_t lightCount = inventory ? InputPreparation::Count(*inventory) : 0u;
			if (!lightCount && !shareReceiver && !illumination)
				return;
			if (lightCount && (!inputPreparation || inputPreparation->done.load(std::memory_order_acquire)))
				SelectInputs(inventory, &requested);
			// A receiver-only capture needs neither packed visibility nor a raw shadow surface.
			const auto slotCount = inventory ? std::max(1u, lightCount) : 0u;
			FinishSlotPreparation(false, width, height, slotCount);
			if (!visibilityReady.fence12 || slotPreparation)
				return;
			const auto finished = visibilityReady.fence12->GetCompletedValue();
			const bool oversized = std::ranges::any_of(slots, [&](const auto& slot) {
				return slot && (slot->width != width || slot->height != height || ShadowVisibilityOversized(slot->lightVisibilityCapacity, slotCount));
			});
			oversizedChecks = oversized ? oversizedChecks + 1u : 0u;
			const auto readySlot = [&](const auto& slot) {
				return slot && IsIdle(slot, finished) && slot->width == width && slot->height == height &&
				       slot->materialsRequested == materials && ShadowVisibilitySuits(slot->lightVisibilityCapacity, slotCount, true);
			};
			constexpr int kIlluminationReserve = 2;
			const bool extend = illumination && std::ranges::any_of(slots, [&](const auto& slot) {
				return !slot || (IsIdle(slot, finished) && (slot->width != width || slot->height != height ||
					slot->materialsRequested != materials || !ShadowVisibilityFits(slot->lightVisibilityCapacity, slotCount)));
			});
			if (oversizedChecks < kOversizedSlotChecks &&
				(extend ? std::ranges::count_if(slots, readySlot) >= kIlluminationReserve : std::ranges::any_of(slots, readySlot)))
				return;
			if (std::ranges::none_of(slots, [&](const auto& slot) { return IsIdle(slot, finished); }))
				return;
			auto job = std::make_shared<SlotPreparation>();
			job->width = width;
			job->height = height;
			job->capacity = ShadowVisibilityTarget(slotCount);
			const auto tracked = TrackedSlotBytes();
			const std::weak_ptr<SlotPreparation> weak = job;
			job->work = [weak, requested, pipelineState = pipeline, tracked, shareReceiver, illumination, materials] {
				const auto job = weak.lock();
				if (!job || job->started.exchange(true, std::memory_order_acq_rel))
					return;
				try {
					job->slot = CreateSlot(requested, pipelineState.get(), job->width, job->height, job->capacity, tracked, shareReceiver, illumination, materials);
				} catch (...) {}
				job->done.store(true, std::memory_order_release);
				job->done.notify_all();
			};
			if (scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [job] { job->work(); }))
				slotPreparation = std::move(job);
		} catch (...) {}
	}

	void ShadowMaskTrace::AdoptWarmup()
	{
		if (!warmup || !warmup->ready.load(std::memory_order_acquire))
			return;
		auto job = std::move(warmup);
		if (visibilityReady.fence12)
			return;
		initializationFailed = job->prepared.initializationFailed;
		if (!job->prepared.visibilityReady.fence12)
			return;
		backend = std::move(job->prepared.backend);
		visibilityReady = std::move(job->prepared.visibilityReady);
		root = std::move(job->prepared.root);
		pipeline = std::move(job->prepared.pipeline);
		softPipeline = std::move(job->prepared.softPipeline);
		visibilityPipeline = std::move(job->prepared.visibilityPipeline);
		shadowFilter = std::move(job->prepared.shadowFilter);
	}

	ShadowMaskTrace::~ShadowMaskTrace()
	{
		FinishPending(true);
		current.reset();
		slotPreparation.reset();
		inputPreparation.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			dependencies.push_back(FencePoint(visibilityReady.fence12.get(), slot->readyValue));
			RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, softPipeline, visibilityPipeline, shadowFilter, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
		}
	}

	Startup::Program Startup::BuildVisibility(ID3D12Device* device, bool illumination)
	{
		D3D12_DESCRIPTOR_RANGE ranges[4]{};
		ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 0, 0 };
		ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kShadowAuxiliaryUAVs, 1, 0, 0 };
		ranges[3] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxLightVisibilitySlots, 7, 0, 0 };
		constexpr UINT materialRoot = kShadowRoots + CutoutRoots;
		D3D12_ROOT_PARAMETER params[materialRoot + 1]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = { 1, &ranges[0] };
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[2].Descriptor.ShaderRegister = 2;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[3].Descriptor.ShaderRegister = 0;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[4].Descriptor.ShaderRegister = 3;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[5].DescriptorTable = { 1, &ranges[1] };
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[6].Descriptor.ShaderRegister = 5;
		params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[7].DescriptorTable = { 1, &ranges[2] };
		params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[8].Descriptor.ShaderRegister = 6;
		params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[9].DescriptorTable = { 1, &ranges[3] };
		D3D12_DESCRIPTOR_RANGE geometry{};
		if (illumination) {
			AddCutoutRoots(params + kShadowRoots, geometry);
			params[materialRoot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			params[materialRoot].Descriptor.ShaderRegister = 4;
		}
		const D3D12_ROOT_SIGNATURE_DESC signature{
			illumination ? UINT(std::size(params)) : kShadowRoots, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE
		};
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
			serialized.put(), errors.put()));
		Program program;
		auto& newRoot = program.root;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(),
			serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		newRoot->SetName(L"NativeLLF::ShadowRoot");
		if (illumination) {
			program.rays.Create(device, newRoot.get(), IlluminationPipeline::Program::Shadow);
		} else {
			const auto shader = Shaders::kRawShadows.Read();
			D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
			pipelineDesc.pRootSignature = newRoot.get();
			pipelineDesc.CS = { shader.data(), shader.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(program.pipeline.put())));
			program.pipeline->SetName(L"NativeLLF::HardShadowPipeline");
			try {
				const auto softShader = Shaders::kSoftShadows.Read();
				pipelineDesc.CS = { softShader.data(), softShader.size() };
				DX::ThrowIfFailed(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(program.soft.put())));
				program.soft->SetName(L"NativeLLF::SoftShadowPipeline");
			} catch (...) {
				logger::warn("[DX12NativeScene] Soft shadow pipeline unavailable; retaining hard shadows");
			}
		}
		return program;
	}

	void ShadowMaskTrace::Initialize(const GraphicsBackend& requested, bool illumination)
	{
		if (visibilityReady.fence12)
			return;
		backend = requested;
		auto* device = backend.d3d12Device.get();
		if (!device || !backend.commandQueue)
			throw std::runtime_error("DX12 Native Scene queue unavailable");

		auto program = Startup::AcquireOrBuild(device, Startup::Stage::Visibility, Startup::BuildVisibility, illumination);
		visibilityReady.Create(device, backend.d3d11Device.get(), "DX12NativeScene::LightVisibilityReady");
		root = std::move(program.root);
		pipeline = std::move(program.pipeline);
		softPipeline = std::move(program.soft);
		visibilityPipeline = std::move(program.rays);
	}

	struct ShadowMaskTrace::Pending
	{
		std::shared_ptr<ShadowMaskFrame> slot;
		std::atomic<bool> started{ false }, done{ false };
		bool success = false, submitted = false;
	};

	void ShadowMaskTrace::FinishPending(bool wait)
	{
		if (!pending)
			return;
		if (wait && !pending->done.load(std::memory_order_acquire)) {
			ZoneScopedN("NativeLLF::WaitForShadowCommandSubmission");
#ifdef TRACY_ENABLE
			[[maybe_unused]] const auto start = pending->slot->receiverFence ? Util::GetQpcTicks() : 0;
#endif
			if (pendingWork)
				pendingWork();
			pending->done.wait(false, std::memory_order_acquire);
#ifdef TRACY_ENABLE
			if (pending->slot->receiverFence)
				TracyPlot("DX12.Illumination.PrimaryJoinUs", Util::QpcElapsedUs(start, Util::GetQpcTicks(), Util::GetQpcFrequency()));
#endif
		}
		if (!pending->done.load(std::memory_order_acquire))
			return;
		auto job = std::move(pending);
		pendingWork = {};
		auto& slot = job->slot;
		if (job->submitted) {
			if (lastDispatchFrame != slot->frame) {
				lastDispatchFrame = slot->frame;
				dispatchesThisFrame = 0;
			}
			++dispatchesThisFrame;
			TracyPlot("NativeLLF.visibilityDispatchesPerFrame", int64_t(dispatchesThisFrame));
		}
		if (job->success) {
			current = slot;
			guideCutouts = slot->cutouts;
			slot->diagnosticPending = slot->diagnosticStride != 0;
			lastLightCount.store(slot->visibilityLightCount, std::memory_order_relaxed);
			TracyPlot("NativeLLF.visibilityWords", int64_t(ShadowVisibilityCapacity(slot->visibilityLightCount)));
			TracyPlot("NativeLLF.tracedEmitters", int64_t(slot->visibilityLightCount));
			lastOutcome.store(Outcome::Dispatched, std::memory_order_relaxed);
			failureLogged = false;
		} else {
			ReportSkipped(Outcome::Failed);
			if (!job->submitted) {
				// A failed recording may have left an open command list.
				slot->readyValue = 0;
				for (auto& entry : slots)
					if (entry == slot)
						entry.reset();
			}
		}
	}

	bool ShadowMaskTrace::WithdrawReceiver(uint32_t frame)
	{
		if (!pending || pending->slot->frame != frame || (!pending->slot->rawShadow && pending->slot->lightVisibility) ||
			pending->started.exchange(true, std::memory_order_acq_rel))
			return false;
		auto slot = std::move(pending->slot);
		if (slot->deformed)
			slot->pose = {};
		pendingWork = {};
		pending.reset();
		slot->readyValue = 0;
		slot->scene.reset();
		slot->characters.reset();
		if (FAILED(slot->commands->Close())) {
			for (auto& entry : slots)
				if (entry == slot)
					entry.reset();
		}
		if (const auto scheduler = DX12::GetTaskScheduler())
			scheduler->RecordCancellation(DX12::TaskLane::SurfaceVisibility);
		return true;
	}

	void ShadowMaskTrace::Discard(uint32_t frame)
	{
		if (pending && pending->slot->frame == frame && !WithdrawReceiver(frame))
			FinishPending(true);
		if (current && current->frame == frame)
			current.reset();
	}

	void ShadowMaskTrace::BeginFrame(uint32_t frame, bool idle)
	{
		if (pending) {
			if (pending->slot->receiverFence && pending->slot->frame != frame)
				WithdrawReceiver(pending->slot->frame);
			if (pending)
				FinishPending(!idle && !pending->slot->receiverFence && pending->slot->frame != frame);
		}
		if (current && current->frame != frame)
			current.reset();
		if (!visibilityReady.fence12)
			return;
		const uint64_t finished = visibilityReady.fence12->GetCompletedValue();
		if (finished == UINT64_MAX)
			return;
		for (auto& slot : slots) {
			if (!slot || (pending && slot == pending->slot) || slot->readyValue == UINT64_MAX || slot->readyValue > finished)
				continue;
#ifdef TRACY_ENABLE
			if (slot->timingPending && slot->timestampReadback && slot->timestampFrequency) {
				void* mapped = nullptr;
				const D3D12_RANGE read{ 0, 3 * sizeof(uint64_t) };
				if (SUCCEEDED(slot->timestampReadback->Map(0, &read, &mapped))) {
					const auto* ticks = static_cast<const uint64_t*>(mapped);
					if (ticks[0] <= ticks[1] && ticks[1] <= ticks[2]) {
						const double scale = 1000.0 / double(slot->timestampFrequency);
						TracyPlot("NativeLLF.visibilityOutputSetupGpuMs", double(ticks[1] - ticks[0]) * scale);
						TracyPlot("NativeLLF.visibilityTraceGpuMs", double(ticks[2] - ticks[1]) * scale);
					}
					const D3D12_RANGE noWrite{ 0, 0 };
					slot->timestampReadback->Unmap(0, &noWrite);
				}
				slot->timingPending = false;
			}
#endif
			if (slot->diagnosticPending) {
				slot->diagnosticPending = false;
				if (slot->scene && slot->scene->inputs && slot->diagnosticReadback &&
					(!diagnosticSnapshot || uint32_t(frame - slot->frame) <= uint32_t(frame - diagnosticSnapshot->frame))) {
					const uint32_t stride = slot->diagnosticStride;
					const size_t count = size_t((slot->width + stride - 1) / stride) * ((slot->height + stride - 1) / stride);
					const D3D12_RANGE read{ 0, count * sizeof(ShadowDiagnosticPixel) };
					ShadowDiagnosticSnapshot snapshot;
					try {
						snapshot.samples.resize(count);
						void* mapped = nullptr;
						if (SUCCEEDED(slot->diagnosticReadback->Map(0, &read, &mapped))) {
							std::memcpy(snapshot.samples.data(), mapped, read.End);
							const D3D12_RANGE noWrite{ 0, 0 };
							slot->diagnosticReadback->Unmap(0, &noWrite);
							snapshot.frame = slot->frame;
							snapshot.scope = slot->scene->scope;
							snapshot.width = slot->width;
							snapshot.height = slot->height;
							snapshot.stride = stride;
							snapshot.light = slot->diagnosticLight;
							snapshot.lightReference = slot->diagnosticReference;
							snapshot.geometryMask = slot->diagnosticGeometryMask;
							snapshot.geometryRevision = slot->scene->geometryRevision;
							snapshot.preparedInstances = slot->scene->inputs->preparedInstanceCount;
							diagnosticSnapshot = std::move(snapshot);
						}
					} catch (...) {
					}
				}
			}
			if ((!slot->receiverFence || slot.use_count() == 1) && (slot->frame != frame || !slot->receiverRequested))
				slot->characters.reset();
			slot->clusterOwner.reset();
			slot->inputOwner.reset();
			slot->guideOwner.reset();
			slot->filterLifetime.reset();
			if (slot.use_count() == 1) {
				slot->scene.reset();
				if (idle)
					slot.reset();
			}
		}
	}

	bool ShadowMaskTrace::HasOffer(uint32_t frame) const
	{
		return (pending && pending->slot->frame == frame) || (current && current->frame == frame);
	}

	bool ShadowMaskTrace::ReceiverOnly(uint32_t frame) const
	{
		const auto& slot = pending && pending->slot->frame == frame ? pending->slot : current;
		return slot && slot->frame == frame && !slot->visibilityLightCount && !slot->dominantVisibility;
	}

	bool ShadowMaskTrace::Matches(uint32_t frame, const globals::FrameBuffer& camera, uint32_t width, uint32_t height) const
	{
		const auto slot = pending && pending->slot->frame == frame ? pending->slot : Get(frame);
		return slot && slot->width == width && slot->height == height &&
		       std::memcmp(&slot->camera.CameraProjInverse, &camera.CameraProjInverse, sizeof(Matrix)) == 0 &&
		       std::memcmp(&slot->camera.CameraViewInverse, &camera.CameraViewInverse, sizeof(Matrix)) == 0 &&
		       slot->camera.CameraPosAdjust.x == camera.CameraPosAdjust.x &&
		       slot->camera.CameraPosAdjust.y == camera.CameraPosAdjust.y &&
		       slot->camera.CameraPosAdjust.z == camera.CameraPosAdjust.z;
	}

	void ShadowMaskTrace::PrewarmStaticGuides(const GraphicsBackend& requested, std::shared_ptr<const TopLevel> scene,
		std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t frame, const ShadowTraceControls& controls)
	{
		if (!scene || !inventory || scene->scope != inventory->scope || !scene->acceleration || !scene->producerFence)
			return;
		const uint32_t lightCount = InputPreparation::Count(*inventory);
		if (!controls.UsesStaticGuides())
			return;
		try {
			if (!staticGuides)
				staticGuides = std::make_shared<StaticGuideCache>();
			staticGuides->Select(requested, scene, *inventory, frame, controls, lightCount, guideCutouts);
		} catch (...) {
		}
	}

	struct ShadowMaskTrace::RecordingParams
	{
		std::shared_ptr<Pending> job;
		GraphicsBackend requested;
		std::shared_ptr<const NativeLLF::Frame> inventoryOwner;
		std::shared_ptr<InputPreparation> inputs;
		globals::FrameBuffer worldCamera;
		ShadowTraceControls controls;
		std::shared_ptr<StaticGuideCache::Selection> guides;
		ClusterResource cluster;
		winrt::com_ptr<ID3D12RootSignature> rootSignature;
		winrt::com_ptr<ID3D12PipelineState> pipelineState;
		IlluminationPipeline visibilityPipeline;
		std::shared_ptr<IlluminationShadowFilter> shadowFilter;
		std::shared_ptr<CutoutCache> cutoutCache;
		winrt::com_ptr<ID3D12Fence> visibilityFence;
		uint64_t visibilityValue = 0;
		UINT width = 0, height = 0;
		uint32_t lightCount = 0, frame = 0;
		bool useClusters = false, useGuides = false, timed = false;
	};

	void ShadowMaskTrace::PrepareShadowResources(RecordingParams& params)
	{
		const auto& slot = params.job->slot;
		const auto& requested = params.requested;
		auto& prepared = params.inputs;
		if (params.lightCount) {
			if (!prepared->done.load(std::memory_order_acquire)) {
				prepared->Run(requested);
				prepared->done.wait(false, std::memory_order_acquire);
			}
			if (!prepared->local) {
				prepared = std::make_shared<InputPreparation>();
				prepared->inventory = params.inventoryOwner;
				prepared->Run(requested);
			}
			if (!prepared->local)
				throw std::runtime_error("Native shadow inventory preparation failed");
		}
		slot->inputOwner = prepared;
		const auto& cluster = params.cluster;
		const bool useClusters = params.lightCount && params.inventoryOwner->shadowClusterMappingValid && cluster.resource && cluster.owner && cluster.size[0] &&
		                         params.lightCount <= kClusterLightLimit && params.controls.reach > 0.0f && params.controls.reach <= kNativeSurfaceShadowReach &&
		                         (cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
		slot->clusterOwner = useClusters ? cluster.owner : nullptr;
		params.useClusters = useClusters;
		const auto bounds = slot->characters ? slot->characters->bounds.Pack() : CasterBounds::Packed{};
		bool useGuides = params.guides && std::ranges::any_of(params.guides->entries, [](const auto& entry) { return bool(entry); });
		if (useGuides) {
			try {
				const auto guideBytes = uint64_t(params.guides->mapping.size()) * sizeof(uint32_t);
				if (!slot->guideMapping || slot->guideMapping->GetDesc().Width < guideBytes) {
					slot->guideMapping = UploadBuffer(requested.d3d12Device.get(), guideBytes, L"NativeLLF::StaticGuideMapping");
				}
				Util::WriteNativeUpload(slot->guideMapping.get(), params.guides->mapping.data(), size_t(guideBytes));
			} catch (...) {
				useGuides = false;
			}
		}
		params.useGuides = useGuides;
		const auto& controls = params.controls;
		const auto flags = (slot->receiverDepth ? kShareReceiver : 0u) |
			                   (slot->materialHits && slot->receiverDepth ? kShareMaterial : 0u) |
		                   (controls.shadowTrace.quarter ? kQuarterShadow : 0u) |
		                   (controls.shadowTrace.checkerboard ? kCheckerShadow : 0u) |
		                   (controls.stochastic ? kStochasticShadow : 0u);
		const Constants camera{
			params.worldCamera.CameraProjInverse,
			params.worldCamera.CameraViewInverse,
			params.worldCamera.CameraPosAdjust,
			params.width, params.height, params.lightCount, ProjectionMode(params.worldCamera.CameraProjInverse),
			params.controls.reach, params.controls.EmitterExclusion(), slot->characters ? 1u : 0u, useClusters ? 1u : 0u,
			{ bounds.lower[0], bounds.lower[1], bounds.lower[2], bounds.lower[3] },
			{ bounds.upper[0], bounds.upper[1], bounds.upper[2], bounds.upper[3] },
			params.frame, controls.illumination ? flags : 0u,
			slot->diagnosticStride, slot->diagnosticLight, slot->diagnosticGeometryMask, useGuides ? 1u : 0u,
			controls.softness, controls.emitterRadius, controls.dominantLight
		};
		Util::WriteNativeUpload(slot->cameraUpload.get(), &camera, sizeof(camera));

		slot->debugLights.clear();
		slot->debugPreparedCount = 0;
		if (params.controls.captureDebugLights && params.lightCount) {
			const auto& lights = params.inventoryOwner->shadowLights;
			slot->debugLights.assign(lights.begin(), lights.begin() + params.lightCount);
			slot->debugPreparedCount = std::min(params.controls.debugPreparedCount, params.lightCount);
		}
	}

	void ShadowMaskTrace::RecordShadowCommandList(RecordingParams& params)
	{
		const auto& slot = params.job->slot;
		const auto& requested = params.requested;
		const auto& guides = params.guides;
		const auto& prepared = params.inputs;
		const bool useClusters = params.useClusters;
		const bool useGuides = params.useGuides;
		const UINT step = requested.d3d12Device->GetDescriptorHandleIncrementSize(
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();

		cpu.ptr += step;
		D3D12_SHADER_RESOURCE_VIEW_DESC clusterView{};
		clusterView.Format = DXGI_FORMAT_R32_UINT;
		clusterView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		clusterView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		clusterView.Texture2D.MipLevels = 1;
		requested.d3d12Device->CreateShaderResourceView(useClusters ? params.cluster.resource : nullptr, &clusterView, cpu);
		cpu.ptr += step;
		D3D12_UNORDERED_ACCESS_VIEW_DESC diagnosticView{};
		diagnosticView.Format = DXGI_FORMAT_R32_TYPELESS;
		diagnosticView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		diagnosticView.Buffer.NumElements = UINT(kShadowDiagnosticBytes / sizeof(uint32_t));
		diagnosticView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		requested.d3d12Device->CreateUnorderedAccessView(slot->diagnosticStride ? slot->diagnosticBuffer.get() : nullptr, nullptr, &diagnosticView, cpu);
		cpu.ptr += SIZE_T(kShadowAuxiliaryUAVs - 1u) * step;
		slot->guideOwner = useGuides ? guides : nullptr;
		D3D12_SHADER_RESOURCE_VIEW_DESC guideView{};
		guideView.Format = DXGI_FORMAT_R32_FLOAT;
		guideView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		guideView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		guideView.Texture2DArray.MipLevels = 1;
		guideView.Texture2DArray.ArraySize = 1;
		const uint32_t guideCount = useGuides ? uint32_t(guides->entries.size()) : 0u;
		const uint32_t rewriteCount = std::max(slot->boundGuideDescriptors, guideCount);
		for (uint32_t guideIndex = 0; guideIndex < rewriteCount; ++guideIndex) {
			cpu.ptr += step;
			const auto* entry = guideIndex < guideCount ? guides->entries[guideIndex].get() : nullptr;
			requested.d3d12Device->CreateShaderResourceView(entry ? entry->texture.get() : nullptr, &guideView, cpu);
		}
		slot->boundGuideDescriptors = guideCount;
		auto* command = slot->commands.get();
		ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
		command->SetDescriptorHeaps(1, heaps);
		command->SetComputeRootSignature(params.rootSignature.get());
		if (params.pipelineState)
			command->SetPipelineState(params.pipelineState.get());
		command->SetComputeRootShaderResourceView(0, slot->sceneAddress);
		if (params.controls.illumination)
			command->SetComputeRootUnorderedAccessView(kShadowRoots + CutoutRoots, (slot->materialHits ? slot->materialHits : slot->unusedMaterialUAV)->GetGPUVirtualAddress());
		auto gpu = slot->descriptors->GetGPUDescriptorHandleForHeapStart();
		command->SetComputeRootDescriptorTable(1, gpu);
		gpu.ptr += step;
		command->SetComputeRootDescriptorTable(5, gpu);
		gpu.ptr += step;
		command->SetComputeRootDescriptorTable(7, gpu);
		gpu.ptr += SIZE_T(kShadowAuxiliaryUAVs) * step;
		command->SetComputeRootDescriptorTable(9, gpu);
		// With no lights these root SRVs are unused. Bind a valid upload address without allocating empty buffers.
		const auto camera = slot->cameraUpload->GetGPUVirtualAddress();
		const auto words = prepared ? prepared->local->GetGPUVirtualAddress() : camera;
		const auto records = prepared ? words + InputPreparation::kRecordsOffset : camera;
		command->SetComputeRootShaderResourceView(8, useGuides ? slot->guideMapping->GetGPUVirtualAddress() : records);
		command->SetComputeRootShaderResourceView(6, words);
		command->SetComputeRootShaderResourceView(2, records);
		command->SetComputeRootConstantBufferView(3, camera);
		command->SetComputeRootShaderResourceView(4, (slot->characters ? slot->characters->acceleration : slot->scene->acceleration)->GetGPUVirtualAddress());

#ifdef TRACY_ENABLE
		params.timed = slot->timestamps && slot->timestampReadback && slot->timestampFrequency;
		if (params.timed)
			command->EndQuery(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
#endif
		D3D12_RESOURCE_BARRIER writes[4]{};
		UINT writeCount = 0;
		if (slot->lightVisibility)
			writes[writeCount++] = CD3DX12_RESOURCE_BARRIER::Transition(slot->lightVisibility->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (slot->receiverDepth)
			writes[writeCount++] = CD3DX12_RESOURCE_BARRIER::Transition(slot->receiverDepth->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (slot->materialHits)
			writes[writeCount++] = CD3DX12_RESOURCE_BARRIER::Transition(slot->materialHits.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		UINT setupCount = writeCount;
		if (prepared && !prepared->resident) {
			auto* local = prepared->local.get();
			command->CopyBufferRegion(local, 0, prepared->upload.get(), 0, local->GetDesc().Width);
			writes[setupCount++] = CD3DX12_RESOURCE_BARRIER::Transition(local, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		if (setupCount)
			command->ResourceBarrier(setupCount, writes);
#ifdef TRACY_ENABLE
		if (params.timed)
			command->EndQuery(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
#endif
		if (slot->diagnosticStride) {
			const auto start = CD3DX12_RESOURCE_BARRIER::Transition(slot->diagnosticBuffer.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &start);
		}
		const auto groups = [](UINT pixels) {
			return (pixels + kShadowTileAxis - 1u) / kShadowTileAxis;
		};
		if (params.controls.illumination) {
			if (!slot->hitUpload)
				slot->hitUpload = std::make_shared<HitUpload>();
			BindCutouts(requested.d3d12Device.get(), command, slot->descriptors.get(), kShadowGeometry, kShadowRoots,
				*slot->scene, slot->characters.get(), *slot->hitUpload, slot->cutouts, params.cutoutCache.get());
			constexpr auto tileThreads = kShadowTileAxis * kShadowTileAxis;
			const auto& trace = params.controls.shadowTrace;
			const ShadowTraceLayout grid(params.width, params.height, trace.quarter, trace.checkerboard);
			// A 2D launch can interleave neighboring tile rows within a wave and disable every static visibility probe.
			params.visibilityPipeline.Dispatch(command, groups(grid.columns) * groups(grid.rows) * tileThreads, 1, grid.planes);
			// The filter transitions RawShadow and writes a separate mask layer from the per-light words.
			if (slot->visibilityLightCount || slot->dominantVisibility)
				params.shadowFilter->Record(command, *slot, params.controls);
		} else {
			command->Dispatch(groups(params.width), groups(params.height), 1);
		}
#ifdef TRACY_ENABLE
		if (params.timed) {
			command->EndQuery(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
			command->ResolveQueryData(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, slot->timestampReadback.get(), 0);
		}
#endif
		for (UINT i = 0; i < writeCount; ++i)
			std::swap(writes[i].Transition.StateBefore, writes[i].Transition.StateAfter);
		if (writeCount)
			command->ResourceBarrier(writeCount, writes);
		if (slot->diagnosticStride) {
			const auto copy = CD3DX12_RESOURCE_BARRIER::Transition(slot->diagnosticBuffer.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			command->ResourceBarrier(1, &copy);
			const auto stride = slot->diagnosticStride;
			const uint64_t bytes = uint64_t((params.width + stride - 1) / stride) * ((params.height + stride - 1) / stride) * sizeof(ShadowDiagnosticPixel);
			command->CopyBufferRegion(slot->diagnosticReadback.get(), 0, slot->diagnosticBuffer.get(), 0, bytes);
			const auto end = CD3DX12_RESOURCE_BARRIER::Transition(slot->diagnosticBuffer.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
			command->ResourceBarrier(1, &end);
		}
		DX::ThrowIfFailed(command->Close());
	}

	void ShadowMaskTrace::SubmitShadowRecording(RecordingParams& params)
	{
		const auto& slot = params.job->slot;
		const auto& requested = params.requested;
		const auto waitIfPending = [&](ID3D12Fence* fence, uint64_t value) {
			const auto completed = fence->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("Native shadow producer device removed");
			const bool pending = completed < value;
			if (pending)
				DX::ThrowIfFailed(requested.commandQueue->Wait(fence, value));
			return pending;
		};
		[[maybe_unused]] const bool sceneWait = waitIfPending(slot->scene->producerFence.get(), slot->scene->producerValue);
		[[maybe_unused]] const bool characterWait = slot->characters && waitIfPending(slot->characters->readyFence.get(), slot->characters->readyValue);
		if (slot->deformed)
			waitIfPending(slot->motionReady.fence12.get(), slot->motionReady.value);
		TracyPlot("NativeLLF.sceneProducerQueueWait", int64_t(sceneWait));
		TracyPlot("NativeLLF.characterProducerQueueWait", int64_t(characterWait));
		ID3D12CommandList* lists[]{ slot->commands.get() };
		requested.commandQueue->ExecuteCommandLists(1, lists);
		params.job->submitted = true;
		if (params.inputs)
			params.inputs->resident = true;
#ifdef TRACY_ENABLE
		slot->timingPending = params.timed;
#endif
		DX::ThrowIfFailed(requested.commandQueue->Signal(params.visibilityFence.get(), params.visibilityValue));
		slot->readyValue = params.visibilityValue;
		PublishSurfaceVisibilityDeadline(params.visibilityFence.get(), params.visibilityValue);
		params.job->success = true;
	}

	void ShadowMaskTrace::RecordShadowCommands(RecordingParams params)
	{
		ZoneScopedN("NativeLLF::RecordShadowCommands");
		const auto& slot = params.job->slot;
		try {
			PrepareShadowResources(params);
			RecordShadowCommandList(params);
			SubmitShadowRecording(params);
		} catch (...) {
			// A failed signal must keep the submitted slot pinned until a retry succeeds.
			if (params.job->submitted) {
				if (SUCCEEDED(params.requested.commandQueue->Signal(params.visibilityFence.get(), params.visibilityValue)))
					slot->readyValue = params.visibilityValue;
			} else {
				slot->readyValue = 0;
			}
			try {
				logger::warn("[DX12NativeScene] Shadow command preparation failed: {}", Util::DescribeCurrentD3DException());
			} catch (...) {}
		}
	}

	void ShadowMaskTrace::Dispatch(const GraphicsBackend& requested,
		const globals::FrameBuffer& worldCamera, std::shared_ptr<const TopLevel> scene,
		std::shared_ptr<const NativeLLF::Frame> inventoryOwner, uint32_t frame, const ShadowTraceControls& controls)
	{
		const bool receiverOnly = controls.illumination && controls.shareReceiver && controls.dominantLight == float4{} &&
			(!inventoryOwner || inventoryOwner->shadowEmitters.empty());
		if (!inventoryOwner && !receiverOnly)
			return ReportSkipped(Outcome::NoLights);
		FinishPending(false);
		if (Matches(frame, worldCamera, controls.viewportWidth, controls.viewportHeight))
			return;
		if (controls.illumination && pending)
			return ReportSkipped(Outcome::NoFreeSlot);
		FinishPending(true);
		current.reset();
		ReportSkipped(Outcome::None);
		if (initializationFailed) {
			return ReportSkipped(Outcome::InitializationFailed);
		}
		if (!scene || !scene->acceleration || !scene->producerFence) {
			return ReportSkipped(Outcome::NoScene);
		}
		if (inventoryOwner && ((!controls.illumination && inventoryOwner->shadowLights.empty()) ||
			inventoryOwner->shadowEmitters.size() != inventoryOwner->shadowLights.size())) {
			return ReportSkipped(Outcome::NoLights);
		}
		CS_GPU_PASS_SELECT(controls.illumination, "RaytracedIllumination::DispatchShadowVisibility", "NativeLLF::DispatchShadowVisibility");
		std::shared_ptr<ShadowMaskFrame> attempted;
		try {
			AdoptWarmup();
			if (controls.illumination && !visibilityReady.fence12 &&
				(initializationFailed || warmup || Startup::Pending(requested.d3d12Device.get(), Startup::Stage::Visibility)))
				return ReportSkipped(initializationFailed ? Outcome::InitializationFailed : Outcome::NoFreeSlot);
			Initialize(requested, controls.illumination);
			const UINT width = controls.viewportWidth, height = controls.viewportHeight;
			if (!width || !height)
				return ReportSkipped(Outcome::ViewportMismatch);
			const uint32_t lightCount = receiverOnly ? 0u : InputPreparation::Count(*inventoryOwner);
			const auto slotCount = receiverOnly ? 0u : std::max(1u, lightCount);
			if (controls.illumination && !receiverOnly && !shadowFilter)
				shadowFilter = std::make_shared<IlluminationShadowFilter>(requested.d3d12Device.get());
			auto inputs = lightCount ? SelectInputs(inventoryOwner) : nullptr;
			std::shared_ptr<StaticGuideCache::Selection> guides;
			try {
				if (lightCount && controls.UsesStaticGuides()) {
					if (!staticGuides)
						staticGuides = std::make_shared<StaticGuideCache>();
					guides = staticGuides->Select(requested, scene, *inventoryOwner, frame, controls, lightCount, guideCutouts);
				}
			} catch (...) {}
			FinishSlotPreparation(false, width, height, slotCount);
			auto finished = visibilityReady.fence12->GetCompletedValue();
			if (finished == UINT64_MAX)
				return ReportSkipped(Outcome::Failed);
			const auto matching = [&](const auto& slot) {
				return slot && IsIdle(slot, finished) && slot->width == width && slot->height == height && slot->materialsRequested == controls.materials &&
					ShadowVisibilityFits(slot->lightVisibilityCapacity, slotCount);
			};
			auto it = std::ranges::find_if(slots, matching);
			if (controls.illumination && it == slots.end() && slotPreparation &&
				slotPreparation->width == width && slotPreparation->height == height &&
				ShadowVisibilityFits(slotPreparation->capacity, slotCount)) {
				TracyPlot("DX12.Illumination.PrimaryPreparing", int64_t(1));
				return ReportSkipped(Outcome::NoFreeSlot);
			}
			if (it == slots.end() && slotPreparation && slotPreparation->width == width && slotPreparation->height == height &&
				ShadowVisibilityFits(slotPreparation->capacity, slotCount) && std::ranges::any_of(slots, [&](const auto& slot) { return IsIdle(slot, finished); })) {
				FinishSlotPreparation(true, width, height, slotCount);
				it = std::ranges::find_if(slots, matching);
			}
			if (it == slots.end()) {
				finished = visibilityReady.fence12->GetCompletedValue();
				it = std::ranges::find_if(slots, [&](const auto& slot) { return IsIdle(slot, finished); });
			}
			if (controls.illumination)
				TracyPlot("DX12.Illumination.PrimarySlotMiss", int64_t(it == slots.end()));
			if (it == slots.end())
				return ReportSkipped(Outcome::NoFreeSlot);
			auto& slot = *it;
			if (controls.illumination) {
				TracyPlot("DX12.Illumination.PrimaryPreparing", int64_t(0));
				TracyPlot("DX12.Illumination.PrimaryInlineAllocation", int64_t(!matching(slot)));
			}
			if (!matching(slot)) {
				slot = CreateSlot(requested, pipeline.get(), width, height, ShadowVisibilityTarget(slotCount), TrackedSlotBytes(), controls.shareReceiver, controls.illumination, controls.materials);
			} else {
				if (slot->receiverRetryUses)
					--slot->receiverRetryUses;
				if (slot->receiverRequested != controls.shareReceiver || (controls.shareReceiver && !slot->receiverDepth && !slot->receiverRetryUses))
					ConfigureReceiver(*slot, requested, controls.shareReceiver, TrackedSlotBytes());
				if (controls.materials && !slot->materialHits && slot->receiverDepth && (!slot->materialRetryUses || !--slot->materialRetryUses))
					ConfigureMaterials(*slot, requested, TrackedSlotBytes());
			}
			if (!lightCount && controls.dominantLight == float4{} && !slot->receiverDepth && !controls.diagnosticOverlay)
				return ReportSkipped(Outcome::NoLights);
			slot->diagnosticStride = 0;
			slot->diagnosticPending = false;
			slot->diagnosticLight = controls.diagnosticLight;
			slot->diagnosticReference = controls.diagnosticLight < lightCount ? inventoryOwner->shadowLights[controls.diagnosticLight].referenceID : 0;
			slot->diagnosticGeometryMask = controls.diagnosticGeometryMask;
			if (controls.diagnosticOverlay) {
				try {
					if (!slot->diagnosticBuffer) {
						auto* device = requested.d3d12Device.get();
						const auto gpuDesc = CD3DX12_RESOURCE_DESC::Buffer(kShadowDiagnosticBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
						const auto cpuDesc = CD3DX12_RESOURCE_DESC::Buffer(kShadowDiagnosticBytes);
						const uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &gpuDesc).SizeInBytes;
						const uint64_t tracked = TrackedSlotBytes();
						const uint64_t allowance = VideoMemoryBudget::Query(device, tracked).effectiveBytes;
						if (!bytes || bytes == UINT64_MAX || bytes > allowance || tracked > allowance - bytes)
							throw std::runtime_error("Shadow diagnostic allocation deferred by DXGI budget");
						auto gpu = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, gpuDesc, D3D12_RESOURCE_STATE_COMMON,
							L"DX12NativeScene::ShadowDiagnostic");
						auto readback = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_READBACK, cpuDesc, D3D12_RESOURCE_STATE_COPY_DEST,
							L"DX12NativeScene::ShadowDiagnosticReadback");
						slot->diagnosticBuffer = std::move(gpu);
						slot->diagnosticReadback = std::move(readback);
						slot->allocationBytes += bytes;
						slot->diagnosticAllocationBytes = bytes;
					}
					slot->diagnosticStride = (std::max(width, height) + kShadowDiagnosticAxis - 1) / kShadowDiagnosticAxis;
				} catch (...) {
				}
			} else if (slot->diagnosticBuffer) {
				slot->allocationBytes -= slot->diagnosticAllocationBytes;
				slot->diagnosticAllocationBytes = 0;
				slot->diagnosticBuffer = nullptr;
				slot->diagnosticReadback = nullptr;
			}
			DX::ThrowIfFailed(slot->allocator->Reset());
			DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			slot->readyValue = UINT64_MAX;
			attempted = slot;
			slot->camera = worldCamera;
			slot->scene = scene;
			slot->sceneAddress = scene->acceleration->GetGPUVirtualAddress();
			slot->deformed = false;
			if (controls.illumination && scene->vegetation) {
				if (!slot->motionReady.fence12)
					slot->motionReady.Create(requested.d3d12Device.get(), requested.d3d11Device.get(), "RaytracedIllumination::MotionReady");
				const auto address = motion.Record(requested, scene, slot->commands.get(), slot->pose);
				if (address != slot->sceneAddress) {
					slot->deformed = true;
					slot->sceneAddress = address;
					DX::ThrowIfFailed(requested.d3d11Context->Signal(slot->motionReady.fence11.get(), slot->motionReady.Next()));
					requested.d3d11Context->Flush();
				}
			} else {
				slot->pose = {};
			}
			const uint32_t source = controls.diagnosticGeometryMask & 0xffu;
			slot->characters = (source == 0xff || source == 3u || (controls.diagnosticGeometryMask & 0x100u)) &&
			                           controls.characters && controls.characters->Submitted(frame, scene->scope) ?
			                       controls.characters :
			                       nullptr;
			slot->frame = frame;
			slot->width = width;
			slot->height = height;
			slot->visibilityLightCount = lightCount;
			slot->dominantVisibility = controls.illumination && controls.dominantLight != float4{};
			auto cluster = inputs ? std::exchange(inputs->earlyCluster, ClusterResource{}) : ClusterResource{};
			if (lightCount && !cluster.resource && inventoryOwner->shadowClusterMappingValid)
				cluster = NativeLLF::GetRenderer().GetCompletedClusterResource(*inventoryOwner);
			auto job = std::make_shared<Pending>();
			job->slot = slot;
			const auto visibilityValue = visibilityReady.Next();
			slot->lightVisibilityFence = visibilityReady.fence11;
			if (controls.illumination)
				slot->receiverFence = visibilityReady.fence12;
			if (controls.illumination && !cutoutCache)
				cutoutCache = std::make_shared<CutoutCache>();
			auto work = [job, requested, inventoryOwner, inputs, worldCamera, controls, guides, cluster = std::move(cluster),
							rootSignature = root, pipelineState = controls.softness > 0.0f && softPipeline ? softPipeline : pipeline,
							visibilityPipeline = visibilityPipeline, shadowFilter = shadowFilter, cutoutCache = cutoutCache,
							visibilityFence = visibilityReady.fence12, visibilityValue,
							width, height, lightCount, frame] {
				if (job->started.exchange(true, std::memory_order_acq_rel))
					return;
				struct Notify
				{
					Pending& job;
					~Notify()
					{
						job.done.store(true, std::memory_order_release);
						job.done.notify_all();
					}
				} notify{ *job };
				RecordShadowCommands(RecordingParams{ job, requested, inventoryOwner, inputs, worldCamera, controls, guides, cluster, rootSignature,
					pipelineState, visibilityPipeline, shadowFilter, cutoutCache, visibilityFence, visibilityValue, width, height, lightCount, frame });
			};
			pendingWork = work;
			pending = job;
			bool queued = false;
			try {
				if (const auto scheduler = DX12::GetTaskScheduler())
					queued = scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, work);
			} catch (...) {}
			// The first illumination consumer can claim unqueued work. Obsolete offers are withdrawn at frame boundaries.
			if (!queued && !controls.illumination)
				work();
			FinishPending(false);
		} catch (...) {
			ReportSkipped(Outcome::Failed);
			initializationFailed = !visibilityReady.fence12 && !Util::CaughtOutOfMemory();
			if (attempted) {
				{
					attempted->readyValue = 0;
					attempted->scene.reset();
					attempted->characters.reset();
					attempted->clusterOwner.reset();
					// The command list may still be open here, so reusing this slot would fail its Reset.
					{
						for (auto& entry : slots)
							if (entry == attempted)
								entry.reset();
					}
				}
			}
			if (!failureLogged) {
				failureLogged = true;
				try {
					logger::warn("[DX12NativeScene] Shadow dispatch failed: {}", Util::DescribeCurrentD3DException());
				} catch (...) {}
			}
		}
	}

}
