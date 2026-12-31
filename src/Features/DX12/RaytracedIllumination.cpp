#include "RaytracedIllumination.h"

#include "../../../package/Shaders/Common/ForwardIllumination.hlsli"
#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "../InteriorSun.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightRenderer.h"
#include "Buffer.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "Globals.h"
#include "GpuPass.h"
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "IlluminationAtlas.h"
#include "IlluminationBins.h"
#include "IlluminationCapture.h"
#include "IlluminationDenoise.h"
#include "IlluminationGeometry.h"
#include "IlluminationLights.h"
#include "DX12NativeShadowTrace.h"
#include "NativeShaders.h"
#include "IlluminationPipeline.h"
#include "IlluminationRecurrent.h"
#include "IlluminationSettings.h"
#include "IlluminationShorePolicy.h"
#include "IlluminationTelemetry.h"
#include "IlluminationWater.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "State.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/D3D.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <vector>

namespace DX12Native
{
	namespace
	{
		constexpr UINT kWaterReflectionSlot = 30;
		constexpr UINT kWaterAreaSlot = 0;
		constexpr UINT kReceiverCameraSlot = 3;

		struct ReceiverCamera
		{
			Matrix inverseViewProjection, view;
			Matrix currentClip, previousClip, inverseProjection;
			float4 adjust, previousAdjust, eye;
			std::array<uint32_t, kWaterTileCount> waterTiles{};
		};
		constexpr UINT kCommandSlots = 4;
		constexpr UINT kInputCount = 2, kOutputCount = 3;
		enum RootSlot : UINT
		{
			StaticScene,
			MovingScene,
			Textures,
			Atlas,
			StaticHits,
			MovingHits,
			Materials,
			Lights,
			Camera,
			StaticAlpha,
			MovingAlpha,
			CoarseLights,
			TraceCounters,
			PrimaryRecords,
			MaterialPolicy,
			MaterialCamera,
			MaterialTargets,
			RootCount
		};

		struct TraceConstants
		{
			Matrix viewProjection, inverseViewProjection;
			float4 adjust;
			float3 eye;
			uint32_t sunMode;
			DX12Native::CasterBounds::Packed bounds;
			uint32_t width, height, stamp, frame;
			uint32_t flags, staticCount, movingCount, staticTextures;
			float giStrength, reflectionStrength, giDistance, reflectionDistance;
			float maxRoughness;
			uint32_t lightCount, checkerMask, quarterMask;
		};
		static_assert(sizeof(TraceConstants) == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		static_assert(offsetof(TraceConstants, checkerMask) == 248);
		constexpr UINT kGeometryStart = kInputCount + kOutputCount + 1;
		constexpr UINT kMaterialStart = kGeometryStart + kHitGeometrySlots;
		constexpr UINT kMaterialViews = 3;

		constexpr uint32_t TargetChannels(uint32_t active)
		{
			// GI already reserves the diffuse surface that carries AO in alpha.
			return (active & kHitGI) ? active & ~kHitAO : active;
		}

		struct Targets
		{
			UINT width, height;
			std::unique_ptr<WrappedResource> receivers, cache, diffuse, specular;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			IlluminationRecurrent recurrent;
			IlluminationDenoise denoise;
			IlluminationOutputs outputs;
			winrt::com_ptr<ID3D12Resource> distances;
			DX12::IlluminationSettings lastSettings;
			uint32_t reconstructed = 0;
			uint32_t scope = 0;
			uint32_t guideRetry = 0;
			uint32_t retryDelay = 0;
			bool resetHistory = false;
			bool requestedGuides = false;
			bool physical = false;
			bool requestedMaterials = false;
			uint32_t channels = 0;

			Targets(const GraphicsBackend& backend, UINT w, UINT h, bool guides, uint32_t active, bool materials) :
				width(w), height(h), requestedGuides(guides), requestedMaterials(materials), channels(active)
			{
				auto* device = backend.d3d12Device.get();
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = w;
				desc.Height = h;
				desc.MipLevels = desc.SampleDesc.Count = 1;
				desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				if (guides) {
					D3D12_FEATURE_DATA_FORMAT_SUPPORT format{ desc.Format };
					DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)));
					if (!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
						throw std::runtime_error("RGBA16F UAV loads are unavailable");
				}
				UINT layers = guides ? kIlluminationRRInputLayers : kIlluminationInputLayers;
				const bool bounce = (active & (kHitGI | kHitAO)) != 0;
				const bool reflect = (active & kHitReflection) != 0;
				const bool radiance = materials || (active & (kHitGI | kHitReflection)) != 0;
				const uint64_t pixelBytes = 8 * (layers + uint32_t(bounce) + uint32_t(reflect) + uint32_t(guides));
				constexpr uint64_t kCacheBytes = sizeof(uint32_t) * kIlluminationCacheLayers * kIlluminationCacheSide * kMaterialCacheHeight;
				const auto budget = VideoMemoryBudget::Query(device, 0).effectiveBytes;
				const auto required = pixelBytes * w * h + (radiance ? kCacheBytes : 0);
				physical = materials && required + sizeof(uint16_t) * 4ull * (kIlluminationMaterialLayers - layers) * w * h <= budget;
				if (physical)
					layers = kIlluminationMaterialLayers;
				if (required > budget)
					throw std::runtime_error("insufficient local memory for illumination surfaces");
				// Keep a valid descriptor for inactive outputs without reserving a full image.
				const auto wrap = [&](UINT count, const char* name, bool enabled = true) {
					auto surface = desc;
					surface.ArraySize = count;
					if (!enabled)
						surface.Width = surface.Height = 1;
					return std::make_unique<WrappedResource>(surface, backend.d3d11Device.get(), device, name);
				};
				receivers = wrap(layers, "RaytracedIllumination::Receivers");
				diffuse = wrap(1, "RaytracedIllumination::Diffuse", bounce);
				specular = wrap(1, "RaytracedIllumination::Specular", reflect);
				if (guides) {
					const auto distanceDesc = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					distances = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, distanceDesc,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::HitDistances");
				}
				desc.Width = kIlluminationCacheSide;
				desc.Height = kMaterialCacheHeight;
				desc.Format = DXGI_FORMAT_R32_UINT;
				cache = wrap(kIlluminationCacheLayers, "RaytracedIllumination::RadianceCache", radiance);

				const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kInputCount + kOutputCount, D3D12_DESCRIPTOR_HEAP_FLAG_NONE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::Descriptors");
				auto handle = heap->GetCPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
				for (auto* input : { receivers.get(), cache.get() }) {
					device->CreateShaderResourceView(input->resource.get(), nullptr, handle);
					handle.ptr += step;
				}
				for (auto* output : { diffuse.get(), specular.get() }) {
					device->CreateUnorderedAccessView(output->resource.get(), nullptr, nullptr, handle);
					handle.ptr += step;
				}
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				device->CreateUnorderedAccessView(distances.get(), nullptr, &view, handle);
			}

			UINT Groups(UINT axis) const
			{
				return (axis + kIlluminationGroup - 1) / kIlluminationGroup;
			}
		};

		struct Submission
		{
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<const CharacterCasterFrame> moving;
			std::shared_ptr<Targets> targets;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList4> list;
			HitUpload upload;
			IlluminationBins bins;
			IlluminationTelemetry telemetry;
			std::shared_ptr<const CutoutSet> cutouts;
			LampClearances clearances;
			std::shared_ptr<void> recurrent, filter;
			std::shared_ptr<const ShadowMaskFrame> primary;
			winrt::com_ptr<ID3D12Resource> materialCamera;
			globals::FrameBuffer camera{};
			D3D12_GPU_VIRTUAL_ADDRESS secondaryScene = 0;
			uint64_t completion = 0;
		};

		winrt::com_ptr<ID3D12PipelineState> CreateMaterialPipeline(ID3D12Device* device, ID3D12RootSignature* root)
		{
			D3D12_FEATURE_DATA_FORMAT_SUPPORT format{ DXGI_FORMAT_R16G16B16A16_FLOAT };
			if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format))) ||
				!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
				return {};
			try {
				winrt::com_ptr<ID3D12PipelineState> pipeline;
				const auto code = Shaders::kMaterials.Read();
				D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
				desc.pRootSignature = root;
				desc.CS = { code.data(), code.size() };
				DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pipeline.put())));
				pipeline->SetName(L"RaytracedIllumination::Materials");
				return pipeline;
			} catch (...) {
				logger::warn("[Raytraced Illumination] Using the raster material adapter: {}", Util::DescribeCurrentD3DException());
				return {};
			}
		}

		winrt::com_ptr<ID3D12RootSignature> CreateIndirectRoot(ID3D12Device* device)
		{
			winrt::com_ptr<ID3D12RootSignature> root;
			CD3DX12_DESCRIPTOR_RANGE ranges[4]{};
			ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputCount, 2);
			ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputCount, 0);
			ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 9);
			ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kHitGeometrySlots, 0, 1);
			CD3DX12_ROOT_PARAMETER params[RootCount]{};
			params[StaticScene].InitAsShaderResourceView(0);
			params[MovingScene].InitAsShaderResourceView(1);
			params[Textures].InitAsDescriptorTable(UINT(std::size(ranges)), ranges);
			for (UINT index = Atlas; index <= Lights; ++index)
				params[index].InitAsShaderResourceView(4 + index - Atlas);
			params[Camera].InitAsConstantBufferView(0);
			params[StaticAlpha].InitAsShaderResourceView(2, 2);
			params[MovingAlpha].InitAsShaderResourceView(3, 2);
			params[CoarseLights].InitAsShaderResourceView(10);
			params[TraceCounters].InitAsUnorderedAccessView(3);
			params[PrimaryRecords].InitAsShaderResourceView(11);
			params[MaterialPolicy].InitAsConstants(4, 1);
			params[MaterialCamera].InitAsConstantBufferView(2);
			CD3DX12_DESCRIPTOR_RANGE materialRanges[2]{};
			materialRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 4);
			materialRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 12);
			params[MaterialTargets].InitAsDescriptorTable(UINT(std::size(materialRanges)), materialRanges);
			const CD3DX12_ROOT_SIGNATURE_DESC signature(RootCount, params);
			winrt::com_ptr<ID3DBlob> serialized, errors;
			DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
			const auto* data = serialized->GetBufferPointer();
			const auto bytes = serialized->GetBufferSize();
			DX::ThrowIfFailed(device->CreateRootSignature(0, data, bytes, IID_PPV_ARGS(root.put())));
			root->SetName(L"RaytracedIllumination::Root");
			return root;
		}
	}

	Startup::Program Startup::BuildIndirect(ID3D12Device* device, bool)
	{
		Program program;
		program.root = CreateIndirectRoot(device);
		program.pipeline = CreateMaterialPipeline(device, program.root.get());
		program.rays.Create(device, program.root.get(), IlluminationPipeline::Program::Indirect);
		return program;
	}

	struct IlluminationPass::Resources
	{
		GraphicsBackend backend;
		winrt::com_ptr<ID3D11ComputeShader> prepare;
		winrt::com_ptr<ID3D12RootSignature> root;
		SharedFence captured, traced;
		IlluminationAtlas atlas;
		IlluminationPipeline rayPipeline;
		winrt::com_ptr<ID3D12PipelineState> materialPipeline;
		IlluminationWater water;
		std::unique_ptr<ConstantBuffer> primaryCamera;
		std::array<Submission, kCommandSlots> submissions{};
		std::vector<HitLight> lights;
		std::shared_ptr<Targets> current;
		uint64_t lastSubmission = 0;

		explicit Resources(const GraphicsBackend& requested) :
			backend(requested)
		{
			auto* device = backend.d3d12Device.get();
			auto* raster = backend.d3d11Device.get();
			auto program = Startup::Acquire(device, Startup::Stage::Indirect);
			if (program.root) {
				root = std::move(program.root);
				materialPipeline = std::move(program.pipeline);
			} else {
				root = CreateIndirectRoot(device);
				materialPipeline = CreateMaterialPipeline(device, root.get());
			}
			rayPipeline = std::move(program.rays);
			captured.Create(device, raster, "RaytracedIllumination::Captured");
			traced.Create(device, raster, "RaytracedIllumination::Traced");
		}

		void RetireCompleted(uint64_t completed)
		{
			for (auto& slot : submissions) {
				if (!slot.completion || slot.completion > completed)
					continue;
				slot.telemetry.Collect();
				slot.scene.reset();
				slot.primary.reset();
				slot.moving.reset();
				slot.recurrent.reset();
				slot.filter.reset();
				slot.targets.reset();
				slot.upload.clusters.reset();
				slot.cutouts.reset();
				slot.clearances = {};
				slot.completion = 0;
			}
		}

		Submission* Begin(UINT width, UINT height, bool guides, uint32_t active, bool materials)
		{
			active = TargetChannels(active);
			if ((active && !rayPipeline.Ready(backend.d3d12Device, root)) || !prepare || (!active && !materialPipeline))
				return nullptr;

			const auto completed = traced.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("illumination device removed");
			RetireCompleted(completed);
			const auto available = std::ranges::find(submissions, 0u, &Submission::completion);
			TracyPlot("DX12.Illumination.SlotMiss", int64_t(available == submissions.end()));
			if (available == submissions.end())
				return nullptr;
			const bool retry = guides && current && !current->distances && current->guideRetry && --current->guideRetry == 0;
			if (!current || current->width != width || current->height != height || current->requestedGuides != guides || current->channels != active || current->requestedMaterials != materials || retry) {
				try {
					current = std::make_shared<Targets>(backend, width, height, guides, active, materials);
				} catch (const std::exception& error) {
					if (!guides)
						throw;
					logger::warn("[Raytraced Illumination] Reconstruction guides unavailable: {}. Using spatial resolve.", error.what());
					if (!current || current->width != width || current->height != height || current->channels != active || current->requestedMaterials != materials)
						current = std::make_shared<Targets>(backend, width, height, false, active, materials);
					constexpr uint32_t kGuideRetryFrames = 240;
					constexpr uint32_t kMaxRetryFrames = 8 * kGuideRetryFrames;
					current->requestedGuides = true;
					current->retryDelay = retry ? std::min(kMaxRetryFrames, 2u * current->retryDelay) : kGuideRetryFrames;
					// RGBA16F typed loads are a device property. A later frame cannot enable them.
					current->guideRetry = materialPipeline ? current->retryDelay : 0u;
				}
			}
			auto& slot = *available;
			slot.targets = current;
			if (slot.list) {
				DX::ThrowIfFailed(slot.allocator->Reset());
				DX::ThrowIfFailed(slot.list->Reset(slot.allocator.get(), nullptr));
			} else {
				const auto type = backend.commandQueue->GetDesc().Type;
				auto* device = backend.d3d12Device.get();
				DX::ThrowIfFailed(device->CreateCommandAllocator(type, IID_PPV_ARGS(slot.allocator.put())));
				slot.allocator->SetName(L"RaytracedIllumination::Allocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, type, slot.allocator.get(), nullptr, IID_PPV_ARGS(slot.list.put())));
				slot.list->SetName(L"RaytracedIllumination::Commands");
			}
			return &slot;
		}

		void Capture(const IlluminationInputs& inputs, const TopLevel& scene, bool traceWater, Submission& slot)
		{
			CS_GPU_PASS("RaytracedIllumination::Prepare");
			auto* context = backend.d3d11Context.get();
			const auto scope = scene.scope;
			// Cache entries age out in twelve frames. Streaming one mesh must not invalidate the entire room.
			current->resetHistory = current->scope != scope || globals::state->ShouldResetHistory();
			if (current->resetHistory) {
				const UINT zero[4]{};
				context->ClearUnorderedAccessViewUint(current->cache->uav, zero);
				current->scope = scope;
			}
			ID3D11ShaderResourceView* sources[]{ inputs.main, inputs.normalGloss, inputs.reflectance, inputs.receiverDepth,
				inputs.controls, inputs.motion, inputs.albedo, inputs.masks, inputs.masks2, inputs.specular };
			ID3D11UnorderedAccessView* outputs[]{ current->receivers->uav, current->cache->uav };
			globals::state->BindSharedDataCS(context);
			if (!primaryCamera)
				primaryCamera = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ReceiverCamera>(), "RaytracedIllumination::ReceiverCamera");
			const auto& camera = *inputs.camera;
			const auto& inverse = camera.CameraViewInverse;
			ReceiverCamera receiver{ camera.CameraViewProjInverse, camera.CameraView,
				camera.CameraViewProjUnjittered, camera.CameraPreviousViewProjUnjittered, camera.CameraProjUnjitteredInverse,
				camera.CameraPosAdjust, camera.CameraPreviousPosAdjust,
				{ inverse.m[0][3], inverse.m[1][3], inverse.m[2][3], materialPipeline ? 1.f : 0.f } };
			ID3D11Buffer* areas = water.Get(scope, globals::state->frameCount, current->resetHistory, traceWater, camera.CameraPosAdjust);
			water.Bin(camera, receiver.waterTiles);
			if (materialPipeline) {
				auto* upload = HitUpload::Reserve(slot.materialCamera, backend.d3d12Device.get(), sizeof(receiver), L"RaytracedIllumination::MaterialCamera");
				Util::WriteNativeUpload(upload, &receiver, sizeof(receiver));
			}
			primaryCamera->Update(receiver);
			auto* snapshot = primaryCamera->CB();
			context->CSSetConstantBuffers(kReceiverCameraSlot, 1, &snapshot);
			ID3D11Buffer* shores = globals::features::dx12Control.ShorePlacements();
			context->CSSetConstantBuffers(kWaterAreaSlot, 1, &areas);
			context->CSSetConstantBuffers(DX12::kShoreSlot, 1, &shores);
			context->CSSetShaderResources(0, UINT(std::size(sources)), sources);
			const auto frame = globals::game::graphicsState->GetFrameCount();
			inputs.visibility->BindCompute(context, frame, true);
			context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
			context->CSSetShader(prepare.get(), nullptr, 0);
			context->Dispatch(current->Groups(current->width), current->Groups(current->height), 1);
			snapshot = nullptr;
			context->CSSetConstantBuffers(kReceiverCameraSlot, 1, &snapshot);
			areas = nullptr;
			shores = nullptr;
			context->CSSetConstantBuffers(kWaterAreaSlot, 1, &areas);
			context->CSSetConstantBuffers(DX12::kShoreSlot, 1, &shores);
			std::ranges::fill(sources, nullptr);
			std::ranges::fill(outputs, nullptr);
			context->CSSetShaderResources(0, UINT(std::size(sources)), sources);
			context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
			inputs.visibility->BindCompute(context, frame);
			DX::ThrowIfFailed(context->Signal(captured.fence11.get(), captured.Next()));
			context->Flush();
		}

		bool BindLights(Submission& slot, TraceConstants& constants, D3D12_CPU_DESCRIPTOR_HANDLE handle, bool shade, const DX12::DirectLightingSettings& direct)
		{
			auto* device = backend.d3d12Device.get();
			const auto frame = shade ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
			const auto inventory = shade ? NativeLLF::GetRenderer().DirectInventory(frame) : nullptr;
			lights.clear();
			ClusterResource cluster;
			bool reuse = false;
			if (inventory && inventory->scope == slot.scene->scope && !inventory->sources.empty()) {
				const auto& renderer = NativeLLF::GetRenderer();
				cluster = renderer.GetCompletedClusterResource(*inventory);
				if (!cluster.owner || !cluster.resource || !cluster.size[0] ||
					!(cluster.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
					cluster = {};
				if (cluster.resource)
					constants.flags |= kHitClusters;
				const auto count = TracedLampCount(inventory->sources.size(), inventory->raster.size());
				const bool coarse = !cluster.resource && count > kClusterDirectIndices;
				if (coarse || cluster.extraCount)
					constants.flags |= kHitCoarseGrid;
				if (cluster.extraCount)
					slot.bins.Patch(device, std::span(cluster.extra).first(cluster.extraCount));
				constants.lightCount = uint32_t(count);
				reuse = (constants.flags & kHitTracedLamps) && slot.clearances.inventory == inventory &&
					slot.clearances.lamps && slot.clearances.count == count && (!coarse || slot.clearances.coarse);
				if (!reuse) {
					lights.reserve(count);
					for (size_t i = 0; i < count; ++i) {
						const auto& source = inventory->sources[i];
						const float gain = renderer.EmissionGain(frame, inventory->revision, i);
						if (source.spot && !source.projectionValid)
							lights.emplace_back();
						else
							lights.push_back(constants.flags & kHitTracedLamps ? PackDirectLight(source, inventory->raster[i], direct, gain) : PackHitLight(source, inventory->raster[i], gain));
					}
					if (coarse)
						slot.bins.Update(device, lights);
				}
			}
			if (!reuse) {
				slot.clearances = {};
				const auto bytes = lights.size() * sizeof(HitLight);
				auto* data = HitUpload::Reserve(slot.upload.lights, device, bytes, L"RaytracedIllumination::Lights");
				if (bytes)
					Util::WriteNativeUpload(data, lights.data(), bytes);
			}
			TracyPlot("DX12.Illumination.LampReuse", int64_t(reuse));
			[[maybe_unused]] const int64_t mode = cluster.extraCount ? kPatchedClusters : cluster.resource ? 1u : (constants.flags & kHitCoarseGrid) ? kCoarseClusters : 0u;
			TracyPlot("DX12.Illumination.ClusterMode", int64_t(mode));
			TracyPlot("DX12.GI.ClusterMode", int64_t((constants.flags & kHitGI) && (constants.flags & kHitOffscreenGI) ? mode : -1));
			TracyPlot("DX12.Reflections.ClusterMode", int64_t((constants.flags & kHitReflection) && (constants.flags & kHitOffscreenReflection) ? mode : -1));

			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_UINT;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(cluster.resource, &view, handle);
			slot.upload.clusters = std::move(cluster.owner);
			return inventory && inventory->scope == slot.scene->scope && (inventory->sources.empty() || constants.lightCount);
		}

		void BindHitData(Submission& slot, TraceConstants& constants, const DX12::IlluminationSettings& settings, const DX12::IlluminationPlan& plan)
		{
			ZoneScopedN("DX12::Illumination::HitData");
			auto* device = backend.d3d12Device.get();
			auto* list = slot.list.get();
			auto& upload = slot.upload;
			const bool reflection = (plan.active & kHitReflection) != 0;
			const bool shade = (settings.TraceGI() && settings.offscreenGI) || (reflection && settings.offscreenReflections);
			const bool native = materialPipeline && slot.targets->physical && slot.primary->materialHits;
			const bool materials = native || shade;
			const bool hitData = materials || (plan.active && slot.scene->inputs->illuminationCutouts);
			const bool tracedLamps = globals::features::dx12Control.ReplacesShadowMaps();
			const bool exterior = globals::game::tes && !globals::game::tes->interiorCell;
			if (settings.TraceSecondaryShadows() && settings.direct.dominantLight)
				constants.sunMode = exterior ? kSecondarySunExterior : kSecondarySunInterior;
			constants.flags = plan.active | (settings.OcclusionFlags() & ~(kHitScreenAO | kHitRayAO)) | (reflection && settings.TraceWater() ? kHitWater : 0) |
			                  (settings.offscreenGI ? kHitOffscreenGI : 0) |
			                  (settings.offscreenReflections ? kHitOffscreenReflection : 0) |
			                  (settings.TraceSecondaryShadows() ? kHitShadows : 0) |
			                  (slot.moving ? kHitMoving : 0) |
			                  (tracedLamps ? kHitTracedLamps : 0) |
			                  (tracedLamps && settings.TraceSecondaryShadows() && settings.direct.colouredShadows && (slot.scene->inputs->translucent || (slot.moving && slot.moving->HasTranslucent())) ? kHitTranslucent : 0) |
			                  (tracedLamps && settings.direct.glowLamps ? kHitGlowLamps : 0) |
			                  (tracedLamps && constants.sunMode == kSecondarySunInterior && globals::features::interiorSun.SunNeedsWindow() ? kHitWindowSun : 0) |
			                  (slot.targets->distances ? kHitRecordDistances : 0);
			constants.checkerMask = plan.checker;
			constants.quarterMask = plan.quarter;
			constants.giStrength = settings.TraceGI() ? settings.giStrength : 0.f;
			constants.reflectionStrength = settings.reflectionStrength;
			constants.giDistance = settings.TraceGI() ? settings.giDistance : settings.aoRadius;
			constants.reflectionDistance = settings.reflectionDistance;
			constants.maxRoughness = settings.maxRoughness;
			const auto geometry = hitData ? slot.scene->illumination : nullptr;
			const auto* moving = materials || (slot.moving && slot.moving->HasCutout()) ? slot.moving.get() : nullptr;

			constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			if (!upload.heap) {
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, kMaterialStart + kMaterialViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(upload.heap.put())));
				upload.heap->SetName(L"RaytracedIllumination::SubmissionDescriptors");
			}
			const auto step = device->GetDescriptorHandleIncrementSize(type);
			const auto begin = upload.heap->GetCPUDescriptorHandleForHeapStart();
			device->CopyDescriptorsSimple(kInputCount + kOutputCount, begin, slot.targets->heap->GetCPUDescriptorHandleForHeapStart(), type);
			const bool hasLights = BindLights(slot, constants, CD3DX12_CPU_DESCRIPTOR_HANDLE(begin, kGeometryStart - 1, step), shade || (native && settings.direct.enabled), settings.direct);

			constants.staticCount = geometry ? uint32_t(slot.scene->inputs->geometry.size()) : 0;
			constants.staticTextures = geometry ? uint32_t(geometry->paths.size()) : 0;
			constants.movingCount = moving ? uint32_t(moving->surfaces.size()) : 0;
			const auto surfaces = moving ? std::span(moving->surfaces) : std::span<const CharacterSurface>{};
			auto* dynamic = upload.BindGeometry(device, CD3DX12_CPU_DESCRIPTOR_HANDLE(begin, kGeometryStart, step),
				geometry, surfaces, shade, !shade, native);
			auto* tiles = materials ? atlas.Update(device, list, upload, slot.scene->scope, geometry, *slot.cutouts->textures, &slot.camera, constants.height) : dynamic;
			ID3D12DescriptorHeap* heaps[]{ upload.heap.get() };
			list->SetDescriptorHeaps(1, heaps);
			const auto gpu = upload.heap->GetGPUDescriptorHandleForHeapStart();
			list->SetComputeRootDescriptorTable(Textures, gpu);
			const auto* primary = slot.primary.get();
			const uint32_t policy[]{ uint32_t(primary->materialHits != nullptr), uint32_t(native), uint32_t(hasLights && settings.direct.enabled), uint32_t(slot.targets->physical) };
			list->SetComputeRoot32BitConstants(MaterialPolicy, UINT(std::size(policy)), policy, 0);
			list->SetComputeRootShaderResourceView(PrimaryRecords, primary->materialHits ? primary->materialHits->GetGPUVirtualAddress() : dynamic->GetGPUVirtualAddress());
			TracyPlot("DX12.Illumination.PrimaryMaterials", int64_t(native));
			TracyPlot("DX12.Illumination.MaterialBudgetFallback", int64_t(slot.targets->requestedMaterials && !slot.targets->physical));
			auto cpu = CD3DX12_CPU_DESCRIPTOR_HANDLE(begin, kMaterialStart, step);
			device->CreateUnorderedAccessView(slot.targets->receivers->resource.get(), nullptr, nullptr, cpu);
			device->CreateUnorderedAccessView(slot.targets->cache->resource.get(), nullptr, nullptr, cpu.Offset(1, step));
			device->CreateShaderResourceView(primary->receiverDepth->resource.get(), nullptr, cpu.Offset(1, step));
			list->SetComputeRootDescriptorTable(MaterialTargets, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpu, kMaterialStart, step));
			if (materialPipeline)
				list->SetComputeRootConstantBufferView(MaterialCamera, slot.materialCamera->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Atlas, tiles->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(StaticHits, geometry ? geometry->directory->GetGPUVirtualAddress() : dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(MovingHits, dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Materials, materials ? upload.materials->GetGPUVirtualAddress() : dynamic->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(Lights, (slot.clearances.lamps ? slot.clearances.lamps : upload.lights)->GetGPUVirtualAddress());
			const auto& bins = slot.clearances.coarse && !(constants.flags & kHitClusters) ? *slot.clearances.coarse : slot.bins;
			list->SetComputeRootShaderResourceView(CoarseLights, (constants.flags & kHitCoarseGrid) ? bins.Address() : dynamic->GetGPUVirtualAddress());
			const CutoutSet empty{};
			(slot.cutouts ? *slot.cutouts : empty).Bind(list, StaticAlpha, dynamic->GetGPUVirtualAddress());
		}

		void Record(Submission& slot, const DX12::IlluminationSettings& settings, const DX12::IlluminationPlan& plan)
		{
			auto* list = slot.list.get();
			auto& targets = *slot.targets;
			const auto& frame = slot.camera;
			const auto& view = frame.CameraViewInverse;
			TraceConstants constants{
				frame.CameraViewProj, frame.CameraViewProjInverse, frame.CameraPosAdjust,
				{ view.m[0][3], view.m[1][3], view.m[2][3] }, kSecondarySunOff,
				slot.moving ? slot.moving->bounds.Pack() : CasterBounds::Packed{},
				targets.width, targets.height, globals::state->frameCount + 1u, globals::game::graphicsState->GetFrameCount()
			};
			const auto scene = slot.secondaryScene;
			list->SetComputeRootSignature(root.get());
			list->SetComputeRootShaderResourceView(StaticScene, scene);
			list->SetComputeRootShaderResourceView(MovingScene, slot.moving ? slot.moving->acceleration->GetGPUVirtualAddress() : scene);
			slot.telemetry.Prepare(backend);
			const bool telemetry = slot.telemetry.Start(list);
			BindHitData(slot, constants, settings, plan);
			list->SetComputeRootUnorderedAccessView(TraceCounters, slot.telemetry.counters->GetGPUVirtualAddress());
			if (telemetry)
				constants.flags |= kHitCounters;
			auto* camera = HitUpload::Reserve(slot.upload.camera, backend.d3d12Device.get(), sizeof(constants), L"RaytracedIllumination::Camera");
			Util::WriteNativeUpload(camera, &constants, sizeof(constants));
			const auto transition = [](const auto& texture, D3D12_RESOURCE_STATES state) {
				return CD3DX12_RESOURCE_BARRIER::Transition(texture->resource.get(), D3D12_RESOURCE_STATE_COMMON, state);
			};
			D3D12_RESOURCE_BARRIER barriers[]{
				transition(targets.receivers, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.cache, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				transition(targets.diffuse, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				transition(targets.specular, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			list->SetComputeRootConstantBufferView(Camera, camera->GetGPUVirtualAddress());
			const auto* primary = slot.primary.get();
			if (primary->materialHits) {
				const auto ready = CD3DX12_RESOURCE_BARRIER::Transition(primary->materialHits.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				list->ResourceBarrier(1, &ready);
			}
			D3D12_RESOURCE_BARRIER depth = transition(primary->receiverDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			list->ResourceBarrier(1, &depth);
			if (materialPipeline) {
				ZoneScopedN("DX12::Illumination::ResolveMaterials");
				D3D12_RESOURCE_BARRIER resolve[]{
					transition(targets.receivers, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
					transition(targets.cache, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				};
				list->ResourceBarrier(UINT(std::size(resolve)), resolve);
				list->SetPipelineState(materialPipeline.get());
				list->Dispatch(targets.Groups(targets.width), targets.Groups(targets.height), 1);
				barriers[0].Transition.StateBefore = barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			}
			list->ResourceBarrier(UINT(std::size(barriers)), barriers);
			slot.telemetry.AfterMaterials(list);
			if (plan.active)
				rayPipeline.Dispatch(list, targets.width, targets.height);
			slot.telemetry.AfterRays(list);
			std::swap(depth.Transition.StateBefore, depth.Transition.StateAfter);
			list->ResourceBarrier(1, &depth);
			if (primary->materialHits) {
				const auto release = CD3DX12_RESOURCE_BARRIER::Transition(primary->materialHits.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				list->ResourceBarrier(1, &release);
			}
			barriers[0].Transition.StateBefore = barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
			targets.outputs = { (plan.active & (kHitGI | kHitAO)) ? targets.diffuse->srv : nullptr,
				(plan.active & kHitReflection) ? targets.specular->srv : nullptr, targets.receivers->srv, settings.TraceGI() };
			if (materialPipeline && targets.physical && targets.width >= kOpacitySide && targets.height >= kOpacitySide)
				targets.outputs.opacity = targets.cache->srv;
			if (targets.distances) {
				const D3D12_RESOURCE_BARRIER ready[]{
					CD3DX12_RESOURCE_BARRIER::UAV(targets.diffuse->resource.get()),
					CD3DX12_RESOURCE_BARRIER::UAV(targets.specular->resource.get()),
					CD3DX12_RESOURCE_BARRIER::UAV(targets.distances.get())
				};
				list->ResourceBarrier(UINT(std::size(ready)), ready);
				const auto reset = targets.resetHistory ? kHitSignals : settings.HistoryResetMask(targets.lastSettings);
				IlluminationFilterInputs inputs{
					targets.receivers->resource.get(), targets.diffuse->resource.get(), targets.specular->resource.get(),
					targets.distances.get(), constants.frame, targets.scope,
					plan.reconstruct, plan.checker, reset, plan.quarter, &settings, &frame, slot.telemetry.counters.get(), telemetry
				};
				const auto finished = targets.recurrent.Record(backend, list, inputs, targets.outputs, slot.recurrent);
				inputs.signals = plan.FallbackOutputs(finished);
				const auto bypass = plan.active & ~plan.reconstruct;
				targets.denoise.Record(backend, list, inputs, finished | bypass, targets.outputs, slot.filter);
				targets.lastSettings = settings;
				targets.reconstructed = finished;
				TracyPlot("DX12.Illumination.Reconstructed", int64_t(finished));
			}
			slot.telemetry.Finish(list);
			for (auto& barrier : barriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			list->ResourceBarrier(UINT(std::size(barriers)), barriers);
			DX::ThrowIfFailed(list->Close());
		}

		void Execute(Submission& slot)
		{
			auto* queue = backend.commandQueue.get();
			// Capturing the shared receiver follows the DX11 visibility wait, which covers both acceleration structures.
			const auto completed = captured.fence12->GetCompletedValue();
			if (completed == UINT64_MAX)
				throw std::runtime_error("illumination capture device removed");
			if (completed < captured.value)
				DX::ThrowIfFailed(queue->Wait(captured.fence12.get(), captured.value));
			ID3D12CommandList* lists[]{ slot.list.get() };
			queue->ExecuteCommandLists(1, lists);
			lastSubmission = slot.completion = kUntrackedFenceValue;
			DX::ThrowIfFailed(queue->Signal(traced.fence12.get(), traced.Next()));
			lastSubmission = slot.completion = traced.value;
		}
	};

	void IlluminationOutputs::BindWater() const
	{
		ID3D11ShaderResourceView* surfaces[]{ specular, receivers };
		globals::d3d::context->PSSetShaderResources(kWaterReflectionSlot, UINT(std::size(surfaces)), surfaces);
	}

	void IlluminationOutputs::BindForward() const
	{
		static_assert(FORWARD_RECEIVER_SLOT + 1 == FORWARD_ILLUMINATION_SLOT);
		ID3D11ShaderResourceView* surfaces[]{ forwardGI ? receivers : nullptr, forwardGI ? diffuse : nullptr };
		globals::d3d::context->PSSetShaderResources(FORWARD_RECEIVER_SLOT, UINT(std::size(surfaces)), surfaces);
		globals::d3d::context->PSSetShaderResources(FORWARD_OPACITY_SLOT, 1, &opacity);
	}

	ID3D11ShaderResourceView* IlluminationPass::Controls(const DX12::IlluminationSettings& settings, bool coverage)
	{
		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		if (!device || !context)
			return nullptr;
		const DX12::IlluminationPlan plan(settings);
		static_assert((kCoverageControl & (kMaterialControl | kHitSignals)) == 0 && (kMaterialControl & kHitSignals) == 0);
		static_assert((kCoverageControl | kMaterialControl | kHitSignals) < (1u << kMaterialViewShift));
		const auto flags = plan.active | (settings.NeedsMaterials() ? kMaterialControl : 0u) |
		                   (coverage ? kCoverageControl : 0u) | (settings.materialView << kMaterialViewShift);
		const std::array<uint32_t, 4> values{ flags, std::bit_cast<uint32_t>(settings.maxRoughness),
			settings.OcclusionFlags(), plan.quarter & plan.checker };
		if (!controlView) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			const D3D11_SUBRESOURCE_DATA data{ values.data(), sizeof(values), 0 };
			if (FAILED(device->CreateTexture2D(&desc, &data, controls.put())) ||
				FAILED(device->CreateShaderResourceView(controls.get(), nullptr, controlView.put())))
				return nullptr;
			Util::SetResourceName(controls.get(), "RaytracedIllumination::ReceiverControls");
			Util::SetResourceName(controlView.get(), "RaytracedIllumination::ReceiverControls SRV");
		} else if (values != controlValues) {
			context->UpdateSubresource(controls.get(), 0, nullptr, values.data(), sizeof(values), 0);
		}
		controlValues = values;
		return controlView.get();
	}

	void IlluminationPass::PrepareShader()
	{
		shaders.Update([this](Util::AsyncShaderSet& queue) {
			queue.Add<ID3D11ComputeShader>(prepare, L"Data\\Shaders\\DX12NativeScene\\PrepareIllumination.hlsl");
		});
	}

	void IlluminationPass::ClearShader()
	{
		shaders.Cancel();
		prepare = nullptr;
		Reset();
	}

	IlluminationPass::~IlluminationPass()
	{
		Reset();
	}

	void IlluminationPass::Reset()
	{
		failed = false;
		reconstructed.store(0, std::memory_order_relaxed);
		fallback.store(0, std::memory_order_relaxed);
		if (auto held = std::move(resources)) {
			auto device = held->backend.d3d12Device;
			auto dependency = FencePoint(held->traced.fence12.get(), held->lastSubmission);
			RetireAfterFences(std::move(held), std::move(device), { std::move(dependency) });
		}
	}

	void IlluminationPass::RetireCompleted()
	{
		if (!resources || failed)
			return;
		const auto completed = resources->traced.fence12->GetCompletedValue();
		if (completed != UINT64_MAX)
			resources->RetireCompleted(completed);
	}

	bool IlluminationPass::CanOwnDirect(const ShadowMaskFrame& primary, const DX12::IlluminationSettings& settings) const
	{
		if (!settings.direct.enabled || failed || !prepare || !controlView || !resources || !globals::game::graphicsState ||
			primary.frame != globals::game::graphicsState->GetFrameCount())
			return false;
		const auto& scene = primary.scene;
		if (!scene || !scene->scope || !scene->acceleration || !scene->inputs || !scene->illumination || !scene->illumination->directory ||
			!primary.sceneAddress || !primary.receiverFence || !primary.readyValue || primary.readyValue == kUntrackedFenceValue ||
			!primary.receiverDepth || !primary.materialHits || !primary.cutouts || !primary.cutouts->textures)
			return false;

		// A signaled submission with these targets already passed the shader checks in Begin.
		// Calling rayPipeline.Ready here could start compilation during opaque drawing.
		const auto& gpu = *resources;
		if (!gpu.lastSubmission || gpu.lastSubmission == kUntrackedFenceValue || !gpu.prepare || !gpu.materialPipeline || !gpu.current)
			return false;
		const auto& targets = *gpu.current;
		const DX12::IlluminationPlan plan(settings);
		if (!targets.physical || targets.scope != scene->scope || targets.width != primary.width || targets.height != primary.height ||
			(controlValues[0] & kHitSignals) != plan.active || targets.channels != TargetChannels(plan.active) ||
			targets.requestedGuides != (plan.reconstruct != 0) || (targets.requestedGuides && !targets.distances))
			return false;

		// Begin can reclaim completed slots even when the frame's retirement pass ran earlier.
		const auto completed = gpu.traced.fence12->GetCompletedValue();
		if (completed == UINT64_MAX ||
			std::ranges::none_of(gpu.submissions, [completed](const auto& slot) { return slot.completion <= completed; }))
			return false;

		const auto& renderer = NativeLLF::GetRenderer();
		const auto inventory = renderer.DirectInventory(primary.frame);
		if (!inventory || inventory->scope != scene->scope || inventory->sources.size() != inventory->raster.size())
			return false;
		const auto count = inventory->raster.size();
		return count == renderer.GetCommonBufferData().ClusteredLightCount && TracedLampCount(inventory->sources.size(), count) == count;
	}

	bool IlluminationPass::Submit(const GraphicsBackend& backend, const IlluminationInputs& inputs, const DX12::IlluminationSettings& settings,
		std::shared_ptr<const TopLevel> scene, std::shared_ptr<const CharacterCasterFrame> moving)
	{
		if (failed || !scene || !scene->acceleration || !scene->inputs || !inputs.main || !inputs.normalGloss || !inputs.reflectance ||
			!inputs.albedo || !inputs.masks || !inputs.masks2 || !inputs.specular || !inputs.visibility)
			return false;
		if (!inputs.width || !inputs.height || inputs.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			inputs.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
			return false;
		CS_GPU_PASS("RaytracedIllumination::Trace");
		try {
			const DX12::IlluminationPlan plan(settings);
			if ((!plan.active && !settings.NeedsMaterials()) || !inputs.controls || !inputs.camera || !inputs.receiverDepth || !inputs.cutouts || !inputs.primary ||
				inputs.primary->scene != scene || inputs.primary->characters != moving || !inputs.primary->sceneAddress)
				return false;
			PrepareShader();
			if (!resources && Startup::Pending(backend.d3d12Device.get(), Startup::Stage::Indirect))
				return false;
			if (!resources)
				resources = std::make_shared<Resources>(backend);
			resources->prepare = prepare;
			const bool guides = plan.reconstruct && inputs.motion;
			auto* slot = resources->Begin(inputs.width, inputs.height, guides, plan.active, settings.NeedsMaterials());
			if (!slot)
				return false;
			slot->scene = std::move(scene);
			slot->camera = *inputs.camera;
			slot->primary = inputs.primary;
			slot->secondaryScene = slot->primary->sceneAddress;
			if (plan.active || settings.NeedsMaterials()) {
				slot->moving = std::move(moving);
				slot->cutouts = inputs.cutouts;
				slot->clearances = inputs.clearances;
			}
			resources->Capture(inputs, *slot->scene, settings.TraceWater(), *slot);
			resources->Record(*slot, settings, plan);
			resources->Execute(*slot);
			const auto finished = resources->current->reconstructed;
			reconstructed.store(finished, std::memory_order_relaxed);
			fallback.store(plan.reconstruct & ~finished, std::memory_order_relaxed);
			return true;
		} catch (const std::exception& error) {
			logger::error("[Raytraced Illumination] {}. Retaining raster lighting until reset.", error.what());
			failed = true;
			return false;
		}
	}

	IlluminationOutputs IlluminationPass::Acquire()
	{
		if (!resources || failed || !resources->lastSubmission)
			return {};
		const auto& gpu = *resources;
		const auto done = gpu.traced.fence11->GetCompletedValue();
		if (done == UINT64_MAX || (done < gpu.lastSubmission &&
									  FAILED(gpu.backend.d3d11Context->Wait(gpu.traced.fence11.get(), gpu.lastSubmission)))) {
			logger::error("[Raytraced Illumination] GPU handoff failed. Retaining raster lighting until reset.");
			failed = true;
			return {};
		}
		return gpu.current->outputs;
	}
}
