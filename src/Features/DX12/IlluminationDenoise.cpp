#include "IlluminationDenoise.h"

#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationSettings.h"
#include "NativeResourceUpload.h"
#include "VideoMemoryBudget.h"
#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"

#include <array>
#include <bit>
#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kInputViews = 4, kOutputViews = 6;
		struct Constants
		{
			UINT width, height, signals, history;
			float jitterX, jitterY;
			UINT quarter, checker;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);
		struct History
		{
			winrt::com_ptr<ID3D12Resource> guide;
			std::unique_ptr<WrappedResource> diffuse, specular;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;

			std::array<ID3D12Resource*, 3> Surfaces() const
			{
				return { guide.get(), diffuse ? diffuse->resource.get() : nullptr, specular ? specular->resource.get() : nullptr };
			}

			void Bind(ID3D12Device* device, const IlluminationFilterInputs& inputs, const History& previous)
			{
				constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, kInputViews + kOutputViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::DenoiseDescriptors");
				const auto step = device->GetDescriptorHandleIncrementSize(type);
				auto handle = heap->GetCPUDescriptorHandleForHeapStart();
				device->CreateShaderResourceView(inputs.receivers, nullptr, handle);
				D3D12_SHADER_RESOURCE_VIEW_DESC empty{};
				empty.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				empty.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				empty.Texture2D.MipLevels = 1;
				empty.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				for (auto* resource : previous.Surfaces()) {
					handle.ptr += step;
					device->CreateShaderResourceView(resource, resource ? nullptr : &empty, handle);
				}
				const auto uav = [&](ID3D12Resource* resource) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = empty.Format;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					handle.ptr += step;
					device->CreateUnorderedAccessView(resource, nullptr, resource ? nullptr : &view, handle);
				};
				for (auto* resource : { inputs.diffuse, inputs.specular, inputs.distances })
					uav(resource);
				for (auto* resource : Surfaces())
					uav(resource);
			}
		};
	}

	struct IlluminationDenoise::State : IlluminationFilter
	{
		std::array<History, 2> history;
		UINT width, height, signals, index = 0, lastFrame = 0, lastScope = 0, lastRegenerated = 0;
		float jitterX = 0, jitterY = 0;
		bool valid = false;

		State(const GraphicsBackend& backend, const IlluminationFilterInputs& inputs) :
			width(UINT(inputs.diffuse->GetDesc().Width)), height(inputs.diffuse->GetDesc().Height), signals(inputs.signals)
		{
			auto* device = backend.d3d12Device.get();
			const uint64_t bytes = sizeof(uint32_t) * 4 + std::popcount(signals) * sizeof(uint16_t) * 4;
			if (bytes * width * height * history.size() > VideoMemoryBudget::Query(device, 0).effectiveBytes)
				throw std::runtime_error("insufficient memory for illumination history");
			Load(device, kInputViews, kOutputViews, kWords, "IlluminationDenoise.dxil", L"RaytracedIllumination::Denoise");
			const auto guide = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32G32B32A32_UINT, width, height, 1, 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			for (auto& side : history) {
				side.guide = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, guide, D3D12_RESOURCE_STATE_COMMON,
					L"RaytracedIllumination::HistoryGuide");
				if (signals & kIlluminationRRGI)
					side.diffuse = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "RaytracedIllumination::DiffuseHistory");
				if (signals & kIlluminationRRSpecular)
					side.specular = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "RaytracedIllumination::ReflectionHistory");
			}
			history[0].Bind(device, inputs, history[1]);
			history[1].Bind(device, inputs, history[0]);
		}

		void Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs, uint32_t regenerated, IlluminationOutputs& outputs)
		{
			auto& previous = history[index];
			index ^= 1u;
			auto& next = history[index];
			const auto* graphics = globals::game::graphicsState;
			const float x = graphics->projectionPosScaleX * float(width) * 0.5f;
			const float y = -graphics->projectionPosScaleY * float(height) * 0.5f;
			const bool reuse = valid && !inputs.reset && lastFrame + 1 == inputs.frame && lastScope == inputs.scope && lastRegenerated == regenerated;
			const UINT channels = (signals & kIlluminationRRSpecular) |
			                      (inputs.settings->TraceGI() ? kIlluminationRRGI : 0u) |
			                      (inputs.settings->TraceAO() ? kIlluminationRRAO : 0u);
			const UINT quarter = inputs.scale == 1 ? inputs.quarter : 0u;
			const Constants params{ width, height, channels & ~regenerated, reuse ? 1u : 0u, jitterX - x, jitterY - y, quarter, inputs.checker };

			const auto sync = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			commands->ResourceBarrier(1, &sync);
			std::array<D3D12_RESOURCE_BARRIER, 6> barriers;
			UINT count = 0;
			const auto transition = [&](const History& side, D3D12_RESOURCE_STATES state) {
				for (auto* texture : side.Surfaces())
					if (texture)
						barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(texture, D3D12_RESOURCE_STATE_COMMON, state);
			};
			transition(previous, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			transition(next, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			commands->ResourceBarrier(count, barriers.data());
			ID3D12DescriptorHeap* heaps[]{ next.heap.get() };
			commands->SetDescriptorHeaps(1, heaps);
			commands->SetComputeRootSignature(root.get());
			commands->SetPipelineState(pipeline.get());
			commands->SetComputeRootDescriptorTable(0, next.heap->GetGPUDescriptorHandleForHeapStart());
			commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
			commands->Dispatch((width + kIlluminationGroup - 1) / kIlluminationGroup, (height + kIlluminationGroup - 1) / kIlluminationGroup, 1);
			for (UINT i = 0; i < count; ++i)
				std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
			commands->ResourceBarrier(count, barriers.data());

			valid = true;
			lastFrame = inputs.frame;
			lastScope = inputs.scope;
			lastRegenerated = regenerated;
			jitterX = x;
			jitterY = y;
			if (next.diffuse)
				outputs.diffuse = next.diffuse->srv;
			if (next.specular)
				outputs.specular = next.specular->srv;
		}
	};

	void IlluminationDenoise::Record(const GraphicsBackend& backend, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, uint32_t regenerated, IlluminationOutputs& outputs, std::shared_ptr<void>& retain)
	{
		if (!inputs.signals || failedMask == inputs.signals) {
			active.reset();
			failedMask = inputs.signals;
			return;
		}
		CS_GPU_PASS("RaytracedIllumination::Denoise");
		if (!active || active->signals != inputs.signals) {
			try {
				active = std::make_shared<State>(backend, inputs);
				failedMask = 0;
			} catch (const std::exception& error) {
				failedMask = inputs.signals;
				logger::warn("[Raytraced Illumination] Temporal filter unavailable: {}. Using spatial resolve.", error.what());
				return;
			}
		}
		retain = active;
		active->Dispatch(commands, inputs, regenerated, outputs);
	}
}
