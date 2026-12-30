#include "IlluminationRecurrent.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "DirectLightingPolicy.h"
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
#include <directx/d3dx12.h>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kReadViews = 9, kWriteViews = 4, kViews = kReadViews + kWriteViews;
		constexpr UINT kChangeTile = 16;
		constexpr uint32_t kDiffuseSignals = kHitGI | kHitAO;
		constexpr auto kLight = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr auto kState = DXGI_FORMAT_R32_UINT;
		constexpr auto kGuide = DXGI_FORMAT_R32G32_UINT;
		constexpr auto kChange = DXGI_FORMAT_R16G16B16A16_FLOAT;

		enum RootSlot : UINT
		{
			Views,
			Frame,
			Blur,
			Counters,
			RootCount
		};

		// Same order as Shaders::kRecurrent.
		enum Kernel : size_t
		{
			Change,
			AccumulateDiffuse,
			BlurDiffuse,
			AccumulateReflections,
			BlurReflections,
			KernelCount
		};
		static_assert(KernelCount == Shaders::kRecurrent.size() && KernelCount == Startup::kRecurrentKernels);

		struct FilterConstants
		{
			DX12::NativeFilterSettings settings;
			uint32_t padding[2]{};
		};
		static_assert(sizeof(FilterConstants) == 32);

		struct Constants
		{
			uint32_t width, height, frame, history;
			float jitterX, jitterY;
			uint32_t signals, performance;
			float4 corner, column, row;
			Matrix previousViewProjection;
			FilterConstants gi, ao, reflection;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);
		static_assert(kWords == 60);

		constexpr UINT kBlurWords = 1, kTableWords = 1, kRootUAVWords = 2, kMaxRootWords = 64;
		static_assert(kWords + kBlurWords + kTableWords + kRootUAVWords <= kMaxRootWords);

		uint32_t SinglePassMask(const DX12::IlluminationSettings& settings)
		{
			using Mode = DX12::ReconstructionMode;
			return (settings.giMode == Mode::Performance || settings.giNative.spatialStrength <= 0.f ? kHitGI : 0u) |
			       (settings.aoMode == Mode::Performance || settings.aoNative.spatialStrength <= 0.f ? kHitAO : 0u) |
			       (settings.reflectionMode == Mode::Performance || settings.reflectionNative.spatialStrength <= 0.f ? kHitReflection : 0u);
		}

		/** @brief A texture together with the state the command list leaves it in. */
		struct Surface
		{
			ID3D12Resource* resource = nullptr;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
			winrt::com_ptr<ID3D12Resource> owner;
			std::shared_ptr<WrappedResource> shared;
		};

		struct Step
		{
			Kernel kernel;
			uint32_t pass;
			std::array<Surface*, kReadViews> reads;
			std::array<Surface*, kWriteViews> writes;
			bool single = false;
		};

		/** @brief Everything one signal group carries from frame to frame. */
		struct History
		{
			Surface guide, light, state;
		};
	}

	Startup::Program Startup::BuildRecurrent(ID3D12Device* device, bool)
	{
		CD3DX12_DESCRIPTOR_RANGE ranges[2]{};
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kReadViews, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kWriteViews, 0);
		CD3DX12_ROOT_PARAMETER params[RootCount]{};
		params[Views].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
		params[Frame].InitAsConstants(kWords, 0);
		params[Blur].InitAsConstants(kBlurWords, 1);
		params[Counters].InitAsUnorderedAccessView(kWriteViews);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(RootCount, params);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		Program program;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(program.root.put())));
		program.root->SetName(L"RaytracedIllumination::RecurrentRoot");
		for (size_t i = 0; i < KernelCount; ++i) {
			const auto code = Shaders::kRecurrent[i].Read();
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = program.root.get();
			description.CS = { code.data(), code.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(program.recurrent[i].put())));
			program.recurrent[i]->SetName(L"RaytracedIllumination::RecurrentKernel");
		}
		return program;
	}

	struct IlluminationRecurrent::State
	{
		Startup::Program program;
		winrt::com_ptr<ID3D12DescriptorHeap> heap;
		UINT width, height, descriptorSize = 0;
		bool diffuse, gi, reflections;
		Surface rawDiffuse, rawSpecular, distances, receivers;
		std::array<Surface, 2> change, spread, flow;
		std::array<History, 2> diffuseHistory, reflectionHistory;
		Surface light, state, reflectionTiles;
		std::array<std::vector<Step>, 2> steps;
		size_t index = 0;
		uint32_t lastFrame = 0, lastScope = 0, lastSignals = 0;
		float jitterX = 0, jitterY = 0;
		bool valid = false;

		State(const GraphicsBackend& backend, const IlluminationFilterInputs& inputs, const State* previous) :
			width(UINT(inputs.receivers->GetDesc().Width)), height(inputs.receivers->GetDesc().Height),
			diffuse((inputs.signals & kDiffuseSignals) != 0), gi((inputs.signals & kHitGI) != 0), reflections((inputs.signals & kHitReflection) != 0)
		{
			auto* device = backend.d3d12Device.get();
			constexpr uint64_t kLightBytes = 8, kStateBytes = 4, kGuideBytes = 8;
			constexpr uint64_t kWork = kLightBytes + kStateBytes, kKept = 2 * (kWork + kGuideBytes);
			const bool addTiles = gi && (!previous || !previous->gi);
			const bool addDiffuse = diffuse && (!previous || !previous->diffuse);
			const bool addReflections = reflections && (!previous || !previous->reflections);
			const uint64_t bytes = (previous ? 0 : kWork) + (addDiffuse ? kKept : 0) + (addReflections ? kKept : 0);
			const uint64_t tiles = uint64_t((width + kChangeTile - 1) / kChangeTile) * ((height + kChangeTile - 1) / kChangeTile);
			constexpr uint64_t kTileBytes = 2 * 3 * kLightBytes;
			const uint64_t groups = uint64_t((width + kIlluminationGroup - 1) / kIlluminationGroup) * ((height + kIlluminationGroup - 1) / kIlluminationGroup);
			const uint64_t extra = (addTiles ? tiles * kTileBytes : 0) + (addReflections ? groups * sizeof(uint32_t) : 0);
			if (bytes * width * height + extra > VideoMemoryBudget::Query(device, 0).effectiveBytes)
				DX::ThrowIfFailed(E_OUTOFMEMORY);
			// The target set owns the input textures. Rebuild only the bindings and newly enabled groups.
			// In-flight frames keep the old heap and their references to the same queue-ordered resources.
			if (previous) {
				program = previous->program;
				light = previous->light;
				state = previous->state;
				index = previous->index;
				lastFrame = previous->lastFrame;
				lastScope = previous->lastScope;
				lastSignals = previous->lastSignals;
				jitterX = previous->jitterX;
				jitterY = previous->jitterY;
				valid = previous->valid;
				if (gi && previous->gi) {
					change = previous->change;
					spread = previous->spread;
					flow = previous->flow;
				}
				if (diffuse && previous->diffuse)
					diffuseHistory = previous->diffuseHistory;
				if (reflections && previous->reflections) {
					reflectionHistory = previous->reflectionHistory;
					reflectionTiles = previous->reflectionTiles;
				}
			} else {
				program = Startup::AcquireOrBuild(device, Startup::Stage::Recurrent, Startup::BuildRecurrent);
				Create(device, light, kLight, L"RaytracedIllumination::RecurrentLight");
				Create(device, state, kState, L"RaytracedIllumination::RecurrentState");
			}
			Adopt(rawDiffuse, inputs.diffuse, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			Adopt(rawSpecular, inputs.specular, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			Adopt(distances, inputs.distances, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			Adopt(receivers, inputs.receivers, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			for (size_t i = 0; i < 2; ++i) {
				if (addTiles) {
					Create(device, change[i], kChange, L"RaytracedIllumination::LightChange", kChangeTile);
					Create(device, spread[i], kLight, L"RaytracedIllumination::SpreadLight", kChangeTile);
					Create(device, flow[i], kLight, L"RaytracedIllumination::LightFlow", kChangeTile);
				}
				if (addDiffuse) {
					Create(device, diffuseHistory[i].guide, kGuide, L"RaytracedIllumination::RecurrentDiffuseGuide");
					Create(device, diffuseHistory[i].state, kState, L"RaytracedIllumination::RecurrentDiffuseState");
					Share(backend, diffuseHistory[i].light, "RaytracedIllumination::RecurrentDiffuse");
				}
				if (addReflections) {
					Create(device, reflectionHistory[i].guide, kGuide, L"RaytracedIllumination::RecurrentReflectionGuide");
					Create(device, reflectionHistory[i].state, kState, L"RaytracedIllumination::RecurrentReflectionState");
					Create(device, reflectionHistory[i].light, kLight, L"RaytracedIllumination::RecurrentReflection");
				}
			}
			if (addReflections)
				Create(device, reflectionTiles, DXGI_FORMAT_R32_UINT, L"RaytracedIllumination::ReflectionTiles", kIlluminationGroup);
			for (size_t i = 0; i < steps.size(); ++i)
				Plan(steps[i], i);
			WriteViews(device);
		}

		static void Adopt(Surface& surface, ID3D12Resource* resource, D3D12_RESOURCE_STATES initial)
		{
			surface.resource = resource;
			surface.state = initial;
		}

		void Create(ID3D12Device* device, Surface& surface, DXGI_FORMAT format, const wchar_t* name, UINT tile = 1)
		{
			const auto description = CD3DX12_RESOURCE_DESC::Tex2D(format, (width + tile - 1) / tile, (height + tile - 1) / tile, 1, 1, 1, 0,
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			surface.owner = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, description, D3D12_RESOURCE_STATE_COMMON, name);
			surface.resource = surface.owner.get();
		}

		void Share(const GraphicsBackend& backend, Surface& surface, const char* name)
		{
			D3D11_TEXTURE2D_DESC description{};
			description.Width = width;
			description.Height = height;
			description.ArraySize = description.MipLevels = description.SampleDesc.Count = 1;
			description.Format = kLight;
			description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			surface.shared = std::make_shared<WrappedResource>(description, backend.d3d11Device.get(), backend.d3d12Device.get(), name);
			surface.resource = surface.shared->resource.get();
		}

		/** @brief List the passes that write history `next` from the other one. */
		void Plan(std::vector<Step>& list, size_t next)
		{
			// Accumulation consumes the old history before either blur, so the first pass can borrow it.
			const auto chain = [&](Kernel kernel, History& old, History& target, Surface* lightFlow, Surface* extra) {
				list.push_back({ kernel, 0, { &target.guide, &light, &state, lightFlow }, { &old.light, &old.state, extra } });
				list.push_back({ kernel, 1, { &target.guide, &old.light, &old.state, lightFlow }, { &target.light, &target.state, extra } });
				list.push_back({ kernel, 0, { &target.guide, &light, &state, lightFlow }, { &target.light, &target.state, extra }, true });
			};
			if (diffuse) {
				auto& old = diffuseHistory[next ^ 1];
				auto& target = diffuseHistory[next];
				if (gi)
					list.push_back({ Change, {}, { &receivers, &rawDiffuse, &old.light, &old.state, &change[next ^ 1], &spread[next ^ 1], &old.guide, &distances, &flow[next ^ 1] }, { &change[next], &spread[next], &flow[next] } });
				auto* lightFlow = gi ? &flow[next] : nullptr;
				list.push_back({ AccumulateDiffuse, {}, { &receivers, &rawDiffuse, &distances, &old.guide, &old.light, &old.state,
				                                          gi ? &change[next] : nullptr, gi ? &spread[next] : nullptr, lightFlow },
					{ &target.guide, &light, &state } });
				chain(BlurDiffuse, old, target, lightFlow, &rawDiffuse);
			}
			if (reflections) {
				auto& old = reflectionHistory[next ^ 1];
				auto& target = reflectionHistory[next];
				list.push_back({ AccumulateReflections, {}, { &receivers, &rawSpecular, &distances, &old.guide, &old.light, &old.state }, { &target.guide, &light, &state, &reflectionTiles } });
				chain(BlurReflections, old, target, &reflectionTiles, &rawSpecular);
			}
		}

		void WriteViews(ID3D12Device* device)
		{
			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			const D3D12_DESCRIPTOR_HEAP_DESC description{ type, UINT((steps[0].size() + steps[1].size()) * kViews), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
			DX::ThrowIfFailed(device->CreateDescriptorHeap(&description, IID_PPV_ARGS(heap.put())));
			heap->SetName(L"RaytracedIllumination::RecurrentDescriptors");
			descriptorSize = device->GetDescriptorHandleIncrementSize(type);
			D3D12_SHADER_RESOURCE_VIEW_DESC noRead{ kLight, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING };
			noRead.Texture2D.MipLevels = 1;
			const D3D12_UNORDERED_ACCESS_VIEW_DESC noWrite{ kLight, D3D12_UAV_DIMENSION_TEXTURE2D };
			auto handle = heap->GetCPUDescriptorHandleForHeapStart();
			for (const auto& list : steps) {
				for (const auto& step : list) {
					for (const auto* surface : step.reads) {
						device->CreateShaderResourceView(surface ? surface->resource : nullptr, surface ? nullptr : &noRead, handle);
						handle.ptr += descriptorSize;
					}
					for (const auto* surface : step.writes) {
						device->CreateUnorderedAccessView(surface ? surface->resource : nullptr, nullptr, surface ? nullptr : &noWrite, handle);
						handle.ptr += descriptorSize;
					}
				}
			}
		}

		static void Move(ID3D12GraphicsCommandList* commands, std::span<Surface* const> surfaces, D3D12_RESOURCE_STATES target)
		{
			std::array<D3D12_RESOURCE_BARRIER, kViews> barriers;
			UINT count = 0;
			for (auto* surface : surfaces) {
				if (!surface || surface->state == target)
					continue;
				barriers[count++] = CD3DX12_RESOURCE_BARRIER::Transition(surface->resource, surface->state, target);
				surface->state = target;
			}
			if (count)
				commands->ResourceBarrier(count, barriers.data());
		}

		Constants BuildConstants(const IlluminationFilterInputs& inputs)
		{
			const auto& camera = *inputs.camera;
			const auto [projectionX, projectionY] = inputs.Jitter();
			const float x = projectionX * float(width) * 0.5f;
			const float y = -projectionY * float(height) * 0.5f;
			const bool contiguous = valid && lastFrame + 1 == inputs.frame && lastScope == inputs.scope;
			const auto rays = BuildViewRays(camera.CameraProjInverse, camera.CameraViewInverse, width, height);
			const std::array offset{ rays.eye.x + camera.CameraPosAdjust.x - camera.CameraPreviousPosAdjust.x,
				rays.eye.y + camera.CameraPosAdjust.y - camera.CameraPreviousPosAdjust.y,
				rays.eye.z + camera.CameraPosAdjust.z - camera.CameraPreviousPosAdjust.z };
			const auto& settings = *inputs.settings;
			auto history = contiguous ? inputs.signals & lastSignals & ~inputs.resetSignals : 0u;
			const auto checkHistory = [&](const DX12::NativeFilterSettings& filter, uint32_t signal) {
				if (!filter.historyFrames || filter.historyWeight <= 0.f)
					history &= ~signal;
			};
			checkHistory(settings.giNative, kHitGI);
			checkHistory(settings.aoNative, kHitAO);
			checkHistory(settings.reflectionNative, kHitReflection);
			TracyPlot("DX12.Illumination.HistoryReused", int64_t(history));
			TracyPlot("DX12.Illumination.HistoryReset", int64_t(inputs.signals & ~history));
			const Constants constants{ width, height, inputs.frame, history,
				jitterX - x, jitterY - y, inputs.signals, SinglePassMask(settings) & inputs.signals, rays.corner, rays.column, rays.row,
				Matrix(TranslateInput(camera.CameraPreviousViewProjUnjittered, offset)),
				{ settings.giNative }, { settings.aoNative, { uint32_t(settings.aoRadius + 0.5f), 0u } }, { settings.reflectionNative } };
			valid = true;
			lastFrame = inputs.frame;
			lastScope = inputs.scope;
			lastSignals = inputs.signals;
			jitterX = x;
			jitterY = y;
			return constants;
		}

		void Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs, IlluminationOutputs& outputs)
		{
			const auto constants = BuildConstants(inputs);
			index ^= 1;
			ID3D12DescriptorHeap* heaps[]{ heap.get() };
			commands->SetDescriptorHeaps(1, heaps);
			commands->SetComputeRootSignature(program.root.get());
			commands->SetComputeRoot32BitConstants(Frame, kWords, &constants, 0);
			commands->SetComputeRootUnorderedAccessView(Counters, inputs.counters->GetGPUVirtualAddress());
			CD3DX12_GPU_DESCRIPTOR_HANDLE table(heap->GetGPUDescriptorHandleForHeapStart(), INT(index * steps[0].size() * kViews), descriptorSize);
			const auto native = inputs.signals & ~constants.performance;
			TracyPlot("DX12.Illumination.SecondBlur", int64_t(native));
			constexpr uint32_t kGlow = 1u << 1, kQuarter = 1u << 2, kChecker = 1u << 3, kTelemetry = 1u << 4;
			const uint32_t options = (inputs.settings->reflectionEdgeGlow ? kGlow : 0u) |
			                         ((inputs.quarter & kHitReflection) ? kQuarter : 0u) |
			                         ((inputs.checker & kHitReflection) ? kChecker : 0u) |
			                         (inputs.telemetry ? kTelemetry : 0u);
			for (const auto& step : steps[index]) {
				const auto views = table;
				table.Offset(INT(kViews), descriptorSize);
				const auto groupMask = step.kernel == AccumulateReflections || step.kernel == BlurReflections ? kHitReflection : kDiffuseSignals;
				if (!(inputs.signals & groupMask) || (step.kernel == Change && !(inputs.signals & kHitGI)))
					continue;
				if (step.kernel == BlurDiffuse || step.kernel == BlurReflections) {
					if (step.single != ((native & groupMask) == 0))
						continue;
				}
				Move(commands, step.reads, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				Move(commands, step.writes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				commands->SetPipelineState(program.recurrent[step.kernel].get());
				commands->SetComputeRootDescriptorTable(Views, views);
				commands->SetComputeRoot32BitConstant(Blur, options | step.pass, 0);
				const UINT group = step.kernel == Change ? kChangeTile : kIlluminationGroup;
				commands->Dispatch((width + group - 1) / group, (height + group - 1) / group, 1);
			}
			auto& next = diffuseHistory[index].light;
			Surface* const raw[]{ &rawDiffuse, &rawSpecular, &distances };
			Move(commands, raw, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			Surface* const results[]{ next.resource ? &next : nullptr, next.resource ? &diffuseHistory[index ^ 1].light : nullptr };
			Move(commands, results, D3D12_RESOURCE_STATE_COMMON);
			if (inputs.signals & kDiffuseSignals)
				outputs.diffuse = next.shared->srv;
		}
	};

	uint32_t IlluminationRecurrent::Record(const GraphicsBackend& backend, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, IlluminationOutputs& outputs, std::shared_ptr<void>& retain)
	{
		if (!inputs.signals || !inputs.counters || !inputs.camera) {
			active.reset();
			retry = {};
			return 0;
		}
		if (!active && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Recurrent))
			return 0;
		CS_GPU_PASS("RaytracedIllumination::Recurrent");
		const FilterRetry::Variant variant{ inputs.signals };
		const bool diffuse = (inputs.signals & kDiffuseSignals) != 0;
		const bool gi = (inputs.signals & kHitGI) != 0;
		const bool reflections = (inputs.signals & kHitReflection) != 0;
		if (!retry.Blocked(variant) && (!active || active->diffuse != diffuse || active->gi != gi || active->reflections != reflections)) {
			try {
				active = std::make_shared<State>(backend, inputs, active.get());
				retry = {};
			} catch (...) {
				retry.Fail(variant, "Reconstruction allocation failed. Retaining available signal groups.");
			}
		}
		if (!active)
			return 0;
		auto available = inputs;
		if (!active->diffuse || (gi && !active->gi))
			available.signals &= ~kDiffuseSignals;
		if (!active->reflections)
			available.signals &= ~kHitReflection;
		if (!available.signals)
			return 0;
		retain = active;
		active->Dispatch(commands, available, outputs);
		return available.signals;
	}
}
