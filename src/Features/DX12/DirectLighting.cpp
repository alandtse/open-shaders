#include "DirectLighting.h"

#include "../InteriorSun.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeShadowTrace.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationAtlas.h"
#include "IlluminationGeometry.h"
#include "IlluminationLights.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "State.h"
#include "Utils/D3D.h"
#include "VideoMemoryBudget.h"

#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kCommandSlots = 4;
		constexpr UINT kGroupSize = 8;
		constexpr UINT kInputViews = 2, kOutputViews = 4, kViews = kInputViews + kOutputViews;
		constexpr uint32_t kFilterToScreen = UINT32_MAX;
		constexpr std::array kFilterSteps{ 1u, 2u, 4u, 8u };
		constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr uint64_t kTexelBytes = 8, kPackedTexelBytes = 4;

		enum RootSlot : UINT
		{
			StaticScene,
			MovingScene,
			Views,
			StaticHits,
			Lamps,
			Tiles,
			Materials,
			Inputs,
			Filter,
			MeasuredLamps,
			MovingHits,
			StaticAlpha,
			MovingAlpha,
			RootCount
		};

		// Same order as Shaders::kDirect.
		enum Kernel : size_t
		{
			Measure,
			Trace,
			Accumulate,
			Denoise,
			World,
			AccumulateSparse,
			KernelCount
		};
		static_assert(KernelCount == Shaders::kDirect.size() && KernelCount == Startup::kDirectKernels);

		struct FilterPass
		{
			uint32_t source, target, step;
		};

		struct Constants
		{
			Matrix previousViewProjection;
			ViewRays rays;
			float4 previousEye, previousAdjust;
			CasterBounds::Packed bounds;
			float4 sun;
			uint32_t width, height, stamp, lightCount;
			uint32_t staticCount, moving, clusters, sunEnabled;
			uint32_t signalCurrent, signalPrevious, guideCurrent, guidePrevious;
			std::array<std::array<int32_t, 4>, kDirectVolumeCascades> origin, previousOrigin;
			uint32_t samples, historyValid;
			float contactLength, microShadows;
			uint32_t staticTextures, glass, colouredSun;
			float authoredFill;
			uint32_t movingCount;
			uint32_t windowSun, exterior, reuseScreen;
			DX12::NativeFilterSettings filter;
			std::array<uint32_t, 2> reserved;
		};
		static_assert(sizeof(Constants) % 16 == 0);

		struct Targets
		{
			UINT width, height;
			std::unique_ptr<WrappedResource> screen, volume;
			winrt::com_ptr<ID3D12Resource> work, packed;

			Targets(const GraphicsBackend& backend, UINT w, UINT h) :
				width(w), height(h)
			{
				auto* device = backend.d3d12Device.get();
				D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ kFormat };
				DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
				if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
					throw std::runtime_error("RGBA16F UAV loads are unavailable");
				const uint64_t bytes = kPackedTexelBytes * uint64_t(w) * h * kDirectPackedLayers + kTexelBytes * (uint64_t(w) * h * (kDirectWorkLayers + kDirectScreenSlices) +
																													 uint64_t(kDirectVolumeSide) * kDirectVolumeSide * kDirectVolumeSlices);
				if (bytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					throw std::runtime_error("insufficient local memory for direct lighting");
				const auto wrap = [&](UINT x, UINT y, UINT layers, const char* name) {
					D3D11_TEXTURE2D_DESC desc{};
					desc.Width = x;
					desc.Height = y;
					desc.ArraySize = layers;
					desc.MipLevels = desc.SampleDesc.Count = 1;
					desc.Format = kFormat;
					desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), device, name);
				};
				screen = wrap(w, h, kDirectScreenSlices, "DirectLighting::Screen");
				volume = wrap(kDirectVolumeSide, kDirectVolumeSide, kDirectVolumeSlices, "DirectLighting::Volume");
				work = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Tex2D(kFormat, w, h, UINT16(kDirectWorkLayers), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"DirectLighting::Work");
				packed = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT, w, h, UINT16(kDirectPackedLayers), 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
					D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"DirectLighting::PackedLight");
			}
		};

		struct Submission
		{
			std::shared_ptr<const ShadowMaskFrame> receiver;
			std::shared_ptr<const void> clusters;
			std::shared_ptr<Targets> targets;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> list;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			winrt::com_ptr<ID3D12Resource> constants, lights, measured;
			HitUpload hits;
			uint64_t completion = 0;
		};

		struct History
		{
			Matrix viewProjection;
			float4 eye, adjust;
			std::array<std::array<int32_t, 4>, kDirectVolumeCascades> origin{};
			uint32_t scope = 0, layer = 0, frame = 0;
			uint64_t revision = 0, alphaRevision = 0;
			bool sun = false, colouredSun = false;
			DX12::DirectLightingSettings settings;
		};

		UINT Groups(UINT pixels) { return (pixels + kGroupSize - 1) / kGroupSize; }
	}

	Startup::Program Startup::BuildDirect(ID3D12Device* device, bool)
	{
		CD3DX12_DESCRIPTOR_RANGE ranges[3]{};
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputViews, 2);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputViews, 0);
		ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kHitGeometrySlots, 0, 1);
		CD3DX12_ROOT_PARAMETER params[RootCount]{};
		params[StaticScene].InitAsShaderResourceView(0);
		params[MovingScene].InitAsShaderResourceView(1);
		params[Views].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
		params[StaticHits].InitAsShaderResourceView(4);
		params[Lamps].InitAsShaderResourceView(5);
		params[Tiles].InitAsShaderResourceView(6);
		params[Materials].InitAsShaderResourceView(7);
		params[Inputs].InitAsConstantBufferView(0);
		params[Filter].InitAsConstants(sizeof(FilterPass) / sizeof(uint32_t), 1);
		params[MeasuredLamps].InitAsUnorderedAccessView(kOutputViews);
		params[MovingHits].InitAsShaderResourceView(8);
		params[StaticAlpha].InitAsShaderResourceView(2, 2);
		params[MovingAlpha].InitAsShaderResourceView(3, 2);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(RootCount, params);
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		Program program;
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(program.root.put())));
		program.root->SetName(L"DirectLighting::Root");
		for (size_t i = 0; i < KernelCount; ++i) {
			const auto code = Shaders::kDirect[i].Read();
			D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
			description.pRootSignature = program.root.get();
			description.CS = { code.data(), code.size() };
			DX::ThrowIfFailed(device->CreateComputePipelineState(&description, IID_PPV_ARGS(program.direct[i].put())));
			program.direct[i]->SetName(L"DirectLighting::Kernel");
		}
		return program;
	}

	struct DirectLightingPass::Resources
	{
		GraphicsBackend backend;
		Startup::Program program;
		SharedFence captured, traced;
		IlluminationAtlas atlas{ IlluminationAtlas::Content::Panes };
		std::array<Submission, kCommandSlots> submissions{};
		std::shared_ptr<Targets> current;
		std::optional<History> history;
		uint64_t lastSubmission = 0;
		LampClearances clearances;

		explicit Resources(const GraphicsBackend& requested) :
			backend(requested)
		{
			auto* device = backend.d3d12Device.get();
			program = Startup::AcquireOrBuild(device, Startup::Stage::Direct, Startup::BuildDirect);
			captured.Create(device, backend.d3d11Device.get(), "DirectLighting::Captured");
			traced.Create(device, backend.d3d11Device.get(), "DirectLighting::Traced");
		}

		Submission* RetireCompleted(uint64_t completed)
		{
			Submission* available = nullptr;
			for (auto& slot : submissions) {
				if (slot.completion > completed)
					continue;
				slot.receiver.reset();
				slot.clusters.reset();
				slot.targets.reset();
				if (!available)
					available = &slot;
			}
			return available;
		}

		Submission* Begin(UINT width, UINT height)
		{
			const auto completed = traced.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("direct lighting device removed");
			auto* available = RetireCompleted(completed);
			if (!available)
				return nullptr;
			if (!current || current->width != width || current->height != height) {
				current = std::make_shared<Targets>(backend, width, height);
				history.reset();
			}
			auto& slot = *available;
			auto* device = backend.d3d12Device.get();
			if (slot.list) {
				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.list->Reset(slot.allocator.get(), nullptr));
			} else {
				const auto type = backend.commandQueue->GetDesc().Type;
				DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(slot.allocator.put())));
				slot.allocator->SetName(L"DirectLighting::Allocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, type, slot.allocator.get(), nullptr, IID_PPV_ARGS(slot.list.put())));
				slot.list->SetName(L"DirectLighting::Commands");
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews + kHitGeometrySlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(slot.heap.put())));
				slot.heap->SetName(L"DirectLighting::Descriptors");
			}
			slot.targets = current;
			return available;
		}

		ID3D12Resource* PackLights(Submission& slot, Constants& constants, const DX12::DirectLightingSettings& settings)
		{
			const auto inventory = NativeLLF::Get().Get(slot.receiver->frame);
			ClusterResource cluster;
			std::vector<HitLight> lights;
			if (inventory && inventory->scope == slot.receiver->scene->scope && !inventory->sources.empty()) {
				const auto& renderer = NativeLLF::GetRenderer();
				cluster = renderer.GetCompletedClusterResource(*inventory);
				if (!cluster.owner || !cluster.resource || !cluster.size[0] ||
					!(cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
					cluster = {};
				const auto count = TracedLampCount(inventory->sources.size(), inventory->raster.size());
				lights.reserve(count);
				for (size_t i = 0; i < count; ++i) {
					const float gain = renderer.EmissionGain(slot.receiver->frame, inventory->revision, i);
					lights.push_back(PackDirectLight(inventory->sources[i], inventory->raster[i], settings, gain));
				}
			}
			constants.lightCount = uint32_t(lights.size());
			constants.clusters = cluster.resource != nullptr;
			const auto bytes = lights.size() * sizeof(HitLight);
			auto* data = HitUpload::Reserve(slot.lights, backend.d3d12Device.get(), bytes, L"DirectLighting::Lights");
			if (bytes)
				Util::WriteNativeUpload(data, lights.data(), bytes);
			slot.clusters = std::move(cluster.owner);
			clearances = { inventory, nullptr };
			return cluster.resource;
		}

		void WriteViews(Submission& slot, ID3D12Resource* clusters)
		{
			auto* device = backend.d3d12Device.get();
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			CD3DX12_CPU_DESCRIPTOR_HANDLE handle(slot.heap->GetCPUDescriptorHandleForHeapStart());
			device->CreateShaderResourceView(slot.receiver->receiverDepth->resource.get(), nullptr, handle);
			handle.Offset(1, step);
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(clusters, &view, handle);
			for (auto* output : { slot.targets->work.get(), slot.targets->screen->resource.get(), slot.targets->volume->resource.get(), slot.targets->packed.get() }) {
				handle.Offset(1, step);
				device->CreateUnorderedAccessView(output, nullptr, nullptr, handle);
			}
		}

		Constants BuildConstants(const Submission& slot, const DX12::DirectLightingSettings& settings)
		{
			const auto& receiver = *slot.receiver;
			const auto& camera = receiver.camera;
			Constants constants{};
			constants.rays = BuildViewRays(camera.CameraProjInverse, camera.CameraViewInverse, receiver.width, receiver.height);
			constants.rays.eye += camera.CameraPosAdjust;
			constants.bounds = receiver.characters ? receiver.characters->bounds.Pack() : CasterBounds::Packed{};
			constants.width = receiver.width;
			constants.height = receiver.height;
			constants.stamp = globals::state->frameCount + 1u;
			constants.moving = receiver.characters ? 1u : 0u;
			constants.samples = uint32_t(std::round(settings.samples));
			constants.filter = settings.filter;
			constants.contactLength = settings.contactShadows ? settings.contactLength : 0.0f;
			constants.microShadows = settings.microShadows;
			constants.authoredFill = globals::features::dx12Control.AuthoredFill();
			constants.exterior = globals::game::tes && !globals::game::tes->interiorCell;
			const auto* scene = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
			const auto* sunLight = scene ? scene->GetRuntimeData().sunLight : nullptr;
			auto* directional = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight->light.get()) : nullptr;
			if (settings.dominantLight && directional && (constants.exterior || globals::features::interiorSun.IsActiveInteriorSun())) {
				auto toSun = -directional->GetWorldDirection();
				if (toSun.Unitize() > FLT_EPSILON) {
					constants.sun = { toSun.x, toSun.y, toSun.z, settings.stochastic ? SunSpread(settings.sunSoftness) : 0.0f };
					constants.sunEnabled = 1;
					constants.windowSun = !constants.exterior && globals::features::interiorSun.SunNeedsWindow();
				}
			}
			constants.colouredSun = settings.colouredShadows && receiver.scene->illumination && constants.sunEnabled;
			History next{ camera.CameraViewProjUnjittered, constants.rays.eye, camera.CameraPosAdjust };
			for (uint32_t cascade = 0; cascade < kDirectVolumeCascades; ++cascade)
				next.origin[cascade] = DirectVolumeOrigin(next.eye, cascade);
			next.scope = receiver.scene->scope;
			next.frame = receiver.frame;
			next.revision = receiver.scene->ShadowRevision();
			next.alphaRevision = receiver.cutouts->staticRevision;
			next.sun = constants.sunEnabled != 0;
			next.colouredSun = constants.colouredSun != 0;
			next.settings = settings;
			const bool valid = history && history->scope == next.scope && history->sun == next.sun && history->colouredSun == next.colouredSun &&
			                   history->settings == settings && !globals::state->ShouldResetHistory();
			const auto& previous = valid ? *history : next;
			next.layer = history ? history->layer ^ 1u : 0u;
			constants.previousViewProjection = previous.viewProjection;
			constants.previousEye = previous.eye;
			constants.previousAdjust = previous.adjust;
			constants.origin = next.origin;
			constants.previousOrigin = previous.origin;
			constants.historyValid = valid;
			constants.reuseScreen = valid && previous.frame + 1u == next.frame &&
			                        previous.revision == next.revision && previous.alphaRevision == next.alphaRevision;
			constants.signalCurrent = kDirectSignalLayer + next.layer;
			constants.signalPrevious = kDirectSignalLayer + (next.layer ^ 1u);
			constants.guideCurrent = kDirectGuideLayer + next.layer;
			constants.guidePrevious = kDirectGuideLayer + (next.layer ^ 1u);
			history = next;
			return constants;
		}

		void BindHits(Submission& slot, Constants& constants, const DX12::DirectLightingSettings& settings)
		{
			const auto& scene = *slot.receiver->scene;
			const auto geometry = scene.illumination;
			const auto* moving = slot.receiver->characters.get();
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			if (geometry) {
				constants.staticCount = uint32_t(scene.inputs->geometry.size());
				constants.staticTextures = uint32_t(geometry->paths.size());
			}
			if (settings.colouredShadows)
				constants.glass = (geometry && scene.inputs->translucent ? kDirectStaticGlass : 0u) | (moving && moving->HasTranslucent() ? kDirectMovingGlass : 0u);
			const auto surfaces = moving && (moving->HasCutout() || moving->HasTranslucent()) ? std::span(moving->surfaces) : std::span<const CharacterSurface>{};
			constants.movingCount = uint32_t(surfaces.size());
			const CD3DX12_CPU_DESCRIPTOR_HANDLE pages(slot.heap->GetCPUDescriptorHandleForHeapStart(), kViews,
				device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
			const auto dynamic = slot.hits.BindGeometry(device, pages, geometry, surfaces, false, true)->GetGPUVirtualAddress();
			const auto& cutouts = *slot.receiver->cutouts;
			auto* tiles = atlas.Update(device, list, slot.hits, scene.scope, geometry, *cutouts.textures);
			list->SetComputeRootShaderResourceView(StaticHits, geometry ? geometry->directory->GetGPUVirtualAddress() : dynamic);
			list->SetComputeRootShaderResourceView(MovingHits, dynamic);
			cutouts.Bind(list, StaticAlpha, dynamic);
			list->SetComputeRootShaderResourceView(Tiles, tiles->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Materials, slot.hits.materials->GetGPUVirtualAddress());
		}

		void MeasureLamps(Submission& slot, uint32_t count)
		{
			auto* list = slot.list.get();
			list->SetComputeRootShaderResourceView(Lamps, slot.lights->GetGPUVirtualAddress());
			if (!count)
				return;
			const auto bytes = slot.lights->GetDesc().Width;
			if (!slot.measured || slot.measured->GetDesc().Width < bytes)
				slot.measured = Util::CreateNativeResource(backend.d3d12Device.get(), D3D12_HEAP_TYPE_DEFAULT,
					CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), D3D12_RESOURCE_STATE_COMMON, L"DirectLighting::MeasuredLamps");
			auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(slot.measured.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			list->ResourceBarrier(1, &barrier);
			list->SetComputeRootUnorderedAccessView(MeasuredLamps, slot.measured->GetGPUVirtualAddress());
			list->SetPipelineState(program.direct[Measure].get());
			list->Dispatch(count, 1, 1);
			barrier = CD3DX12_RESOURCE_BARRIER::Transition(slot.measured.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			list->ResourceBarrier(1, &barrier);
			list->SetComputeRootShaderResourceView(Lamps, slot.measured->GetGPUVirtualAddress());
			clearances.lamps = slot.measured;
		}

		void Record(Submission& slot, const DX12::DirectLightingSettings& settings)
		{
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			const auto& receiver = *slot.receiver;
			auto constants = BuildConstants(slot, settings);
			WriteViews(slot, PackLights(slot, constants, settings));
			ID3D12DescriptorHeap* heaps[]{ slot.heap.get() };
			list->SetDescriptorHeaps(1, heaps);
			list->SetComputeRootSignature(program.root.get());
			BindHits(slot, constants, settings);
			auto* inputs = HitUpload::Reserve(slot.constants, device, sizeof(constants), L"DirectLighting::Constants");
			Util::WriteNativeUpload(inputs, &constants, sizeof(constants));
			const auto scene = receiver.scene->acceleration->GetGPUVirtualAddress();
			list->SetComputeRootShaderResourceView(StaticScene, scene);
			list->SetComputeRootShaderResourceView(MovingScene, receiver.characters ? receiver.characters->acceleration->GetGPUVirtualAddress() : scene);
			list->SetComputeRootDescriptorTable(Views, slot.heap->GetGPUDescriptorHandleForHeapStart());
			list->SetComputeRootConstantBufferView(Inputs, inputs->GetGPUVirtualAddress());
			MeasureLamps(slot, constants.lightCount);

			auto& targets = *slot.targets;
			D3D12_RESOURCE_BARRIER outputs[]{
				CD3DX12_RESOURCE_BARRIER::Transition(targets.screen->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				CD3DX12_RESOURCE_BARRIER::Transition(targets.volume->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			list->ResourceBarrier(UINT(std::size(outputs)), outputs);
			list->SetPipelineState(program.direct[World].get());
			list->Dispatch(kDirectVolumeGroups, kDirectVolumeGroups, kDirectVolumeGroups * kDirectVolumeCascades);
			const D3D12_RESOURCE_BARRIER written[]{
				CD3DX12_RESOURCE_BARRIER::UAV(targets.work.get()),
				CD3DX12_RESOURCE_BARRIER::UAV(targets.packed.get())
			};
			const auto screen = [&](Kernel kernel) {
				list->ResourceBarrier(UINT(std::size(written)), written);
				list->SetPipelineState(program.direct[kernel].get());
				list->Dispatch(Groups(targets.width), Groups(targets.height), 1);
			};
			const auto filter = [&](FilterPass pass) {
				list->SetComputeRoot32BitConstants(Filter, sizeof(pass) / sizeof(uint32_t), &pass, 0);
				screen(Denoise);
			};
			screen(Trace);
			const bool reconstruct = settings.mode != DX12::ReconstructionMode::Off;
			const bool performance = settings.mode == DX12::ReconstructionMode::Performance;
			uint32_t source = kDirectScratchLayer;
			if (reconstruct && settings.filter.historyFrames && settings.filter.historyWeight > 0.f) {
				screen(performance ? AccumulateSparse : Accumulate);
				source = settings.filter.historyFrames == 1 ? kDirectSecondScratch : constants.signalCurrent;
			}
			if (reconstruct && settings.filter.spatialStrength > 0.f) {
				const size_t count = kFilterSteps.size() - size_t(performance);
				for (size_t i = 0; i < count; ++i) {
					const auto scratch = source == kDirectScratchLayer ? kDirectSecondScratch : kDirectScratchLayer;
					const auto target = i + 1 == count ? kFilterToScreen : scratch;
					filter({ source, target, kFilterSteps[i] });
					source = target;
				}
			} else {
				filter({ source, kFilterToScreen, 0 });
			}
			for (auto& barrier : outputs)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(UINT(std::size(outputs)), outputs);
			DX::ThrowIfFailed(list->Close());
		}

		void Execute(Submission& slot)
		{
			auto* context = backend.d3d11Context.get();
			auto* queue = backend.commandQueue.get();
			DX::ThrowIfFailed(context->Signal(captured.fence11.get(), captured.Next()));
			context->Flush();
			WaitForProducer(queue, slot.receiver->scene->producerFence.get(), slot.receiver->scene->producerValue);
			if (const auto& moving = slot.receiver->characters)
				WaitForProducer(queue, moving->readyFence.get(), moving->readyValue);
			WaitForProducer(queue, captured.fence12.get(), captured.value);
			ID3D12CommandList* lists[]{ slot.list.get() };
			queue->ExecuteCommandLists(1, lists);
			lastSubmission = kUntrackedFenceValue;
			DX::ThrowIfFailed(queue->Signal(traced.fence12.get(), traced.Next()));
			lastSubmission = slot.completion = traced.value;
			DX::ThrowIfFailed(context->Wait(traced.fence11.get(), lastSubmission));
		}
	};

	DirectLightingPass::~DirectLightingPass()
	{
		Reset();
	}

	void DirectLightingPass::Reset()
	{
		replacement.Stop();
		unshadowed = nullptr;
		unshadowedFailed = false;
		failed = false;
		tracedFrame = UINT32_MAX;
		if (auto held = std::move(resources)) {
			auto device = held->backend.d3d12Device;
			auto dependency = FencePoint(held->traced.fence12.get(), held->lastSubmission);
			RetireAfterFences(std::move(held), std::move(device), { std::move(dependency) });
		}
	}

	void DirectLightingPass::RetireCompleted()
	{
		if (!resources)
			return;
		if (const auto completed = resources->traced.fence12->GetCompletedValue(); completed != UINT64_MAX)
			resources->RetireCompleted(completed);
	}

	bool DirectLightingPass::Submit(const GraphicsBackend& backend, const std::shared_ptr<const ShadowMaskFrame>& receiver)
	{
		if (failed || !receiver || !receiver->scene || !receiver->scene->acceleration || !receiver->receiverDepth ||
			!receiver->cutouts || !receiver->width || !receiver->height)
			return false;
		const auto settings = globals::features::dx12Control.GetIlluminationSettings().direct;
		if (!settings.enabled || !settings.shadows)
			return false;
		EndUnshadowed();
		CS_GPU_PASS("DirectLighting::Trace");
		try {
			if (!resources)
				resources = std::make_shared<Resources>(backend);
			auto* slot = resources->Begin(receiver->width, receiver->height);
			if (!slot)
				return false;
			slot->receiver = receiver;
			resources->Record(*slot, settings);
			resources->Execute(*slot);
			tracedFrame = receiver->frame;
			replacement.Deliver(receiver->frame);
			return true;
		} catch (const std::exception& error) {
			logger::error("[Direct Lighting] {}. Shadow maps return until the next reset.", error.what());
			failed = true;
			replacement.Stop();
			return false;
		}
	}

	void DirectLightingPass::SubmitUnshadowed(uint32_t frame)
	{
		if (resources || failed)
			Reset();
		auto* device = globals::d3d::device;
		if (!device || unshadowedFailed) {
			replacement.Stop();
			return;
		}
		replacement.Deliver(frame);
		const float fill = globals::features::dx12Control.AuthoredFill();
		if (unshadowed && unshadowedFill == fill)
			return;
		try {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.ArraySize = kDirectUnshadowedSlices;
			desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			const float4 options{ 0.f, 0.f, fill, 1.f };
			std::array<D3D11_SUBRESOURCE_DATA, kDirectUnshadowedSlices> data{};
			data.fill({ &options, sizeof(options), 0 });
			winrt::com_ptr<ID3D11Texture2D> texture;
			DX::ThrowIfFailed(device->CreateTexture2D(&desc, data.data(), texture.put()));
			Util::SetResourceName(texture.get(), "DirectLighting::Unshadowed");
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, view.put()));
			Util::SetResourceName(view.get(), "DirectLighting::Unshadowed SRV");
			unshadowed = std::move(view);
			unshadowedFill = fill;
		} catch (const std::exception& error) {
			logger::error("[Direct Lighting] Cannot bind unshadowed lighting: {}. Shadow maps return until the next reset.", error.what());
			unshadowedFailed = true;
			replacement.Stop();
		}
	}

	void DirectLightingPass::EndUnshadowed()
	{
		if (unshadowed || unshadowedFailed)
			Reset();
	}

	LampClearances DirectLightingPass::Clearances(uint32_t frame) const
	{
		return resources && tracedFrame == frame ? resources->clearances : LampClearances{};
	}

	ID3D11ShaderResourceView* DirectLightingPass::VolumeView(uint32_t frame) const
	{
		if (!replacement.Active(frame))
			return nullptr;
		if (unshadowed)
			return unshadowed.get();
		return resources && resources->current ? resources->current->volume->srv : nullptr;
	}

	void DirectLightingPass::Bind(uint32_t frame)
	{
		auto* context = globals::d3d::context;
		auto* volume = VolumeView(frame);
		ID3D11ShaderResourceView* views[]{ volume && resources && tracedFrame == frame ? resources->current->screen->srv : nullptr, volume };
		static_assert(DIRECT_LIGHTING_VOLUME_SLOT == DIRECT_LIGHTING_SCREEN_SLOT + 1);
		context->PSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
		BindCompute(context, frame);
	}

	void DirectLightingPass::BindCompute(ID3D11DeviceContext* context, uint32_t frame) const
	{
		ID3D11ShaderResourceView* views[]{ nullptr, VolumeView(frame) };
		context->CSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
	}

	void DirectLightingPass::BindPixel(ID3D11DeviceContext* context, uint32_t frame) const
	{
		ID3D11ShaderResourceView* views[]{ nullptr, VolumeView(frame) };
		context->PSSetShaderResources(DIRECT_LIGHTING_SCREEN_SLOT, UINT(std::size(views)), views);
	}
}
