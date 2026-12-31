#include "IlluminationDenoise.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationSettings.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <bit>
#include <directx/d3dx12.h>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kInputViews = 4, kOutputViews = 7;
		constexpr auto kRadianceFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr auto kSpatialFormat = DXGI_FORMAT_R11G11B10_FLOAT;
		struct FilterConstants
		{
			DX12::NativeFilterSettings settings;
			UINT padding[2]{};
		};
		static_assert(sizeof(FilterConstants) == 32);
		struct Constants
		{
			UINT width, height, signals, history;
			float jitterX, jitterY;
			UINT quarter, checker;
			FilterConstants gi, ao, reflection;
			UINT edgeGlow, frame, retained;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);
		static_assert(kWords == 35);
		struct History
		{
			winrt::com_ptr<ID3D12Resource> guide, spatialReflection;
			std::shared_ptr<WrappedResource> diffuse;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			D3D12_GPU_DESCRIPTOR_HANDLE withoutPreviousGI{};

			ID3D12Resource* Diffuse() const
			{
				return diffuse ? diffuse->resource.get() : nullptr;
			}

			void Bind(ID3D12Device* device, const IlluminationFilterInputs& inputs, const History& previous, ID3D12Resource* reflectionOutput)
			{
				constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				constexpr UINT kTableSize = kInputViews + kOutputViews;
				auto* prior = previous.Diffuse() != Diffuse() ? previous.Diffuse() : nullptr;
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, prior ? 2 * kTableSize : kTableSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::DenoiseDescriptors");
				const auto step = device->GetDescriptorHandleIncrementSize(type);
				auto handle = heap->GetCPUDescriptorHandleForHeapStart();
				D3D12_SHADER_RESOURCE_VIEW_DESC empty{};
				empty.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				empty.Texture2D.MipLevels = 1;
				empty.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				const auto srv = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
					empty.Format = format;
					device->CreateShaderResourceView(resource, resource ? nullptr : &empty, handle);
					handle.ptr += step;
				};
				const auto uav = [&](ID3D12Resource* resource, DXGI_FORMAT format = kRadianceFormat) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = format;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					device->CreateUnorderedAccessView(resource, nullptr, resource ? nullptr : &view, handle);
					handle.ptr += step;
				};
				const auto table = [&](ID3D12Resource* previousGI) {
					srv(inputs.receivers, kRadianceFormat);
					srv(previous.guide.get(), DXGI_FORMAT_R32G32B32A32_UINT);
					srv(previousGI, kRadianceFormat);
					srv(previous.spatialReflection.get(), kSpatialFormat);
					for (auto* resource : { inputs.diffuse, inputs.specular, inputs.distances })
						uav(resource);
					uav(guide.get(), DXGI_FORMAT_R32G32B32A32_UINT);
					uav(Diffuse());
					uav(spatialReflection.get(), kSpatialFormat);
					uav(reflectionOutput);
				};
				table(prior);
				withoutPreviousGI = heap->GetGPUDescriptorHandleForHeapStart();
				if (prior) {
					// AO can use the packed guide while the previous shared diffuse texture stays in COMMON.
					withoutPreviousGI.ptr += UINT64(kTableSize) * step;
					table(nullptr);
				}
			}
		};
	}

	Startup::Program Startup::BuildDenoise(ID3D12Device* device, bool)
	{
		IlluminationFilter result;
		result.Load(device, kInputViews, kOutputViews, kWords, Shaders::kDenoise, L"RaytracedIllumination::Denoise");
		return { std::move(result.root), std::move(result.pipeline) };
	}

	struct IlluminationDenoise::State : IlluminationFilter
	{
		std::array<History, 2> history;
		std::unique_ptr<WrappedResource> reflectionOutput;
		UINT width, height, signals, retained, index = 0, lastFrame = 0, lastScope = 0, lastFinished = 0;
		float jitterX = 0, jitterY = 0;
		bool valid = false;

		State(const GraphicsBackend& backend, const IlluminationFilterInputs& inputs, uint32_t keep) :
			width(UINT(inputs.receivers->GetDesc().Width)), height(inputs.receivers->GetDesc().Height), signals(inputs.signals), retained(keep)
		{
			auto* device = backend.d3d12Device.get();
			constexpr uint64_t kGuideBytes = 4 * sizeof(uint32_t), kOutputBytes = 4 * sizeof(uint16_t);
			const uint64_t historyBytes = (retained ? kGuideBytes : 0) + ((retained & kHitReflection) ? sizeof(uint32_t) : 0);
			const uint64_t outputBytes = kOutputBytes * (std::popcount(signals) + uint32_t((retained & kHitGI) != 0));
			if ((outputBytes + historyBytes * history.size()) * width * height > VideoMemoryBudget::Query(device, 0).effectiveBytes)
				DX::ThrowIfFailed(E_OUTOFMEMORY);
			auto program = Startup::AcquireOrBuild(device, Startup::Stage::Denoise, Startup::BuildDenoise);
			root = std::move(program.root);
			pipeline = std::move(program.pipeline);
			const auto guide = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32G32B32A32_UINT, width, height, 1, 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			const auto spatial = CD3DX12_RESOURCE_DESC::Tex2D(kSpatialFormat, width, height, 1, 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.Format = kRadianceFormat;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (signals & kHitReflection)
				reflectionOutput = std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, "RaytracedIllumination::ReflectionOutput");
			for (auto& side : history) {
				if (retained)
					side.guide = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, guide, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
						L"RaytracedIllumination::HistoryGuide");
				if (signals & kHitGI) {
					if (!(retained & kHitGI) && history.front().diffuse)
						side.diffuse = history.front().diffuse;
					else
						side.diffuse = std::make_shared<WrappedResource>(desc, backend.d3d11Device.get(), device, "RaytracedIllumination::DiffuseHistory");
				}
				if (retained & kHitReflection)
					side.spatialReflection = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, spatial, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
						L"RaytracedIllumination::SpatialReflection");
			}
			auto* published = reflectionOutput ? reflectionOutput->resource.get() : nullptr;
			history[0].Bind(device, inputs, history[1], published);
			history[1].Bind(device, inputs, history[0], published);
		}

		void Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs, uint32_t finished, IlluminationOutputs& outputs)
		{
			auto& previous = history[index];
			index ^= 1u;
			auto& next = history[index];
			const auto [projectionX, projectionY] = inputs.Jitter();
			const float x = projectionX * float(width) * 0.5f;
			const float y = -projectionY * float(height) * 0.5f;
			const bool contiguous = valid && lastFrame + 1 == inputs.frame && lastScope == inputs.scope;
			finished &= kHitGI | kHitAO;
			const UINT reset = inputs.resetSignals | (lastFinished ^ finished);
			const UINT channels = (signals & kHitReflection) |
			                      (inputs.settings->TraceGI() ? kHitGI : 0u) |
			                      (inputs.settings->TraceAO() ? kHitAO : 0u);
			const UINT native = channels & ~finished;
			const UINT reuse = contiguous ? native & retained & ~reset : 0u;
			const auto& settings = *inputs.settings;
			const auto fallback = [](DX12::NativeFilterSettings filter) {
				constexpr uint32_t kMaxPackedAge = 8;
				constexpr float kMinimumNormal = 0.9f;
				filter.historyFrames = std::min(filter.historyFrames, kMaxPackedAge);
				filter.normalAgreement = std::max(filter.normalAgreement, kMinimumNormal);
				return FilterConstants{ filter };
			};
			const Constants params{ width, height, native, reuse, jitterX - x, jitterY - y, inputs.quarter, inputs.checker,
				fallback(settings.giNative), fallback(settings.aoNative), fallback(settings.reflectionNative), UINT(settings.reflectionEdgeGlow), inputs.frame, retained };

			std::array<D3D12_RESOURCE_BARRIER, 6> barriers;
			UINT count = 0;
			const auto transition = [&](ID3D12Resource* texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
				if (texture)
					barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(texture, before, after);
			};
			const bool readGI = (params.history & kHitGI) != 0;
			if (readGI)
				transition(previous.Diffuse(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			transition(next.Diffuse(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			transition(next.guide.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			transition(next.spatialReflection.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			if (reflectionOutput)
				transition(reflectionOutput->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			const UINT transitions = count;
			if ((native & (kHitGI | kHitAO)) && finished)
				barriers[count++] = CD3DX12_RESOURCE_BARRIER::UAV(inputs.diffuse);
			commands->ResourceBarrier(count, barriers.data());
			ID3D12DescriptorHeap* heaps[]{ next.heap.get() };
			commands->SetDescriptorHeaps(1, heaps);
			commands->SetComputeRootSignature(root.get());
			commands->SetPipelineState(pipeline.get());
			commands->SetComputeRootDescriptorTable(0, readGI ? next.heap->GetGPUDescriptorHandleForHeapStart() : next.withoutPreviousGI);
			commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
			commands->Dispatch((width + kIlluminationGroup - 1) / kIlluminationGroup, (height + kIlluminationGroup - 1) / kIlluminationGroup, 1);
			for (UINT i = 0; i < transitions; ++i)
				std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
			commands->ResourceBarrier(transitions, barriers.data());

			valid = true;
			lastFrame = inputs.frame;
			lastScope = inputs.scope;
			lastFinished = finished;
			jitterX = x;
			jitterY = y;
			if (next.diffuse)
				outputs.diffuse = next.diffuse->srv;
			if (reflectionOutput)
				outputs.specular = reflectionOutput->srv;
		}
	};

	void IlluminationDenoise::Record(const GraphicsBackend& backend, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, uint32_t finished, IlluminationOutputs& outputs, std::shared_ptr<void>& retain)
	{
		if (!inputs.signals) {
			active.reset();
			retry = {};
			return;
		}
		if (!active && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Denoise))
			return;
		const auto& settings = *inputs.settings;
		auto retained = DX12::IlluminationPlan(settings).reconstruct & ~finished;
		const auto checkHistory = [&](const DX12::NativeFilterSettings& filter, UINT channel) {
			if (!filter.historyFrames || filter.historyWeight <= 0.f)
				retained &= ~channel;
		};
		checkHistory(settings.giNative, kHitGI);
		checkHistory(settings.aoNative, kHitAO);
		checkHistory(settings.reflectionNative, kHitReflection);
		constexpr uint32_t kRetentionShift = 16;
		static_assert(kHitSignals < (1u << kRetentionShift));
		const FilterRetry::Variant variant{ inputs.signals | (retained << kRetentionShift) };
		if (retry.Blocked(variant))
			return;
		CS_GPU_PASS("RaytracedIllumination::Denoise");
		if (!active || active->signals != inputs.signals || active->retained != retained) {
			try {
				active = std::make_shared<State>(backend, inputs, retained);
				retry = {};
			} catch (...) {
				active.reset();
				retry.Fail(variant, "Temporal filter unavailable. Using spatial resolve.");
				return;
			}
		}
		retain = active;
		active->Dispatch(commands, inputs, finished, outputs);
	}
}
