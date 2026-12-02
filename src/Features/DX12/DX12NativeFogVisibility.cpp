#include "DX12NativeFogVisibility.h"

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "DX12GpuRetirement.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeAcceleration.h"
#include "NativeLightPublication.h"
#include "../NativeLLF/NativeLLF.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <cmath>
#include <cstring>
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
			float4x4 projectionInverse, viewInverse;
			float4 eye, slices;
			uint32_t grid[3], distanceSlices;
			uint32_t cluster[3], hasCharacters;
			float nearPlane, farPlane;
			uint32_t lightCount, wordsPerFroxel;
		};
		static_assert(sizeof(Constants) <= D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		constexpr uint64_t kLightOffset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		constexpr uint64_t kUploadBytes = kLightOffset + uint64_t(kClusterLightLimit) * sizeof(PackedNativeLight);
	}

	struct FogVisibility::Slot
	{
		uint32_t height = 0, layers = 0;
		uint64_t allocationBytes = 0, produced = 0, read = 0;
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const void> clusterOwner;
		winrt::com_ptr<ID3D12Resource> clusters, upload;
		std::unique_ptr<WrappedResource> visibility;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
	};

	FogVisibility::~FogVisibility()
	{
		Reset();
	}

	void FogVisibility::Initialize(const GraphicsBackend& requested)
	{
		auto* device = requested.d3d12Device.get();
		const auto shader = Util::FileHelpers::ReadBoundedBinary(
			Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "TraceFogVisibility.dxil", VideoMemoryBudget::kMiB);
		const D3D12_DESCRIPTOR_RANGE ranges[]{
			{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0 },
			{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 }
		};
		D3D12_ROOT_PARAMETER params[5]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		for (uint32_t slot = 0; slot < 3; ++slot) {
			params[slot + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[slot + 1].Descriptor.ShaderRegister = slot;
		}
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[4].DescriptorTable = { UINT(std::size(ranges)), ranges };
		const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		newRoot->SetName(L"NativeLLF::FogVisibilityRoot");
		D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
		description.pRootSignature = newRoot.get();
		description.CS = { shader.data(), shader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(newPipeline.put())));
		newPipeline->SetName(L"NativeLLF::FogVisibilityPipeline");
		ready.Create(device, requested.d3d11Device.get(), "NativeLLF::FogVisibilityReady");
		consumed.Create(device, requested.d3d11Device.get(), "NativeLLF::FogVisibilityConsumed");
		backend = requested;
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
	}

	std::shared_ptr<FogVisibility::Slot> FogVisibility::Allocate(uint32_t height, uint32_t layers)
	{
		auto* device = backend.d3d12Device.get();
		const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kClusterTextureWidth, height, uint16_t(layers), 1, 1, 0,
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const auto allocation = device->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
		uint64_t tracked = 0;
		for (const auto& retained : slots)
			if (retained)
				tracked += retained->allocationBytes;
		const auto allowance = budget.Query(device, tracked).effectiveBytes;
		if (!allocation || allocation > allowance || tracked > allowance - allocation)
			return {};

		auto next = std::make_shared<Slot>();
		next->height = height;
		next->layers = layers;
		next->allocationBytes = allocation;
		const D3D11_TEXTURE2D_DESC desc{ kClusterTextureWidth, height, 1, layers, DXGI_FORMAT_R32_UINT,
			{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		next->visibility = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "NativeLLF::FogVisibility");
		const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
		const auto upload = CD3DX12_RESOURCE_DESC::Buffer(kUploadBytes);
		DX::ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &upload,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(next->upload.put())));
		next->upload->SetName(L"NativeLLF::FogVisibilityUpload");
		const D3D12_DESCRIPTOR_HEAP_DESC descriptors{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(next->descriptors.put())));
		next->descriptors->SetName(L"NativeLLF::FogVisibilityDescriptors");
		DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
		next->allocator->SetName(L"NativeLLF::FogVisibilityAllocator");
		DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
		next->commands->SetName(L"NativeLLF::FogVisibilityCommands");
		DX::ThrowIfFailed(next->commands->Close());
		return next;
	}

	ID3D11ShaderResourceView* FogVisibility::Begin(const GraphicsBackend& requested, const FogReceiverGrid& grid,
		const FogInputs& inputs, ID3D12Resource* clusters,
		const uint32_t* clusterSize, uint32_t inventoryCount, float nearPlane, float farPlane)
	{
		CS_GPU_PASS("NativeLLF::FogVisibility");
		End();
		if (!inputs.inventory || !inputs.scene || !inputs.scene->acceleration || !inputs.scene->producerFence ||
			(clusters && !inputs.clusterOwner) || (!clusters && clusterSize[0]) || inputs.inventory->sources.size() != inventoryCount || inputs.inventory->packedEmitters.size() != inventoryCount ||
			!grid.width || !grid.height || !grid.depth || grid.width > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
			grid.height > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION || grid.depth > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION)
			return nullptr;
		if (!inventoryCount || inventoryCount > kClusterLightLimit)
			return nullptr;
		const uint32_t wordsPerFroxel = (inventoryCount + 31) / 32;
		const uint64_t words = wordsPerFroxel * uint64_t(grid.width) * grid.height * grid.depth;
		const auto rows = (words + kClusterTextureWidth - 1) / kClusterTextureWidth;
		if (words > UINT32_MAX)
			return nullptr;
		const uint32_t height = uint32_t(std::min(rows, uint64_t(kFroxelTextureRows)));
		const uint32_t layers = std::max(2u, uint32_t((rows + kFroxelTextureRows - 1) / kFroxelTextureRows));
		if (layers > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)
			return nullptr;

		try {
			if (!pipeline)
				Initialize(requested);
			if (backend.d3d12Device.get() != requested.d3d12Device.get() ||
				backend.commandQueue.get() != requested.commandQueue.get() ||
				backend.d3d11Context.get() != requested.d3d11Context.get())
				return nullptr;

			const auto available = std::ranges::find_if(slots, [&](const auto& slot) {
				return !slot || (GpuFenceRetired(ready.fence12.get(), slot->produced) &&
									GpuFenceRetired(consumed.fence12.get(), slot->read));
			});
			if (available == slots.end() || GpuDeviceRemoved(backend.d3d12Device.get()))
				return nullptr;
			auto& slot = *available;
			if (!slot || slot->height < height || slot->layers < layers) {
				auto replacement = Allocate(height, layers);
				if (!replacement)
					return nullptr;
				slot = std::move(replacement);
			}

			slot->scene = inputs.scene;
			slot->characters = inputs.characters;
			slot->clusterOwner = inputs.clusterOwner;
			slot->clusters.copy_from(clusters);
			const bool hasCharacters = slot->characters && slot->characters->Submitted(inputs.receiverFrame, slot->scene->scope);
			if (!hasCharacters)
				slot->characters.reset();
			const Constants constants{ inputs.projectionInverse, inputs.viewInverse, inputs.eye, grid.slices,
				{ grid.width, grid.height, grid.depth }, grid.distanceSlices ? 1u : 0u,
				{ clusterSize[0], clusterSize[1], clusterSize[2] }, hasCharacters ? 1u : 0u,
				nearPlane, farPlane, inventoryCount, wordsPerFroxel };
			const D3D12_RANGE noRead{ 0, 0 };
			void* mapped = nullptr;
			DX::ThrowIfFailed(slot->upload->Map(0, &noRead, &mapped));
			std::memcpy(mapped, &constants, sizeof(constants));
			auto* records = static_cast<std::byte*>(mapped) + kLightOffset;
			for (uint32_t i = 0; i < inventoryCount; ++i) {
				const auto& packed = inputs.inventory->packedEmitters[i];
				std::memcpy(records + size_t(i) * sizeof(packed), packed.data(), sizeof(packed));
			}
			slot->upload->Unmap(0, nullptr);

			auto* device = backend.d3d12Device.get();
			auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC input{};
			input.Format = DXGI_FORMAT_R32_UINT;
			input.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			input.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			input.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(clusters, &input, cpu);
			cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			D3D12_UNORDERED_ACCESS_VIEW_DESC output{};
			output.Format = DXGI_FORMAT_R32_UINT;
			output.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			output.Texture2DArray.ArraySize = slot->layers;
			device->CreateUnorderedAccessView(slot->visibility->resource.get(), nullptr, &output, cpu);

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
			DX::ThrowIfFailed(backend.d3d11Context->Wait(ready.fence11.get(), value));
			active = slot.get();
			failureLogged = false;
			return active->visibility->srv;
		} catch (...) {
			if (!failureLogged)
				logger::warn("[NativeLLF] Fog visibility dispatch failed");
			failureLogged = true;
			return nullptr;
		}
	}

	void FogVisibility::End()
	{
		if (!active)
			return;
		auto* slot = std::exchange(active, nullptr);
		const auto value = consumed.Next();
		slot->read = SUCCEEDED(backend.d3d11Context->Signal(consumed.fence11.get(), value)) ?
		                 value :
		                 kUntrackedFenceValue;
	}

	void FogVisibility::RetireCompletedInputs()
	{
		for (auto& slot : slots) {
			if (!slot || !GpuFenceRetired(ready.fence12.get(), slot->produced))
				continue;
			slot->scene.reset();
			slot->characters.reset();
			slot->clusters = nullptr;
			slot->clusterOwner.reset();
		}
	}

	void FogVisibility::Reset()
	{
		End();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector dependencies{ FencePoint(ready.fence12.get(), slot->produced), FencePoint(consumed.fence12.get(), slot->read) };
			RetireAfterFences(std::tuple{ root, pipeline, std::move(slot) }, backend.d3d12Device, std::move(dependencies));
		}
		pipeline = nullptr;
		root = nullptr;
		ready.Reset();
		consumed.Reset();
		backend = {};
	}
}
