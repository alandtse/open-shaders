#include "IlluminationShadowFilter.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "DX12NativeShadowTrace.h"
#include "IlluminationAtlas.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "Utils/TracyZones.h"

#include <array>
#include <directx/d3dx12.h>

namespace DX12Native
{
	namespace
	{
		struct ShadowConstants
		{
			Matrix inverseViewProjection, previousViewProjection;
			float4 eye, previousAdjust;
			float3 previousEye;
			UINT frame;
			UINT width, height, scale, layer;
			UINT phase, checker, reuse, previous;
			DX12::NativeFilterSettings filter;
			UINT padding[2]{};
		};
		constexpr UINT kShadowWords = sizeof(ShadowConstants) / sizeof(uint32_t);
		static_assert(kShadowWords == 60);
		constexpr UINT kHistoryCount = 2;
		constexpr UINT kShadowUavs = 1 + kHistoryCount;
		enum ShadowPhase : UINT
		{
			NativeFilter,
			PublishNative,
			PublishRaw
		};
	}

	struct IlluminationShadowFilter::State
	{
		std::array<winrt::com_ptr<ID3D12Resource>, kHistoryCount> history;
		Matrix previousViewProjection{};
		float4 previousAdjust{};
		float3 previousEye{};
		DX12::IlluminationSampling trace;
		DX12::NativeFilterSettings filter;
		UINT width, height, lastFrame = 0, lastScope = 0, previous = 0;
		UINT previousWidth = 0, previousHeight = 0;
		uint64_t geometryRevision = 0, alphaRevision = 0;
		bool stochastic, valid = false, dominant = false;
		float radius = 0.f, angularRadius = 0.f;

		State(ID3D12Device* device, UINT columns, UINT rows, bool needsFilter) :
			width(columns), height(rows), stochastic(false)
		{
			if (needsFilter) {
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				for (auto& side : history)
					side = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
						L"RaytracedIllumination::ShadowHistory");
			}
		}

		ID3D12DescriptorHeap* Bind(ID3D12Device* device, ShadowMaskFrame& slot, const std::shared_ptr<State>& self)
		{
			slot.filterLifetime = self;
			if (slot.filterLayout.lock() == self)
				return slot.filterViews.get();
			winrt::com_ptr<ID3D12DescriptorHeap> views;
			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, 1 + kShadowUavs, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
			DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(views.put())));
			views->SetName(L"RaytracedIllumination::ShadowFilterViews");
			auto dst = views->GetCPUDescriptorHandleForHeapStart();
			const auto step = device->GetDescriptorHandleIncrementSize(type);
			device->CreateShaderResourceView(slot.rawShadow.get(), nullptr, dst);
			const auto append = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.Format = format;
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				dst.ptr += step;
				device->CreateUnorderedAccessView(resource, nullptr, resource ? nullptr : &view, dst);
			};
			append(slot.lightVisibility->resource.get(), DXGI_FORMAT_R32_UINT);
			for (auto& side : history)
				append(side.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
			slot.filterLayout = self;
			slot.filterViews = std::move(views);
			return slot.filterViews.get();
		}
	};

	Startup::Program Startup::BuildShadowFilter(ID3D12Device* device, bool)
	{
		IlluminationFilter result;
		result.Load(device, 1, kShadowUavs, kShadowWords, Shaders::kShadowFilter, L"RaytracedIllumination::ShadowFilter");
		return { std::move(result.root), std::move(result.pipeline) };
	}

	IlluminationShadowFilter::IlluminationShadowFilter(ID3D12Device* adapter)
	{
		device.copy_from(adapter);
		auto program = Startup::AcquireOrBuild(adapter, Startup::Stage::ShadowFilter, Startup::BuildShadowFilter);
		root = std::move(program.root);
		pipeline = std::move(program.pipeline);
	}

	void IlluminationShadowFilter::Record(ID3D12GraphicsCommandList4* commands, ShadowMaskFrame& slot, const ShadowTraceControls& controls)
	{
		ZoneScopedN("RaytracedIllumination::ShadowFilter");
		const auto& trace = controls.shadowTrace;
		const auto width = trace.quarter ? ReceiverExtent(slot.width) : slot.width;
		const auto height = trace.quarter ? ReceiverExtent(slot.height) : slot.height;
		const auto& filter = controls.shadowNative;
		const bool temporal = filter.historyFrames && filter.historyWeight > 0.f;
		const bool needsFilter = trace.checkerboard || filter.spatialStrength > 0.f || temporal;
		if (!active || active->width != width || active->height != height || bool(active->history[0]) != needsFilter)
			active = std::make_shared<State>(device.get(), width, height, needsFilter);
		auto& state = *active;
		auto* heap = state.Bind(device.get(), slot, active);
		const bool sun = controls.dominantLight != float4{};
		const auto alphaRevision = slot.cutouts ? slot.cutouts->staticRevision : 0;
		const bool reset = controls.resetHistory || !state.valid || state.lastFrame + 1 != slot.frame || state.lastScope != slot.scene->scope ||
		                   state.previousWidth != slot.width || state.previousHeight != slot.height ||
		                   state.alphaRevision != alphaRevision || state.filter != filter ||
		                   state.geometryRevision != slot.scene->geometryRevision || state.trace != trace || state.stochastic != controls.stochastic ||
		                   state.dominant != sun || state.radius != controls.emitterRadius || state.angularRadius != controls.dominantLight.w;
		const auto& camera = slot.camera;
		const auto& inverse = camera.CameraViewInverse;
		const float3 eye{ inverse.m[0][3], inverse.m[1][3], inverse.m[2][3] };
		const UINT scale = trace.quarter ? kIlluminationScale : 1u;
		ShadowConstants constants{
			camera.CameraViewProjInverse, state.previousViewProjection,
			{ eye.x, eye.y, eye.z, 1.f }, camera.CameraPosAdjust - state.previousAdjust,
			state.previousEye, slot.frame,
			slot.width, slot.height, scale, slot.lightVisibilityCapacity,
			NativeFilter, UINT(trace.checkerboard), UINT(temporal && !reset), state.previous, filter
		};
		D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(slot.rawShadow.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		commands->ResourceBarrier(1, &barrier);
		commands->SetDescriptorHeaps(1, &heap);
		commands->SetComputeRootSignature(root.get());
		commands->SetPipelineState(pipeline.get());
		commands->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		const auto run = [&](ShadowPhase phase, UINT columns, UINT rows) {
			constants.phase = phase;
			commands->SetComputeRoot32BitConstants(1, kShadowWords, &constants, 0);
			commands->Dispatch((columns + kIlluminationGroup - 1) / kIlluminationGroup, (rows + kIlluminationGroup - 1) / kIlluminationGroup, 1);
		};

		if (needsFilter) {
			run(NativeFilter, width, height);
			const D3D12_RESOURCE_BARRIER history[]{
				CD3DX12_RESOURCE_BARRIER::UAV(state.history[0].get()),
				CD3DX12_RESOURCE_BARRIER::UAV(state.history[1].get())
			};
			commands->ResourceBarrier(UINT(std::size(history)), history);
			state.previous ^= 1u;
		}
		run(needsFilter ? PublishNative : PublishRaw, slot.width, slot.height);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		commands->ResourceBarrier(1, &barrier);
		state.valid = true;
		state.previousViewProjection = camera.CameraViewProj;
		state.previousAdjust = camera.CameraPosAdjust;
		state.previousEye = eye;
		state.stochastic = controls.stochastic;
		state.trace = trace;
		state.filter = filter;
		state.previousWidth = slot.width;
		state.previousHeight = slot.height;
		state.lastFrame = slot.frame;
		state.lastScope = slot.scene->scope;
		state.geometryRevision = slot.scene->geometryRevision;
		state.alphaRevision = alphaRevision;
		state.dominant = sun;
		state.radius = controls.emitterRadius;
		state.angularRadius = controls.dominantLight.w;
	}
}
