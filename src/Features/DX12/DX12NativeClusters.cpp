#include "DX12NativeClusters.h"

#include "../../../package/Shaders/Common/NativeClusterLayout.hlsli"
#include "DX12GpuRetirement.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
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
			DirectX::SimpleMath::Matrix projectionInverse;
			DirectX::SimpleMath::Matrix view;
			uint32_t size[3];
			uint32_t lightCount;
			float nearPlane;
			float farPlane;
		};

		constexpr uint64_t kSphereOffset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		static_assert(offsetof(Constants, size) == 128);
		static_assert(offsetof(Constants, nearPlane) == 144);
		static_assert(sizeof(Constants) <= kSphereOffset);
		static_assert(ClusteredLighting::kMaxLights == 1024);
	}

	struct NativeClusters::Slot
	{
		std::unique_ptr<WrappedResource> texture;
		winrt::com_ptr<ID3D12Resource> upload;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		uint32_t height = 0;
		uint32_t frame = 0;
		uint64_t allocationBytes = 0;
		uint64_t produced = 0;
		uint64_t read = 0;
	};

	NativeClusters::~NativeClusters()
	{
		Reset();
	}

	void NativeClusters::Initialize(const GraphicsBackend& requested)
	{
		auto* device = requested.d3d12Device.get();
		const auto shader = Util::FileHelpers::ReadBoundedBinary(
			Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "BuildLightClusters.dxil", VideoMemoryBudget::kMiB);
		const D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
		D3D12_ROOT_PARAMETER params[3]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = { 1, &range };
		const D3D12_ROOT_SIGNATURE_DESC signature{ UINT(std::size(params)), params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		newRoot->SetName(L"NativeLLF::ClusterRoot");
		D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
		description.pRootSignature = newRoot.get();
		description.CS = { shader.data(), shader.size() };
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(newPipeline.put())));
		newPipeline->SetName(L"NativeLLF::ClusterPipeline");

		ready.Create(device, requested.d3d11Device.get(), "NativeLLF::ClustersReady");
		consumed.Create(device, requested.d3d11Device.get(), "NativeLLF::ClustersConsumed");
		backend = requested;
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
	}

	void NativeClusters::RetireCurrent()
	{
		if (!current)
			return;
		auto* previous = std::exchange(current, nullptr);
		ID3D11ShaderResourceView* empty = nullptr;
		backend.d3d11Context->PSSetShaderResources(36, 1, &empty);
		const auto value = consumed.Next();
		previous->read = SUCCEEDED(backend.d3d11Context->Signal(consumed.fence11.get(), value)) ?
		                     value :
		                     kUntrackedFenceValue;
	}

	void NativeClusters::Reset()
	{
		RetireCurrent();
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
		failureLogged = false;
	}

	ID3D11ShaderResourceView* NativeClusters::Get(uint32_t frame) const
	{
		return current && current->frame == frame ? current->texture->srv : nullptr;
	}

	ID3D12Resource* NativeClusters::GetResource(uint32_t frame) const
	{
		return current && current->frame == frame ? current->texture->resource.get() : nullptr;
	}

	json NativeClusters::GetStatus() const
	{
		return { { "publications", publications.load(std::memory_order_relaxed) },
			{ "busySlots", busy.load(std::memory_order_relaxed) },
			{ "budgetDenied", budgetDenied.load(std::memory_order_relaxed) },
			{ "invalidInputs", invalidInputs.load(std::memory_order_relaxed) },
			{ "dispatchFailures", dispatchFailures.load(std::memory_order_relaxed) },
			{ "deviceRemovals", deviceRemovals.load(std::memory_order_relaxed) } };
	}

	bool NativeClusters::Publish(const GraphicsBackend& requested, uint32_t frame,
		std::span<const ClusteredLighting::LightData> lights, const uint32_t (&size)[3], float nearPlane, float farPlane)
	{
		CS_GPU_PASS("NativeLLF::ClusterCull");
		if (Get(frame))
			return true;
		RetireCurrent();
		const uint64_t clusterCount = uint64_t(size[0]) * size[1] * size[2];
		const uint64_t wordCount = clusterCount * kClusterStorageWords;
		const uint64_t height = (wordCount + kClusterTextureWidth - 1) / kClusterTextureWidth;
		if (!clusterCount || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || lights.size() > ClusteredLighting::kMaxLights ||
			!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0.0f || nearPlane >= farPlane) {
			invalidInputs.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		try {
			if (!pipeline)
				Initialize(requested);
			if (backend.d3d12Device.get() != requested.d3d12Device.get() ||
				backend.commandQueue.get() != requested.commandQueue.get() ||
				backend.d3d11Context.get() != requested.d3d11Context.get())
				throw std::runtime_error("Cluster backend changed");

			const auto available = std::ranges::find_if(slots, [&](const auto& slot) {
				return !slot || (GpuFenceRetired(ready.fence12.get(), slot->produced) &&
									GpuFenceRetired(consumed.fence12.get(), slot->read));
			});
			if (GpuDeviceRemoved(backend.d3d12Device.get())) {
				deviceRemovals.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (available == slots.end()) {
				busy.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			auto* device = backend.d3d12Device.get();
			auto& slot = *available;
			if (!slot || slot->height < height) {
				const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, kClusterTextureWidth, uint32_t(height),
					1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto allocation = device->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes;
				uint64_t tracked = 0;
				for (const auto& retained : slots)
					if (retained)
						tracked += retained->allocationBytes;
				const auto budget = VideoMemoryBudget{}.Query(device, tracked).effectiveBytes;
				if (!allocation || allocation > budget || tracked > budget - allocation) {
					budgetDenied.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				auto next = std::make_shared<Slot>();
				next->height = uint32_t(height);
				next->allocationBytes = allocation;
				const D3D11_TEXTURE2D_DESC desc{ kClusterTextureWidth, next->height, 1, 1,
					DXGI_FORMAT_R32_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT,
					D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
				next->texture = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "NativeLLF::ClusterWords");
				const auto uploadHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
				const auto uploadDesc = CD3DX12_RESOURCE_DESC::Buffer(kSphereOffset + ClusteredLighting::kMaxLights * sizeof(float4));
				DX::ThrowIfFailed(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(next->upload.put())));
				next->upload->SetName(L"NativeLLF::ClusterUpload");
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(next->descriptors.put())));
				next->descriptors->SetName(L"NativeLLF::ClusterDescriptors");
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.Format = DXGI_FORMAT_R32_UINT;
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				device->CreateUnorderedAccessView(next->texture->resource.get(), nullptr, &view, next->descriptors->GetCPUDescriptorHandleForHeapStart());
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(next->allocator.put())));
				next->allocator->SetName(L"NativeLLF::ClusterAllocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next->allocator.get(), pipeline.get(), IID_PPV_ARGS(next->commands.put())));
				next->commands->SetName(L"NativeLLF::ClusterCommands");
				DX::ThrowIfFailed(next->commands->Close());
				slot = std::move(next);
			}

			const auto& camera = globals::game::frameBufferCached.nonVR;
			const Constants constants{ camera.CameraProjInverse, camera.CameraView, { size[0], size[1], size[2] },
				uint32_t(lights.size()), nearPlane, farPlane };
			const D3D12_RANGE noRead{ 0, 0 };
			void* mapped = nullptr;
			DX::ThrowIfFailed(slot->upload->Map(0, &noRead, &mapped));
			std::memcpy(mapped, &constants, sizeof(constants));
			auto* spheres = reinterpret_cast<float4*>(static_cast<std::byte*>(mapped) + kSphereOffset);
			for (size_t i = 0; i < lights.size(); ++i) {
				const auto& position = lights[i].positionWS[0].data;
				spheres[i] = { position.x, position.y, position.z, lights[i].radius };
			}
			slot->upload->Unmap(0, nullptr);
			DX::ThrowIfFailed(slot->allocator->Reset());
			DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			auto* commands = slot->commands.get();
			auto output = CD3DX12_RESOURCE_BARRIER::Transition(slot->texture->resource.get(),
				D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			commands->ResourceBarrier(1, &output);
			ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
			commands->SetDescriptorHeaps(1, heaps);
			commands->SetComputeRootSignature(root.get());
			const auto upload = slot->upload->GetGPUVirtualAddress();
			commands->SetComputeRootConstantBufferView(0, upload);
			commands->SetComputeRootShaderResourceView(1, upload + kSphereOffset);
			commands->SetComputeRootDescriptorTable(2, slot->descriptors->GetGPUDescriptorHandleForHeapStart());
			commands->Dispatch(uint32_t((clusterCount + kClusterThreads - 1) / kClusterThreads), 1, 1);
			const auto publish = CD3DX12_RESOURCE_BARRIER::Transition(slot->texture->resource.get(),
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			commands->ResourceBarrier(1, &publish);
			DX::ThrowIfFailed(commands->Close());

			const auto value = ready.Next();
			ID3D12CommandList* lists[]{ commands };
			backend.commandQueue->ExecuteCommandLists(1, lists);
			slot->produced = kUntrackedFenceValue;
			DX::ThrowIfFailed(backend.commandQueue->Signal(ready.fence12.get(), value));
			slot->produced = value;
			DX::ThrowIfFailed(backend.d3d11Context->Wait(ready.fence11.get(), value));
			slot->frame = frame;
			current = slot.get();
			publications.fetch_add(1, std::memory_order_relaxed);
			failureLogged = false;
			return true;
		} catch (const winrt::hresult_error& error) {
			if (!failureLogged)
				logger::warn("[NativeLLF] Cluster dispatch failed (0x{:08X}): {}", static_cast<uint32_t>(error.code()), winrt::to_string(error.message()));
			failureLogged = true;
		} catch (const std::exception& error) {
			if (!failureLogged)
				logger::warn("[NativeLLF] Cluster dispatch failed: {}", error.what());
			failureLogged = true;
		} catch (...) {
			if (!failureLogged)
				logger::warn("[NativeLLF] Cluster dispatch failed");
			failureLogged = true;
		}
		dispatchFailures.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
}
