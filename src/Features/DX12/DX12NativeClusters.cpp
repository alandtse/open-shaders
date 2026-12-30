#include "DX12NativeClusters.h"
#include "NativeResourceUpload.h"

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "../NativeLLF/NativeLLF.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationBins.h"
#include "NativePipelineStartup.h"
#include "NativeShaders.h"
#include "NativeWorldClusterPolicy.h"
#include "SurfaceVisibilityDeadline.h"
#include "Utils/D3D.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace DX12Native
{
	namespace
	{
		struct Constants
		{
			float4 origin, extent;
			uint32_t size[3], lightCount;
			uint32_t firstCluster, clusterCount, preparedCount, useDirtyIndices, rebuildStatic, directBase, directStride, publishDirectLayout;
		};
		constexpr uint64_t kSphereOffset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		constexpr uint64_t kDirtyOffset = kSphereOffset + uint64_t(kClusterLightLimit) * sizeof(WorldClusters::Sphere);
		constexpr uint32_t kMaxClusterCount = WorldClusters::kMaxAxisCells * WorldClusters::kMaxAxisCells * WorldClusters::kMaxAxisCells;
		static_assert(offsetof(Constants, size) == 32);
		static_assert(offsetof(Constants, firstCluster) == 48);
		static_assert(offsetof(Constants, directBase) == 68);
		static_assert(kClusterLightLimit <= 65536u);
		static_assert(sizeof(Constants) <= kSphereOffset);
		static_assert(ClusteredLighting::kMaxLights == kClusterLightLimit);

	}

	Startup::Program Startup::BuildClusters(ID3D12Device* native, bool)
	{
		const auto shader = Shaders::kClusters.Read();
		const D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER params[5]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &range };
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 1;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[4].Descriptor.ShaderRegister = 1;
		const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		DX::ThrowIfFailed(native->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		newRoot->SetName(L"NativeLLF::WorldClusterRoot");
		D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
		description.pRootSignature = newRoot.get();
		description.CS = { shader.data(), shader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(native->CreateComputePipelineState(&description, IID_PPV_ARGS(newPipeline.put())));
		newPipeline->SetName(L"NativeLLF::WorldClusterPipeline");
		return { std::move(newRoot), std::move(newPipeline) };
	}

	struct NativeClusters::Slot
	{
		std::unique_ptr<WrappedResource> texture;
		winrt::com_ptr<ID3D12Resource> upload, staticMasks;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		WorldClusters::Grid grid;
		std::shared_ptr<const NativeLLF::ClusterMembership> membership;
		std::vector<uint32_t> dirtyCells;
		uint32_t clusterCapacity = 0, directBase = 0, directStride = 0, nextCluster = 0, workCount = 0;
		bool validMembership = false, incremental = false, rebuildStatic = true;
		uint64_t allocationBytes = 0, produced = 0;
		std::atomic<uint64_t> read{ 0 };
	};

	struct NativeClusters::RasterGrid
	{
		static constexpr uint32_t kBase = kClusterHeaderWords + IlluminationBins::kCells * kClusterStorageWords;
		static constexpr uint32_t kWidth = kClusterTextureWidth;
		static constexpr uint32_t kCapacity = kBase + IlluminationBins::kCells * (kClusterLightLimit / 2);
		static constexpr uint32_t kHeight = (kCapacity + kWidth - 1) / kWidth;

		IlluminationBins bins;
		std::vector<uint32_t> packed;
		RasterClusterMetadata metadata{};
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> view;

		void Update(const NativeLLF::Frame& inventory)
		{
			ZoneScopedN("DX12::Illumination::RasterBins");
			const auto sphere = [&](size_t i) {
				const auto& p = inventory.sources[i].light.position;
				return WorldClusters::Sphere{ { p.x, p.y, p.z }, inventory.raster[i].radius };
			};
			if (!bins.Build(inventory.sources.size(), sphere) && view)
				return;
			if (!view) {
				auto* device = globals::d3d::device;
				const D3D11_TEXTURE2D_DESC desc{ kWidth, kHeight, 1, 1, DXGI_FORMAT_R32_UINT,
					{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
				DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, texture.put()));
				Util::SetResourceName(texture.get(), "RaytracedIllumination::RasterBins");
				DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, view.put()));
				Util::SetResourceName(view.get(), "RaytracedIllumination::RasterBins SRV");
			}
			const auto& words = bins.words;
			uint32_t peak = 0;
			for (uint32_t i = 0; i < IlluminationBins::kCells; ++i)
				peak = std::max(peak, words[kBinHeader + i * kBinStride]);
			const auto stride = (peak + 1u) / 2u;
			const auto rows = (kBase + stride * IlluminationBins::kCells + kWidth - 1u) / kWidth;
			packed.assign(rows * kWidth, 0u);
			for (uint32_t axis = 0; axis < 3; ++axis) {
				metadata[axis] = packed[axis] = words[axis];
				metadata[4 + axis] = packed[3 + axis] = words[kBinHeader / 2 + axis];
				metadata[8 + axis] = packed[6 + axis] = kBinSide;
			}
			metadata[3] = kBase;
			metadata[7] = stride;
			for (uint32_t i = 0; i < IlluminationBins::kCells; ++i) {
				const auto source = kBinHeader + i * kBinStride;
				const auto offset = kClusterHeaderWords + i * kClusterStorageWords;
				packed[offset] = words[source];
				uint32_t ordinal = 0;
				for (auto active = words[source + 1]; active; active &= active - 1u) {
					const auto word = uint32_t(std::countr_zero(active));
					for (auto mask = words[source + 2 + word]; mask; mask &= mask - 1u) {
						const auto index = word * kBinWordBits + uint32_t(std::countr_zero(mask));
						packed[kBase + i * stride + ordinal / 2u] |= index << ((ordinal & 1u) * 16u);
						++ordinal;
					}
				}
			}
			const D3D11_BOX changed{ 0, 0, 0, kWidth, rows, 1 };
			globals::d3d::context->UpdateSubresource(texture.get(), 0, &changed, packed.data(), kWidth * sizeof(uint32_t), 0);
		}
	};

	struct NativeClusters::State : std::enable_shared_from_this<State>
	{
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		GraphicsBackend backend;
		SharedFence ready, consumed;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<Slot>, 3> slots;
		std::shared_ptr<Slot> building;
		bool illumination = false;
		struct Submission
		{
			std::shared_ptr<Slot> slot;
			uint64_t fence = 0;
			bool final = false;
		};
		std::atomic<std::shared_ptr<const Submission>> submitted{};
		std::atomic<std::shared_ptr<Slot>> completed{};
		std::atomic<std::shared_ptr<const NativeLLF::ClusterMembership>> requested{};
		std::atomic<bool> scheduled{ false }, inProgress{ false }, closing{ false };
		std::atomic<uint64_t> publications{}, busy{}, budgetDenied{}, invalidInputs{}, dispatchFailures{}, deviceRemovals{}, reusedFrames{}, unculledFrames{}, steps{};
		std::atomic<uint64_t> dirtyClusters{}, fullClusters{}, staticMaskRebuilds{};
		std::atomic<uint64_t> unculledNoPublication{}, unculledIncompatible{};
		bool failureLogged = false;
		bool yielded = false;

		~State()
		{
			for (auto& slot : slots) {
				if (!slot)
					continue;
				std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced), FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)) };
				RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
			}
		}

		void Initialize()
		{
			std::string reason;
			const auto nativeBackend = GraphicsBackend::Create(device.get(), context.get(), reason);
			if (!nativeBackend)
				throw std::runtime_error(reason);
			auto* native = nativeBackend->d3d12Device.get();
			auto program = Startup::AcquireOrBuild(native, Startup::Stage::Clusters, Startup::BuildClusters);
			ready.Create(native, nativeBackend->d3d11Device.get(), "NativeLLF::WorldClustersReady");
			consumed.Create(native, nativeBackend->d3d11Device.get(), "NativeLLF::WorldClustersConsumed");
			backend = *nativeBackend;
			backend.commandQueue->SetName(L"NativeLLF::WorldClusterQueue");
			root = std::move(program.root);
			pipeline = std::move(program.pipeline);
		}

		std::shared_ptr<Slot> Allocate(uint32_t capacity, uint32_t directStride)
		{
			const uint64_t directBase = kClusterHeaderWords + uint64_t(capacity) * kClusterStorageWords;
			const uint64_t words = directBase + uint64_t(capacity) * directStride;
			const uint64_t height64 = (words + kClusterTextureWidth - 1) / kClusterTextureWidth;
			if (!capacity || capacity > kMaxClusterCount || !directStride || height64 > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || words >= (uint64_t(1) << 30))
				return {};
			const auto height = uint32_t(height64);
			auto* native = backend.d3d12Device.get();
			const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kClusterTextureWidth, height,
				1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto staticDesc = CD3DX12_RESOURCE_DESC::Buffer(uint64_t(capacity) * (kClusterLightLimit / 32u) * sizeof(uint32_t),
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto textureBytes = native->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
			const auto maskBytes = native->GetResourceAllocationInfo(0, 1, &staticDesc).SizeInBytes;
			if (!textureBytes || !maskBytes || textureBytes > UINT64_MAX - maskBytes)
				return {};
			const auto allocation = textureBytes + maskBytes;
			uint64_t tracked = 0;
			for (const auto& retained : slots)
				if (retained)
					tracked += retained->allocationBytes;
			const auto budget = VideoMemoryBudget::Query(native, tracked).effectiveBytes;
			if (!allocation || allocation > budget || tracked > budget - allocation) {
				budgetDenied.fetch_add(1, std::memory_order_relaxed);
				return {};
			}
			auto next = std::make_shared<Slot>();
			next->clusterCapacity = capacity;
			next->directBase = uint32_t(directBase);
			next->directStride = directStride;
			next->allocationBytes = allocation;
			const D3D11_TEXTURE2D_DESC desc{ kClusterTextureWidth, height, 1, 1, DXGI_FORMAT_R32_UINT,
				{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			next->texture = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), native, "NativeLLF::WorldClusterWords");
			const auto upload = CD3DX12_RESOURCE_DESC::Buffer(kDirtyOffset + uint64_t(kMaxClusterCount) * sizeof(uint32_t));
			next->staticMasks = Util::CreateNativeResource(native, D3D12_HEAP_TYPE_DEFAULT, staticDesc,
				D3D12_RESOURCE_STATE_COMMON, L"NativeLLF::ResidentStaticClusterMasks");
			next->upload = Util::CreateNativeResource(native, D3D12_HEAP_TYPE_UPLOAD, upload,
				D3D12_RESOURCE_STATE_GENERIC_READ, L"NativeLLF::WorldClusterUpload");
			const D3D12_DESCRIPTOR_HEAP_DESC descriptors{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			DX::ThrowIfFailed(native->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(next->descriptors.put())));
			next->descriptors->SetName(L"NativeLLF::WorldClusterDescriptors");
			D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			native->CreateUnorderedAccessView(next->texture->resource.get(), nullptr, &view, next->descriptors->GetCPUDescriptorHandleForHeapStart());
			DX::ThrowIfFailed(native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
			next->allocator->SetName(L"NativeLLF::WorldClusterAllocator");
			DX::ThrowIfFailed(native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
			next->commands->SetName(L"NativeLLF::WorldClusterCommands");
			DX::ThrowIfFailed(next->commands->Close());
			return next;
		}

		bool Begin(std::shared_ptr<const NativeLLF::ClusterMembership> membership)
		{
			if (!membership || membership->envelopes.empty() || membership->envelopes.size() > kClusterLightLimit) {
				invalidInputs.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			const auto& envelopes = membership->envelopes;
			const auto sameWorld = [&](const std::shared_ptr<Slot>& slot) {
				return slot && slot->validMembership && slot->membership &&
				       slot->membership->scope == membership->scope && slot->membership->sceneIdentity == membership->sceneIdentity;
			};
			const auto latest = completed.load(std::memory_order_acquire);
			auto grid = WorldClusters::MakeGrid(envelopes);
			if (!grid) {
				invalidInputs.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (sameWorld(latest) && WorldClusters::KeepsGrid(latest->grid, *grid, envelopes))
				grid = latest->grid;
			const uint32_t directStride = ((uint32_t(envelopes.size()) + 31u) / 32u) * 16u;
			const auto fits = [&](const auto& slot) {
				return slot && slot->clusterCapacity >= grid->Count() && slot->directStride >= directStride;
			};
			const auto free = [&](const auto& slot) {
				return !slot || (slot.use_count() == 1 && GpuFenceRetired(ready.fence12.get(), slot->produced) &&
									GpuFenceRetired(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)));
			};
			auto available = std::ranges::find_if(slots, [&](const auto& slot) {
				return fits(slot) && free(slot) && sameWorld(slot) && WorldClusters::SameGrid(slot->grid, *grid);
			});
			if (available == slots.end())
				available = std::ranges::find_if(slots, [&](const auto& slot) { return free(slot) && fits(slot); });
			if (available == slots.end())
				available = std::ranges::find_if(slots, free);
			if (available == slots.end()) {
				busy.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (!fits(*available)) {
				auto replacement = Allocate(grid->Count(), directStride);
				if (!replacement)
					return false;
				*available = std::move(replacement);
			}
			building = *available;
			auto& slot = *building;
			slot.incremental = sameWorld(building) && WorldClusters::SameGrid(slot.grid, *grid);
			slot.dirtyCells.clear();
			slot.rebuildStatic = true;
			if (slot.incremental) {
				auto dirty = WorldClusters::FindDirtyMembership(*grid, slot.membership->envelopes,
					slot.membership->preparedCount, envelopes, membership->preparedCount);
				slot.dirtyCells = std::move(dirty.cells);
				slot.rebuildStatic = dirty.rebuildStatic;
			}
			slot.validMembership = false;
			slot.grid = *grid;
			slot.membership = std::move(membership);
			slot.nextCluster = 0;
			slot.workCount = slot.incremental ? uint32_t(slot.dirtyCells.size()) : grid->Count();
			(slot.incremental ? dirtyClusters : fullClusters).fetch_add(slot.workCount, std::memory_order_relaxed);
			if (slot.rebuildStatic)
				staticMaskRebuilds.fetch_add(slot.workCount, std::memory_order_relaxed);
			inProgress.store(true, std::memory_order_release);
			return true;
		}

		std::shared_ptr<const Submission> RunStep(const std::shared_ptr<const NativeLLF::ClusterMembership>& membership)
		{
			ZoneScopedN("NativeLLF::WorldClusters::Prepare");
			if (closing.load(std::memory_order_acquire))
				return {};
			try {
				if (!pipeline)
					Initialize();
				if (GpuDeviceRemoved(backend.d3d12Device.get())) {
					deviceRemovals.fetch_add(1, std::memory_order_relaxed);
					return {};
				}
				// Finish an immutable same-world build despite small inventory changes.
				if (building && building->membership != membership &&
					(!illumination || !membership || building->membership->scope != membership->scope ||
						building->membership->sceneIdentity != membership->sceneIdentity)) {
					building.reset();
					inProgress.store(false, std::memory_order_release);
				}
				if (!building && !Begin(membership))
					return {};

				auto& slot = *building;
				const auto& grid = slot.grid;
				if (!slot.workCount) {
					auto submission = std::make_shared<const Submission>(Submission{ building, slot.produced, true });
					building.reset();
					inProgress.store(false, std::memory_order_release);
					submitted.store(submission, std::memory_order_release);
					return submission;
				}
				const auto lightCount = uint32_t(slot.membership->envelopes.size());
				const auto tests = slot.rebuildStatic ? lightCount : lightCount - slot.membership->preparedCount;
				const uint32_t count = WorldClusters::StepSize(slot.workCount - slot.nextCluster, tests);
				const Constants constants{
					{ grid.origin[0], grid.origin[1], grid.origin[2], 0 },
					{ grid.extent[0], grid.extent[1], grid.extent[2], 0 },
					{ grid.size[0], grid.size[1], grid.size[2] }, lightCount, slot.nextCluster, count,
					slot.membership->preparedCount, slot.incremental ? 1u : 0u, slot.rebuildStatic ? 1u : 0u,
					slot.directBase, slot.directStride, illumination ? 1u : 0u
				};
				{
					Util::NativeUploadMapping mapping(slot.upload.get());
					mapping.Write(0, &constants, sizeof(constants));
					if (!slot.nextCluster) {
						mapping.Write(kSphereOffset, slot.membership->envelopes.data(), slot.membership->envelopes.size() * sizeof(WorldClusters::Sphere));
						if (slot.incremental)
							mapping.Write(kDirtyOffset, slot.dirtyCells.data(), slot.dirtyCells.size() * sizeof(uint32_t));
					}
				}

				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.commands->Reset(slot.allocator.get(), pipeline.get()));
				auto* commands = slot.commands.get();
				const D3D12_RESOURCE_BARRIER output[]{
					CD3DX12_RESOURCE_BARRIER::Transition(slot.texture->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
					CD3DX12_RESOURCE_BARRIER::Transition(slot.staticMasks.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				};
				commands->ResourceBarrier(UINT(std::size(output)), output);
				ID3D12DescriptorHeap* heaps[]{ slot.descriptors.get() };
				commands->SetDescriptorHeaps(1, heaps);
				commands->SetComputeRootSignature(root.get());
				const auto upload = slot.upload->GetGPUVirtualAddress();
				commands->SetComputeRootConstantBufferView(0, upload);
				commands->SetComputeRootShaderResourceView(1, upload + kSphereOffset);
				commands->SetComputeRootDescriptorTable(2, slot.descriptors->GetGPUDescriptorHandleForHeapStart());
				commands->SetComputeRootShaderResourceView(3, upload + kDirtyOffset);
				commands->SetComputeRootUnorderedAccessView(4, slot.staticMasks->GetGPUVirtualAddress());
				commands->Dispatch((count + kClusterThreads - 1) / kClusterThreads, 1, 1);
				const D3D12_RESOURCE_BARRIER end[]{
					CD3DX12_RESOURCE_BARRIER::Transition(slot.texture->resource.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot.staticMasks.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
				};
				commands->ResourceBarrier(UINT(std::size(end)), end);
				DX::ThrowIfFailed(commands->Close());

				const auto value = ready.Next();
				const auto submission = std::make_shared<const Submission>(Submission{ building, value, slot.nextCluster + count == slot.workCount });
				ID3D12CommandList* lists[]{ commands };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				slot.produced = kUntrackedFenceValue;
				DX::ThrowIfFailed(backend.commandQueue->Signal(ready.fence12.get(), value));
				slot.produced = value;
				slot.nextCluster += count;
				yielded = false;
				steps.fetch_add(1, std::memory_order_relaxed);
				if (submission->final) {
					building.reset();
					inProgress.store(false, std::memory_order_release);
				}
				failureLogged = false;
				submitted.store(submission, std::memory_order_release);
				return submission;
			} catch (...) {
				if (!failureLogged)
					logger::warn("[NativeLLF] World cluster preparation failed");
				failureLogged = true;
				dispatchFailures.fetch_add(1, std::memory_order_relaxed);
				if (building) {
					for (auto& slot : slots) {
						if (slot != building)
							continue;
						std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced), FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)) };
						RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
						break;
					}
				}
				building.reset();
				inProgress.store(false, std::memory_order_release);
			}
			return {};
		}

		void Advance(std::shared_ptr<const Submission> submission = {})
		{
			if (!submission)
				submission = submitted.load(std::memory_order_acquire);
			if (!submission || !ready.fence12 ||
				!FenceValueCompleted(true, ready.fence12->GetCompletedValue(), submission->fence))
				return;
			if (!submitted.compare_exchange_strong(submission, nullptr, std::memory_order_acq_rel))
				return;
			if (!closing.load(std::memory_order_acquire) && submission->final) {
				submission->slot->validMembership = true;
				completed.store(submission->slot, std::memory_order_release);
				publications.fetch_add(1, std::memory_order_relaxed);
				scheduler->RecordPublication(DX12::TaskLane::Clusters);
			}
			scheduled.store(false, std::memory_order_release);
			Kick();
		}

		/** @brief Waits once per step, because on a busy GPU the next frame's trace is already pending when this one ends. */
		bool YieldToSurface()
		{
			const auto pending = yielded ? nullptr : PendingSurfaceVisibilityDeadline();
			if (!pending)
				return false;
			yielded = true;
			try {
				const auto self = shared_from_this();
				if (NotifyOnFence(*pending, [self] {
						self->scheduled.store(false, std::memory_order_release);
						self->Kick();
					}))
					return true;
			} catch (...) {}
			return false;
		}

		void Kick()
		{
			if (closing.load(std::memory_order_acquire) || scheduled.exchange(true, std::memory_order_acq_rel))
				return;
			const auto wanted = requested.load(std::memory_order_acquire);
			const auto published = completed.load(std::memory_order_acquire);
			if (!wanted || (published && published->membership == wanted && !inProgress.load(std::memory_order_acquire))) {
				scheduled.store(false, std::memory_order_release);
				if (requested.load(std::memory_order_acquire) != wanted)
					Kick();
				return;
			}
			if (YieldToSurface())
				return;
			const auto self = shared_from_this();
			try {
				if (scheduler->TrySubmit(DX12::TaskLane::Clusters, [self] {
						if (self->closing.load(std::memory_order_acquire)) {
							self->scheduler->RecordCancellation(DX12::TaskLane::Clusters);
							self->scheduled.store(false, std::memory_order_release);
							return;
						}
						if (self->YieldToSurface())
							return;
						const auto desired = self->requested.load(std::memory_order_acquire);
						std::shared_ptr<const Submission> submission;
						try {
							if (desired)
								submission = self->RunStep(desired);
						} catch (...) {
							self->dispatchFailures.fetch_add(1, std::memory_order_relaxed);
						}
						if (!submission) {
							self->scheduled.store(false, std::memory_order_release);
							return;
						}
						// Retain the generation until completion; Request can advance it if fence registration fails.
						try {
							NotifyOnFence(FencePoint(self->ready.fence12.get(), submission->fence), [self, submission] { self->Advance(submission); });
						} catch (...) {}
					}))
					return;
			} catch (...) {}
			scheduled.store(false, std::memory_order_release);
		}
	};

	NativeClusters::~NativeClusters()
	{
		Reset();
	}

	bool NativeClusters::Compatible(const Slot& slot, const NativeLLF::Frame& inventory)
	{
		return inventory.clusterMembership && slot.membership == inventory.clusterMembership;
	}

	void NativeClusters::Request(std::shared_ptr<const NativeLLF::Frame> inventory)
	{
		const auto membership = inventory ? inventory->clusterMembership : nullptr;
		auto worker = state.load(std::memory_order_acquire);
		if (!worker) {
			if (!membership)
				return;
			const auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler || !globals::d3d::device || !globals::d3d::context)
				return;
			worker = std::make_shared<State>();
			worker->illumination = globals::features::dx12Control.ExecutesRaytracedIllumination();
			worker->scheduler = scheduler;
			worker->device.copy_from(globals::d3d::device);
			worker->context.copy_from(globals::d3d::context);
			state.store(worker, std::memory_order_release);
		}
		worker->requested.store(membership, std::memory_order_release);
		worker->Advance();
		worker->Kick();
	}

	void NativeClusters::RetireCurrent(const std::shared_ptr<State>& worker)
	{
		currentFrame = UINT32_MAX;
		if (!current || !worker)
			return;
		ID3D11ShaderResourceView* empty = nullptr;
		worker->backend.d3d11Context->PSSetShaderResources(36, 1, &empty);
		worker->backend.d3d11Context->CSSetShaderResources(36, 1, &empty);
		const auto value = worker->consumed.Next();
		current->read.store(SUCCEEDED(worker->backend.d3d11Context->Signal(worker->consumed.fence11.get(), value)) ?
								value :
								kUntrackedFenceValue,
			std::memory_order_release);
		current.reset();
	}

	bool NativeClusters::FindPatch(const Slot& slot, const NativeLLF::Frame& inventory, ClusterResource& result)
	{
		const auto& old = slot.membership;
		if (!old || !inventory.shadowEmitters.empty() ||
			old->scope != inventory.scope || old->sceneIdentity != inventory.sceneIdentity ||
			inventory.sources.size() != inventory.raster.size() || inventory.sources.size() > kClusterLightLimit)
			return false;
		// The old grid stores indices only. Keep an index iff its envelope still
		// covers today's lamp at that index. Removed indices fail the shader's bounds check.
		for (uint32_t i = 0; i < inventory.sources.size(); ++i) {
			const auto& p = inventory.sources[i].light.position;
			const WorldClusters::Sphere lamp{ { p.x, p.y, p.z }, inventory.raster[i].radius };
			if (i < old->envelopes.size() && WorldClusters::Contains(old->envelopes[i], lamp))
				continue;
			if (result.extraCount == result.extra.size())
				return false;
			result.extra[result.extraCount++] = i;
		}
		return true;
	}

	bool NativeClusters::Acquire(uint32_t frame, const NativeLLF::Frame& inventory, uint32_t* size)
	{
		std::fill_n(size, 3, 0u);
		const auto worker = state.load(std::memory_order_acquire);
		const auto published = worker ? worker->completed.load(std::memory_order_acquire) : nullptr;
		auto candidate = published && Compatible(*published, inventory) ? published :
		                 current && Compatible(*current, inventory)     ? current :
		                                                                 nullptr;
		const bool illumination = globals::features::dx12Control.ExecutesRaytracedIllumination();
		currentMetadata = {};
		if (!candidate && illumination && published && worker->illumination && published->membership &&
			!inventory.sources.empty() && inventory.sources.size() >= published->membership->envelopes.size()) {
			ClusterResource patch;
			if (FindPatch(*published, inventory, patch)) {
				const auto bits = uint32_t(std::bit_width(uint32_t(inventory.sources.size() - 1)));
				if (!patch.extraCount || published->grid.Count() < (1u << (kRasterPatchAddressBits - bits))) {
					candidate = published;
					if (patch.extraCount) {
						currentMetadata[11] = (bits << kRasterPatchMaskBits) | patch.extraCount;
						for (uint32_t i = 0; i < patch.extraCount; ++i)
							currentMetadata[12 + i / 2u] |= patch.extra[i] << ((i & 1u) * 16u);
					}
				}
			}
		}
		if (candidate != current)
			RetireCurrent(worker);
		currentFrame = UINT32_MAX;
		if (!candidate && illumination && inventory.raster.size() > kClusterDirectIndices &&
			inventory.sources.size() == inventory.raster.size() && inventory.sources.size() <= kClusterLightLimit) {
			try {
				if (!rasterGrid)
					rasterGrid = std::make_shared<RasterGrid>();
				rasterGrid->Update(inventory);
				currentMetadata = rasterGrid->metadata;
				currentFrame = frame;
				std::fill_n(size, 3, kBinSide);
				TracyPlot("NativeLLF.unculledCandidates", int64_t(0));
				TracyPlot("NativeLLF.directIndexBytes", int64_t(rasterGrid->packed.size() * sizeof(uint32_t)));
				TracyPlot("DX12.Illumination.RasterClusterMode", int64_t(kCoarseClusters));
				return true;
			} catch (...) {
				rasterGrid.reset();
			}
		}
		if (illumination) {
			TracyPlot("DX12.Illumination.RasterClusterMode", int64_t(currentMetadata[11] ? kPatchedClusters : uint32_t(bool(candidate))));
		}
		TracyPlot("NativeLLF.unculledCandidates", int64_t(candidate ? 0 : inventory.raster.size()));
		if (!candidate) {
			TracyPlot("NativeLLF.directIndexBytes", int64_t(0));
			if (worker) {
				worker->unculledFrames.fetch_add(1, std::memory_order_relaxed);
				(published ? worker->unculledIncompatible : worker->unculledNoPublication).fetch_add(1, std::memory_order_relaxed);
			}
			return false;
		}
		current = candidate;
		currentFrame = frame;
		for (uint32_t axis = 0; axis < 3; ++axis) {
			currentMetadata[axis] = std::bit_cast<uint32_t>(current->grid.origin[axis]);
			currentMetadata[4 + axis] = std::bit_cast<uint32_t>(1.0f / current->grid.extent[axis]);
			currentMetadata[8 + axis] = current->grid.size[axis];
		}
		currentMetadata[3] = current->directBase;
		currentMetadata[7] = current->directStride;
		std::copy(current->grid.size.begin(), current->grid.size.end(), size);
		worker->reusedFrames.fetch_add(1, std::memory_order_relaxed);
		TracyPlot("NativeLLF.directIndexBytes", int64_t(uint64_t(current->clusterCapacity) * current->directStride * sizeof(uint32_t)));
		return true;
	}

	ID3D11ShaderResourceView* NativeClusters::Get(uint32_t frame) const
	{
		if (currentFrame != frame)
			return nullptr;
		if (current)
			return current->texture->srv;
		return rasterGrid ? rasterGrid->view.get() : nullptr;
	}

	RasterClusterMetadata NativeClusters::GetConsumerMetadata(uint32_t frame) const
	{
		return frame == currentFrame ? currentMetadata : RasterClusterMetadata{};
	}

	ClusterResource NativeClusters::GetCompletedResource(const NativeLLF::Frame& inventory) const
	{
		const auto worker = state.load(std::memory_order_acquire);
		const auto published = worker ? worker->completed.load(std::memory_order_acquire) : nullptr;
		if (!published)
			return {};
		ClusterResource result{ published->texture->resource.get(), published, published->grid.size };
		if (Compatible(*published, inventory))
			return result;
		if (!worker->illumination || !FindPatch(*published, inventory, result))
			return {};
		return result;
	}

	void NativeClusters::Reset()
	{
		const auto worker = state.exchange(nullptr, std::memory_order_acq_rel);
		if (worker)
			worker->closing.store(true, std::memory_order_release);
		RetireCurrent(worker);
		rasterGrid.reset();
	}

	json NativeClusters::GetStatus() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker)
			return json::object();
		return { { "publications", worker->publications.load(std::memory_order_relaxed) },
			{ "steps", worker->steps.load(std::memory_order_relaxed) },
			{ "localizedClusters", worker->dirtyClusters.load(std::memory_order_relaxed) },
			{ "fullBuildClusters", worker->fullClusters.load(std::memory_order_relaxed) },
			{ "staticMaskRebuilds", worker->staticMaskRebuilds.load(std::memory_order_relaxed) },
			{ "busySlots", worker->busy.load(std::memory_order_relaxed) },
			{ "budgetDenied", worker->budgetDenied.load(std::memory_order_relaxed) },
			{ "invalidInputs", worker->invalidInputs.load(std::memory_order_relaxed) },
			{ "dispatchFailures", worker->dispatchFailures.load(std::memory_order_relaxed) },
			{ "deviceRemovals", worker->deviceRemovals.load(std::memory_order_relaxed) },
			{ "reusedFrames", worker->reusedFrames.load(std::memory_order_relaxed) },
			{ "unculledFrames", worker->unculledFrames.load(std::memory_order_relaxed) },
			{ "unculledNoPublication", worker->unculledNoPublication.load(std::memory_order_relaxed) },
			{ "unculledIncompatible", worker->unculledIncompatible.load(std::memory_order_relaxed) },
			{ "workerBusy", worker->scheduled.load(std::memory_order_relaxed) },
			{ "inProgress", worker->inProgress.load(std::memory_order_relaxed) } };
	}
}
