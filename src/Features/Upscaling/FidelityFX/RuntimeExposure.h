#pragma once

#include "../RuntimeUpscalerPolicy.h"
#include "Features/DX12/NativeResourceUpload.h"

#include <directx/d3dx12.h>
#include <winrt/base.h>

/** @brief Each in-flight FSR command context owns a single exposure texel and its clear descriptors. */
class RuntimeFsrExposure
{
public:
	/** @brief Update a retired context's exposure only when the multiplier changes. */
	ID3D12Resource* Prepare(ID3D12Device* device, ID3D12GraphicsCommandList* commands, float value)
	{
		const float exposure = RuntimeUpscalerPolicy::ManualExposure(value);
		if (!texture)
			Create(device);
		else if (exposure == previous)
			return texture.get();
		else {
			const auto write = CD3DX12_RESOURCE_BARRIER::Transition(texture.get(),
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			commands->ResourceBarrier(1, &write);
		}

		ID3D12DescriptorHeap* heaps[]{ gpuUav.get() };
		commands->SetDescriptorHeaps(1, heaps);
		const float clear[]{ exposure, exposure, exposure, exposure };
		commands->ClearUnorderedAccessViewFloat(gpuUav->GetGPUDescriptorHandleForHeapStart(),
			cpuUav->GetCPUDescriptorHandleForHeapStart(), texture.get(), clear, 0, nullptr);
		const auto read = CD3DX12_RESOURCE_BARRIER::Transition(texture.get(),
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		commands->ResourceBarrier(1, &read);
		previous = exposure;
		return texture.get();
	}

private:
	void Create(ID3D12Device* device)
	{
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		auto resource = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"FidelityFX::ManualExposure");
		constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		D3D12_DESCRIPTOR_HEAP_DESC heap{ type, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE };
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(cpuUav.put())));
		cpuUav->SetName(L"FidelityFX::ManualExposureCPU");
		heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(gpuUav.put())));
		gpuUav->SetName(L"FidelityFX::ManualExposureGPU");
		const auto cpu = cpuUav->GetCPUDescriptorHandleForHeapStart();
		device->CreateUnorderedAccessView(resource.get(), nullptr, nullptr, cpu);
		device->CopyDescriptorsSimple(1, gpuUav->GetCPUDescriptorHandleForHeapStart(), cpu, type);
		texture = std::move(resource);
	}

	winrt::com_ptr<ID3D12Resource> texture;
	winrt::com_ptr<ID3D12DescriptorHeap> cpuUav, gpuUav;
	float previous = 0.f;
};
