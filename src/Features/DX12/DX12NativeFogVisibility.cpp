#include "DX12NativeFogVisibility.h"

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "../../../package/Shaders/Common/NativeFogPublication.hlsli"
#include "DX12TaskScheduler.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeAcceleration.h"
#include "NativeLightPublication.h"
#include "../NativeLLF/NativeLLF.h"
#include "Globals.h"
#include "Utils/TracyZones.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstddef>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace DX12Native
{
	namespace
	{
		struct Constants
		{
			float4x4 projectionInverse, viewInverse, viewProjection, view;
			float4 eye, slices;
			uint32_t grid[3], distanceSlices;
			uint32_t cluster[3], hasCharacters;
			uint32_t lightCount, wordsPerFroxel;
		};
		static_assert(offsetof(Constants, lightCount) == 320 && offsetof(Constants, wordsPerFroxel) == 324);
		constexpr uint64_t kConstantAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		constexpr uint64_t kLightOffset = (sizeof(Constants) + kConstantAlignment - 1) & ~(kConstantAlignment - 1);
		static_assert(kFogEmitterCapacity == kClusterLightLimit);
		constexpr uint64_t kUploadBytes = kLightOffset + uint64_t(kClusterLightLimit) * sizeof(PackedNativeLight);

		bool HasCharacters(const FogInputs& inputs)
		{
			return inputs.scene && inputs.characters &&
				inputs.receiverFrame - inputs.characters->frame <= kMaxFogPublicationAge &&
				inputs.characters->Submitted(inputs.characters->frame, inputs.scene->scope);
		}

		FogPublicationStamp PublicationStamp(const FogInputs& inputs, bool hasCharacters)
		{
			return { .contextEpoch = inputs.inventory->contextEpoch,
				.sceneIdentity = inputs.inventory->sceneIdentity,
				.scope = inputs.scene->scope,
				.cell = inputs.inventory->cell,
				.receiverFrame = inputs.receiverFrame,
				.characterFrame = hasCharacters ? inputs.characters->frame : UINT32_MAX,
				.hasCharacters = hasCharacters };
		}

		bool SameCamera(const FogInputs& a, const FogInputs& b)
		{
			return std::memcmp(&a.eye, &b.eye, sizeof(a.eye)) == 0 &&
				std::memcmp(&a.projectionInverse, &b.projectionInverse, sizeof(a.projectionInverse)) == 0 &&
				std::memcmp(&a.viewInverse, &b.viewInverse, sizeof(a.viewInverse)) == 0 &&
				std::memcmp(&a.viewProjection, &b.viewProjection, sizeof(a.viewProjection)) == 0 &&
				std::memcmp(&a.view, &b.view, sizeof(a.view)) == 0;
		}
	}

	struct FogVisibility::Slot
	{
		uint32_t height = 0, layers = 0;
		uint64_t allocationBytes = 0, produced = 0, serial = 0;
		std::atomic<uint64_t> read{ 0 };
		FogPublicationStamp stamp;
		FogReceiverGrid grid{};
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const void> clusterOwner;
		winrt::com_ptr<ID3D12Resource> clusters, upload;
		std::unique_ptr<WrappedResource> visibility;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
	};

	struct FogVisibility::State : std::enable_shared_from_this<State>
	{
		struct Input
		{
			FogReceiverGrid grid;
			FogInputs inputs;
			winrt::com_ptr<ID3D12Resource> clusters;
			std::array<uint32_t, 3> clusterSize{};
			uint64_t serial = 0;
		};
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		GraphicsBackend backend;
		SharedFence ready, consumed;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<Slot>, 3> slots;
		std::atomic<std::shared_ptr<const Input>> requested{};
		std::atomic<std::shared_ptr<Slot>> submitted{}, completed{};
		std::atomic<bool> scheduled{ false }, closing{ false };
		std::atomic<uint64_t> publications{}, busy{}, misses{}, acquisitions{}, failures{};
		uint64_t nextSerial = 0; // Render-owned input mailbox.
		VideoMemoryBudget budget;
		bool failureLogged = false;

		~State()
		{
			for (auto& slot : slots) {
				if (!slot)
					continue;
				std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced),
					FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)) };
				RetireAfterFences(std::tuple{ backend.commandQueue, root, pipeline, std::move(slot) },
					backend.d3d12Device, std::move(dependencies));
			}
		}

		void Initialize(const GraphicsBackend& nativeBackend)
		{
			auto* nativeDevice = nativeBackend.d3d12Device.get();
			const auto shader = Util::FileHelpers::ReadBoundedBinary(
				Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "TraceFogVisibility.dxil", VideoMemoryBudget::kMiB);
			const D3D12_DESCRIPTOR_RANGE ranges[]{
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 }
			};
			D3D12_ROOT_PARAMETER params[9]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			for (uint32_t slot = 0; slot < 3; ++slot) {
				params[slot + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[slot + 1].Descriptor.ShaderRegister = slot;
			}
			params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[4].DescriptorTable = { UINT(std::size(ranges)), ranges };
			params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[5].Descriptor.ShaderRegister = 6;
			params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[6].Descriptor.ShaderRegister = 7;
			for (uint32_t i = 7; i < 9; ++i) {
				params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				params[i].Descriptor.ShaderRegister = i + 1;
			}
			const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			winrt::com_ptr<ID3DBlob> serialized, errors;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
			winrt::com_ptr<ID3D12RootSignature> newRoot;
			DX::ThrowIfFailed(nativeDevice->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
			newRoot->SetName(L"NativeLLF::FogVisibilityRoot");
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = newRoot.get();
			description.CS = { shader.data(), shader.size() };
			winrt::com_ptr<ID3D12PipelineState> newPipeline;
			DX::ThrowIfFailed(nativeDevice->CreateComputePipelineState(&description, IID_PPV_ARGS(newPipeline.put())));
			newPipeline->SetName(L"NativeLLF::FogVisibilityPipeline");
			ready.Create(nativeDevice, nativeBackend.d3d11Device.get(), "NativeLLF::FogVisibilityReady");
			consumed.Create(nativeDevice, nativeBackend.d3d11Device.get(), "NativeLLF::FogVisibilityConsumed");
			backend = nativeBackend;
			backend.commandQueue->SetName(L"NativeLLF::FogVisibilityQueue");
			root = std::move(newRoot);
			pipeline = std::move(newPipeline);
		}

		std::shared_ptr<Slot> Allocate(uint32_t height, uint32_t layers)
		{
			auto* nativeDevice = backend.d3d12Device.get();
			const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kClusterTextureWidth, height, uint16_t(layers), 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto allocation = nativeDevice->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
			uint64_t tracked = 0;
			for (const auto& retained : slots)
				if (retained)
					tracked += retained->allocationBytes;
			const auto allowance = budget.Query(nativeDevice, tracked).effectiveBytes;
			if (!allocation || allocation > allowance || tracked > allowance - allocation)
				return {};

			auto next = std::make_shared<Slot>();
			next->height = height;
			next->layers = layers;
			next->allocationBytes = allocation;
			const D3D11_TEXTURE2D_DESC desc{ kClusterTextureWidth, height, 1, layers, DXGI_FORMAT_R32_UINT,
				{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			next->visibility = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), nativeDevice, "NativeLLF::FogVisibility");
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
			const auto upload = CD3DX12_RESOURCE_DESC::Buffer(kUploadBytes);
			DX::ThrowIfFailed(nativeDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &upload,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(next->upload.put())));
			next->upload->SetName(L"NativeLLF::FogVisibilityUpload");
			const D3D12_DESCRIPTOR_HEAP_DESC descriptors{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
			DX::ThrowIfFailed(nativeDevice->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(next->descriptors.put())));
			next->descriptors->SetName(L"NativeLLF::FogVisibilityDescriptors");
			DX::ThrowIfFailed(nativeDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
			next->allocator->SetName(L"NativeLLF::FogVisibilityAllocator");
			DX::ThrowIfFailed(nativeDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
			next->commands->SetName(L"NativeLLF::FogVisibilityCommands");
			DX::ThrowIfFailed(next->commands->Close());
			return next;
		}

		std::shared_ptr<Slot> Produce(const Input& request)
		{
			ZoneScopedN("NativeLLF::FogVisibility::Produce");
			const auto& grid = request.grid;
			const auto& inputs = request.inputs;
			auto* clusters = request.clusters.get();
			const auto* clusterSize = request.clusterSize.data();
			const auto inventoryCount = inputs.inventory ? uint32_t(inputs.inventory->sources.size()) : 0u;
			if (closing.load(std::memory_order_acquire))
				return {};
			if (!inputs.inventory || !inputs.scene || !inputs.scene->acceleration || !inputs.scene->producerFence ||
				(clusters && !inputs.clusterOwner) || (!clusters && clusterSize[0]) || inputs.inventory->sources.size() != inventoryCount || inputs.inventory->packedEmitters.size() != inventoryCount ||
				!grid.width || !grid.height || !grid.depth || grid.width > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
				grid.height > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION || grid.depth > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION)
				return {};
			if (!inventoryCount || inventoryCount > kClusterLightLimit)
				return {};
			const uint32_t wordsPerFroxel = (inventoryCount + 31) / 32;
			const uint64_t words = kFogMetadataWords + wordsPerFroxel * uint64_t(grid.width) * grid.height * grid.depth;
			const auto rows = (words + kClusterTextureWidth - 1) / kClusterTextureWidth;
			if (words > UINT32_MAX)
				return {};
			const uint32_t height = uint32_t(std::min(rows, uint64_t(kFroxelTextureRows)));
			const uint32_t layers = std::max(2u, uint32_t((rows + kFroxelTextureRows - 1) / kFroxelTextureRows));
			if (layers > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)
				return {};

			std::shared_ptr<Slot> attempted;
			try {
				if (!pipeline) {
					std::string reason;
					const auto requestedBackend = GraphicsBackend::Create(device.get(), context.get(), reason);
					if (!requestedBackend)
						throw std::runtime_error(reason);
					Initialize(*requestedBackend);
				}

				const auto available = std::ranges::find_if(slots, [&](const auto& slot) {
					return !slot || (slot.use_count() == 1 && GpuFenceRetired(ready.fence12.get(), slot->produced) &&
										GpuFenceRetired(consumed.fence12.get(), slot->read.load(std::memory_order_acquire)));
				});
				if (available == slots.end() || GpuDeviceRemoved(backend.d3d12Device.get())) {
					busy.fetch_add(1, std::memory_order_relaxed);
					return {};
				}
				auto& slot = *available;
				if (!slot || slot->height < height || slot->layers < layers) {
					auto replacement = Allocate(height, layers);
					if (!replacement)
						return {};
					slot = std::move(replacement);
				}

				attempted = slot;
				slot->scene = inputs.scene;
				const bool hasCharacters = HasCharacters(inputs);
				slot->characters = hasCharacters ? inputs.characters : nullptr;
				slot->clusterOwner = inputs.clusterOwner;
				slot->clusters.copy_from(clusters);
				slot->grid = grid;
				slot->serial = request.serial;
				slot->stamp = PublicationStamp(inputs, hasCharacters);
				const Constants constants{ inputs.projectionInverse, inputs.viewInverse, inputs.viewProjection, inputs.view, inputs.eye, grid.slices,
					{ grid.width, grid.height, grid.depth }, grid.distanceSlices ? 1u : 0u,
					{ clusterSize[0], clusterSize[1], clusterSize[2] }, hasCharacters ? 1u : 0u,
					inventoryCount, wordsPerFroxel };
				const D3D12_RANGE noRead{ 0, 0 };
				void* mapped = nullptr;
				DX::ThrowIfFailed(slot->upload->Map(0, &noRead, &mapped));
				std::memcpy(mapped, &constants, sizeof(constants));
				auto* records = static_cast<std::byte*>(mapped) + kLightOffset;
				std::memcpy(records, inputs.inventory->packedEmitters.data(), size_t(inventoryCount) * sizeof(PackedNativeLight));
				slot->upload->Unmap(0, nullptr);

				auto* nativeDevice = backend.d3d12Device.get();
				auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
				D3D12_SHADER_RESOURCE_VIEW_DESC input{};
				input.Format = DXGI_FORMAT_R32_UINT;
				input.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				input.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				input.Texture2D.MipLevels = 1;
				nativeDevice->CreateShaderResourceView(clusters, &input, cpu);
				cpu.ptr += nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				D3D12_UNORDERED_ACCESS_VIEW_DESC output{};
				output.Format = DXGI_FORMAT_R32_UINT;
				output.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				output.Texture2DArray.ArraySize = slot->layers;
				nativeDevice->CreateUnorderedAccessView(slot->visibility->resource.get(), nullptr, &output, cpu);

				DX::ThrowIfFailed(slot->allocator->Reset());
				DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
				auto* commands = slot->commands.get();
				auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(slot->visibility->resource.get(),
					D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				commands->ResourceBarrier(1, &barrier);
				ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
				commands->SetDescriptorHeaps(1, heaps);
				commands->SetComputeRootSignature(root.get());
				commands->SetComputeRootConstantBufferView(0, slot->upload->GetGPUVirtualAddress());
				commands->SetComputeRootShaderResourceView(1, slot->scene->acceleration->GetGPUVirtualAddress());
				commands->SetComputeRootShaderResourceView(2, (hasCharacters ? slot->characters->acceleration : slot->scene->acceleration)->GetGPUVirtualAddress());
				commands->SetComputeRootShaderResourceView(3, slot->upload->GetGPUVirtualAddress() + kLightOffset);
				commands->SetComputeRootDescriptorTable(4, slot->descriptors->GetGPUDescriptorHandleForHeapStart());
				auto* alpha = slot->characters ? slot->characters->AlphaCoverage(2u) : nullptr;
				commands->SetComputeRootShaderResourceView(5, alpha ? alpha->GetGPUVirtualAddress() : slot->upload->GetGPUVirtualAddress());
				commands->SetComputeRootShaderResourceView(6, slot->scene->alphaCoverage ? slot->scene->alphaCoverage->GetGPUVirtualAddress() : slot->upload->GetGPUVirtualAddress());
				for (uint32_t group = 0; group < 2; ++group) {
					auto* coverage = slot->characters ? slot->characters->AlphaCoverage(group) : nullptr;
					commands->SetComputeRootShaderResourceView(7 + group, coverage ? coverage->GetGPUVirtualAddress() : slot->upload->GetGPUVirtualAddress());
				}
				commands->Dispatch((grid.width + 7) / 8, (grid.height + 7) / 8, (grid.depth + 3) / 4);
				const auto publish = CD3DX12_RESOURCE_BARRIER::Transition(slot->visibility->resource.get(),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				commands->ResourceBarrier(1, &publish);
				DX::ThrowIfFailed(commands->Close());

				const auto value = ready.Next();
				// These are native producer dependencies, not a dependency on raster depth or surface visibility.
				DX::ThrowIfFailed(backend.commandQueue->Wait(slot->scene->producerFence.get(), slot->scene->producerValue));
				if (hasCharacters)
					DX::ThrowIfFailed(backend.commandQueue->Wait(slot->characters->readyFence.get(), slot->characters->readyValue));
				ID3D12CommandList* lists[]{ commands };
				backend.commandQueue->ExecuteCommandLists(1, lists);
				slot->produced = kUntrackedFenceValue;
				DX::ThrowIfFailed(backend.commandQueue->Signal(ready.fence12.get(), value));
				slot->produced = value;
				failureLogged = false;
				submitted.store(slot, std::memory_order_release);
				return slot;
			} catch (...) {
				if (!failureLogged)
					logger::warn("[NativeLLF] Fog visibility dispatch failed");
				failureLogged = true;
				failures.fetch_add(1, std::memory_order_relaxed);
				// A failed recording cannot be reset as though it completed. A submitted but untracked slot remains quarantined in the state.
				if (attempted && attempted->produced != kUntrackedFenceValue &&
					GpuFenceRetired(ready.fence12.get(), attempted->produced))
					for (auto& slot : slots)
						if (slot == attempted) {
							slot.reset();
							break;
						}
				return {};
			}
		}


		void Advance(std::shared_ptr<Slot> slot = {})
		{
			if (!slot)
				slot = submitted.load(std::memory_order_acquire);
			if (!slot || !ready.fence12 ||
				!FenceValueCompleted(true, ready.fence12->GetCompletedValue(), slot->produced))
				return;
			if (!submitted.compare_exchange_strong(slot, nullptr, std::memory_order_acq_rel))
				return;
			// The GPU no longer reads its acceleration or cluster inputs. Publication retains only the texture and immutable metadata.
			slot->scene.reset();
			slot->characters.reset();
			slot->clusterOwner.reset();
			slot->clusters = nullptr;
			if (!closing.load(std::memory_order_acquire)) {
				completed.store(slot, std::memory_order_release);
				publications.fetch_add(1, std::memory_order_relaxed);
				scheduler->RecordPublication(DX12::TaskLane::FogVisibility);
			}
			scheduled.store(false, std::memory_order_release);
			Kick();
		}

		void Kick()
		{
			if (closing.load(std::memory_order_acquire) || scheduled.exchange(true, std::memory_order_acq_rel))
				return;
			const auto desired = requested.load(std::memory_order_acquire);
			const auto published = completed.load(std::memory_order_acquire);
			if (!desired || (published && published->serial == desired->serial)) {
				scheduled.store(false, std::memory_order_release);
				if (requested.load(std::memory_order_acquire) != desired)
					Kick();
				return;
			}
			const auto self = shared_from_this();
			try {
				if (scheduler->TrySubmit(DX12::TaskLane::FogVisibility, [self] {
					if (self->closing.load(std::memory_order_acquire)) {
						self->scheduler->RecordCancellation(DX12::TaskLane::FogVisibility);
						self->scheduled.store(false, std::memory_order_release);
						return;
					}
					const auto request = self->requested.load(std::memory_order_acquire);
					std::shared_ptr<Slot> slot;
					try {
						if (request)
							slot = self->Produce(*request);
					} catch (...) {
						self->failures.fetch_add(1, std::memory_order_relaxed);
					}
					if (!slot) {
						self->scheduled.store(false, std::memory_order_release);
						return;
					}
					try {
						NotifyOnFence(FencePoint(self->ready.fence12.get(), slot->produced),
							[self, slot] { self->Advance(slot); });
					} catch (...) {}
				}))
					return;
			} catch (...) {}
			scheduled.store(false, std::memory_order_release);
		}
	};

	FogVisibility::~FogVisibility()
	{
		Reset();
	}

	void FogVisibility::Request(ID3D11Device* device, ID3D11DeviceContext* context, const FogReceiverGrid& grid,
		const FogInputs& inputs, ID3D12Resource* clusters, const uint32_t* clusterSize)
	{
		if (!device || !context || !inputs.inventory || !inputs.scene || !clusterSize)
			return;
		try {
			auto worker = state.load(std::memory_order_acquire);
			if (!worker) {
				const auto scheduler = DX12::GetTaskScheduler();
				if (!scheduler)
					return;
				worker = std::make_shared<State>();
				worker->scheduler = scheduler;
				worker->device.copy_from(device);
				worker->context.copy_from(context);
				state.store(worker, std::memory_order_release);
			}
			const auto previous = worker->requested.load(std::memory_order_acquire);
			if (!previous || previous->inputs.receiverFrame != inputs.receiverFrame ||
				previous->inputs.inventory != inputs.inventory || previous->inputs.scene != inputs.scene ||
				previous->inputs.characters != inputs.characters || previous->clusters.get() != clusters ||
				!SameReceiverGrid(previous->grid, grid) || !SameCamera(previous->inputs, inputs) ||
				!std::equal(previous->clusterSize.begin(), previous->clusterSize.end(), clusterSize)) {
				auto request = std::make_shared<State::Input>();
				request->grid = grid;
				request->inputs = inputs;
				request->clusters.copy_from(clusters);
				std::copy_n(clusterSize, 3, request->clusterSize.begin());
				request->serial = ++worker->nextSerial;
				worker->requested.store(std::move(request), std::memory_order_release);
			}
			worker->Advance();
			worker->Kick();
		} catch (...) {
			if (const auto worker = state.load(std::memory_order_acquire))
				worker->failures.fetch_add(1, std::memory_order_relaxed);
		}
	}

	ID3D11ShaderResourceView* FogVisibility::Acquire(const FogReceiverGrid& grid, const FogInputs& inputs)
	{
		ZoneScopedN("NativeLLF::FogVisibility::Acquire");
		End();
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker || !inputs.scene || !inputs.inventory)
			return nullptr;
		const auto slot = worker->completed.load(std::memory_order_acquire);
		const bool hasCharacters = HasCharacters(inputs);
		// Reproject camera-space fog visibility; reject scene/receiver or caster staleness and check emitter generations on GPU.
		if (!slot || !SameReceiverGrid(slot->grid, grid) ||
			!FogPublicationAccepted(slot->stamp, PublicationStamp(inputs, hasCharacters))) {
			worker->misses.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		activeState = worker;
		active = slot;
		worker->acquisitions.fetch_add(1, std::memory_order_relaxed);
		return slot->visibility->srv;
	}

	void FogVisibility::End()
	{
		if (!active)
			return;
		const auto worker = std::move(activeState);
		auto slot = std::move(active);
		const auto value = worker->consumed.Next();
		slot->read.store(SUCCEEDED(worker->backend.d3d11Context->Signal(worker->consumed.fence11.get(), value)) ?
			value : kUntrackedFenceValue, std::memory_order_release);
	}

	void FogVisibility::Reset()
	{
		End();
		const auto worker = state.exchange(nullptr, std::memory_order_acq_rel);
		if (worker) {
			worker->closing.store(true, std::memory_order_release);
			worker->requested.store(nullptr, std::memory_order_release);
		}
	}

	json FogVisibility::GetStatus() const
	{
		const auto worker = state.load(std::memory_order_acquire);
		if (!worker)
			return json::object();
		return { { "publications", worker->publications.load(std::memory_order_relaxed) },
			{ "acquisitions", worker->acquisitions.load(std::memory_order_relaxed) },
			{ "compatibilityMisses", worker->misses.load(std::memory_order_relaxed) },
			{ "busySlots", worker->busy.load(std::memory_order_relaxed) },
			{ "dispatchFailures", worker->failures.load(std::memory_order_relaxed) },
			{ "scheduled", worker->scheduled.load(std::memory_order_relaxed) } };
	}
}
