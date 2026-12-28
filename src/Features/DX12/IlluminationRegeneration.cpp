#include "IlluminationRegeneration.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "DX12NativeShadowTrace.h"
#include "Globals.h"
#include "GpuPass.h"
#include "IlluminationShadowFilter.h"
#include "NativeResourceUpload.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
#include <FidelityFX/api/include/ffx_api_loader.h>
// The existing upscaler uses an earlier API header without the denoiser types.
#ifndef FFX_API_EFFECT_ID_DENOISER
#	define FFX_API_EFFECT_ID_DENOISER 0x00050000u
struct FfxApiFloatCoords3D
{
	float x, y, z;
};
struct FfxApiFloat4
{
	float x, y, z, w;
};
struct FfxApiMatrix4x4
{
	FfxApiFloat4 rows[4];
};
struct FfxApiFloatBounds
{
	float min, max;
};
#endif
#ifndef FFX_API_MAKE_EFFECT_SUB_ID
#	define FFX_API_MAKE_EFFECT_SUB_ID(effectId, subversion) ((effectId) | (subversion))
#endif
#include <FidelityFX/denoisers/include/ffx_denoiser.h>

#include <array>
#include <bit>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <type_traits>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kAll = kIlluminationRRGI | kIlluminationRRSpecular | kIlluminationRRAO;
		enum TextureSlot : UINT
		{
			Depth,
			Motion,
			Normals,
			SpecularAlbedo,
			DiffuseAlbedo,
			DiffuseIn,
			SpecularIn,
			DiffuseOut,
			SpecularOut,
			OcclusionIn,
			OcclusionOut,
			TextureCount
		};
		constexpr UINT kUavCount = 3 + TextureCount;

		struct Constants
		{
			uint32_t width, height, signals, checker, frame, resolve, stride, targetWidth, targetHeight;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);

		constexpr uint32_t ToSdkSignals(uint32_t signals)
		{
			uint32_t flags = 0;
			if (signals & kIlluminationRRGI)
				flags |= FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE;
			if (signals & kIlluminationRRSpecular)
				flags |= FFX_DENOISER_SIGNAL_INDIRECT_SPECULAR;
			if (signals & kIlluminationRRAO)
				flags |= FFX_DENOISER_SIGNAL_AMBIENT_OCCLUSION;
			if (signals & kIlluminationRRShadow)
				flags |= FFX_DENOISER_SIGNAL_DIRECT_DIFFUSE;
			return flags;
		}

		constexpr DXGI_FORMAT Format(UINT slot)
		{
			if (slot == OcclusionIn || slot == OcclusionOut)
				return DXGI_FORMAT_R16_FLOAT;
			if (slot == Depth)
				return DXGI_FORMAT_R32_FLOAT;
			if (slot == Motion)
				return DXGI_FORMAT_R32G32B32A32_FLOAT;
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		}

		struct ReleaseModule
		{
			void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
		};
		using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, ReleaseModule>;

		Module LoadProvider(const char* name)
		{
			const auto path = Util::PathHelpers::GetShadersPath() / "Upscaling" / "FidelityFX" / name;
			if (!path.is_absolute())
				throw std::runtime_error("invalid FidelityFX provider directory");
			constexpr DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
			Module library{ LoadLibraryExW(path.c_str(), nullptr, flags) };
			if (!library)
				throw std::system_error(int(GetLastError()), std::system_category(), name);
			return library;
		}

		struct Provider
		{
			Module loader, provider;
			ffxFunctions api{};

			void Open()
			{
				loader = LoadProvider("amd_fidelityfx_loader_dx12.dll");
				ffxLoadFunctions(&api, loader.get());
				if (!api.CreateContext || !api.DestroyContext || !api.Dispatch || !api.Configure)
					throw std::runtime_error("incomplete FidelityFX loader");
				provider = LoadProvider("amd_fidelityfx_denoiser_dx12.dll");
			}
		};

		struct Context
		{
			ffxContext context = nullptr;
			PfnFfxDestroyContext destroy = nullptr;
			std::array<winrt::com_ptr<ID3D12Resource>, TextureCount> textures;
			std::array<FfxApiResource, TextureCount> resources{};
			std::array<D3D12_RESOURCE_BARRIER, TextureCount> packed{};
			UINT packedCount = 0;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			FfxApiDimensions2D size{};
			uint32_t signals = 0, checker = 0;
			bool failed = false, hasHistory = false;
			uint32_t lastFrame = 0, lastScope = 0;
			DX12::RegenerationSettings applied;
			std::optional<DX12::RegenerationSettings> rejected;

			bool Configure(const ffxFunctions& api, const DX12::RegenerationSettings& tuning)
			{
				if (rejected && *rejected == tuning)
					return false;
				rejected.reset();
				if (applied == tuning)
					return true;
				const auto configure = [&](uint64_t key, float& oldValue, float value) {
					const float requested = value;
					if (oldValue == value)
						return true;
					if (value == tuning.kDefault) {
						ffxQueryDescDenoiserGetDefaultKeyValue query{};
						query.header.type = FFX_API_QUERY_DESC_TYPE_DENOISER_GET_DEFAULT_KEYVALUE;
						query.key = key;
						query.count = 1;
						query.data = &value;
						if (!api.Query || api.Query(&context, &query.header) != FFX_API_RETURN_OK)
							return false;
					}
					ffxConfigureDescDenoiserKeyValue option{};
					option.header.type = FFX_API_CONFIGURE_DESC_TYPE_DENOISER_KEYVALUE;
					option.key = key;
					option.count = 1;
					option.data = &value;
					if (api.Configure(&context, &option.header) != FFX_API_RETURN_OK)
						return false;
					oldValue = requested;
					return true;
				};
				if (!configure(FFX_API_CONFIGURE_DENOISER_KEY_CROSS_BILATERAL_NORMAL_STRENGTH, applied.normalStrength, tuning.normalStrength) ||
					!configure(FFX_API_CONFIGURE_DENOISER_KEY_STABILITY_BIAS, applied.stabilityBias, tuning.stabilityBias) ||
					!configure(FFX_API_CONFIGURE_DENOISER_KEY_MAX_RADIANCE, applied.maxRadiance, tuning.maxRadiance) ||
					!configure(FFX_API_CONFIGURE_DENOISER_KEY_RADIANCE_CLIP_STD_K, applied.radianceClip, tuning.radianceClip) ||
					!configure(FFX_API_CONFIGURE_DENOISER_KEY_GAUSSIAN_KERNEL_RELAXATION, applied.kernelRelaxation, tuning.kernelRelaxation) ||
					!configure(FFX_API_CONFIGURE_DENOISER_KEY_DISOCCLUSION_THRESHOLD, applied.disocclusionThreshold, tuning.disocclusionThreshold)) {
					logger::warn("[Raytraced Illumination] FSR RR rejected settings for mask {}. Using native denoising.", signals);
					rejected = tuning;
					return false;
				}
				return true;
			}

			Context() = default;
			Context(const Context&) = delete;
			Context& operator=(const Context&) = delete;
			~Context()
			{
				if (context && destroy)
					destroy(&context, nullptr);
			}

			uint64_t QueryBytes(const ffxFunctions& api, ID3D12Device* device) const
			{
				FfxApiEffectMemoryUsage usage{};
				ffxQueryDescDenoiserGetGPUMemoryUsage query{};
				query.header.type = FFX_API_QUERY_DESC_TYPE_DENOISER_GPU_MEMORY_USAGE;
				query.device = device;
				query.maxRenderSize = size;
				query.signalFlags = ToSdkSignals(signals);
				query.checkerboardSignalFlags = ToSdkSignals(checker);
				query.gpuMemoryUsage = &usage;
				if (api.Query && api.Query(nullptr, &query.header) == FFX_API_RETURN_OK && usage.totalUsageInBytes)
					return usage.totalUsageInBytes;
				constexpr uint64_t kEstimatedBytesPerPixel = 256;
				constexpr uint64_t kFixedAllowance = 128 * VideoMemoryBudget::kMiB;
				return uint64_t(size.width) * size.height * kEstimatedBytesPerPixel + kFixedAllowance;
			}

			void Prepare(const ffxFunctions& api, ID3D12Device* device, uint32_t checkerMask,
				uint32_t mask, uint32_t width, uint32_t height)
			{
				constexpr UINT kMinimumProviderExtent = 64;
				if (width < kMinimumProviderExtent || height < kMinimumProviderExtent)
					throw std::runtime_error("trace grid too small for FidelityFX");
				if (!std::has_single_bit(mask) || !(mask & (kAll | kIlluminationRRShadow)))
					throw std::invalid_argument("expected one ray regeneration signal");
				signals = mask;
				checker = mask & checkerMask;
				size = { width + (checker ? width & 1u : 0u), height };
				auto bytes = QueryBytes(api, device);
				std::array<D3D12_RESOURCE_DESC, TextureCount> descs{};
				const auto add = [&](UINT slot, UINT columns) {
					descs[slot] = CD3DX12_RESOURCE_DESC::Tex2D(Format(slot), columns, height, 1, 1, 1, 0,
						D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					const auto allocation = device->GetResourceAllocationInfo(0, 1, &descs[slot]).SizeInBytes;
					if (!allocation || allocation > UINT64_MAX - bytes)
						throw std::runtime_error("invalid regeneration texture size");
					bytes += allocation;
				};
				for (UINT slot = Depth; slot <= DiffuseAlbedo; ++slot)
					add(slot, size.width);
				UINT outputSlot = TextureCount;
				const auto addSignal = [&](uint32_t bit, UINT input, UINT output) {
					if (signals & bit) {
						add(input, checker & bit ? size.width / 2 : size.width);
						add(output, size.width);
						outputSlot = output;
					}
				};
				addSignal(kIlluminationRRGI | kIlluminationRRShadow, DiffuseIn, DiffuseOut);
				addSignal(kIlluminationRRAO, OcclusionIn, OcclusionOut);
				addSignal(kIlluminationRRSpecular, SpecularIn, SpecularOut);
				if (bytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					throw std::runtime_error("insufficient memory for ray regeneration");

				ffxCreateBackendDX12Desc backend{};
				backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backend.device = device;
				ffxCreateContextDescDenoiser create{};
				create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
				create.header.pNext = &backend.header;
				create.version = FFX_DENOISER_VERSION;
				create.maxRenderSize = size;
				create.signalFlags = ToSdkSignals(signals);
				create.checkerboardSignalFlags = ToSdkSignals(checker);
				destroy = api.DestroyContext;
				const auto status = api.CreateContext(&context, &create.header, nullptr);
				if (status != FFX_API_RETURN_OK || !context)
					throw std::runtime_error(std::format("FidelityFX context creation failed ({})", uint32_t(status)));

				for (UINT i = 0; i < TextureCount; ++i) {
					if (!descs[i].Width)
						continue;
					textures[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descs[i],
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::RayRegeneration");
					auto* texture = textures[i].get();
					resources[i] = ffxApiGetResourceDX12(texture, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
					if (i != outputSlot)
						packed[packedCount++] = CD3DX12_RESOURCE_BARRIER::UAV(texture);
				}
				packed[packedCount] = CD3DX12_RESOURCE_BARRIER::UAV(textures[outputSlot].get());
				logger::info("[Raytraced Illumination] FSR RR signals {} at {}x{}, checker mask {}, estimated {} MiB.",
					signals, width, height, checker, bytes / VideoMemoryBudget::kMiB);
			}

			void Bind(ID3D12Device* device, const IlluminationFilterInputs& inputs)
			{
				constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
				const D3D12_DESCRIPTOR_HEAP_DESC desc{ type, 1 + kUavCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put())));
				heap->SetName(L"RaytracedIllumination::RegenerationDescriptors");
				auto dst = heap->GetCPUDescriptorHandleForHeapStart();
				const auto step = device->GetDescriptorHandleIncrementSize(type);
				device->CreateShaderResourceView(inputs.receivers, nullptr, dst);
				const auto append = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
					view.Format = format;
					view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					dst.ptr += step;
					device->CreateUnorderedAccessView(resource, nullptr, &view, dst);
				};
				for (auto* output : { inputs.diffuse, inputs.specular, inputs.distances })
					append(output, output->GetDesc().Format);
				for (UINT i = 0; i < TextureCount; ++i)
					append(textures[i].get(), Format(i));
			}

			bool Dispatch(const ffxFunctions& api, ID3D12GraphicsCommandList* commands,
				uint32_t frame, uint32_t scope, bool reset, float jitterX, float jitterY, const globals::FrameBuffer& camera)
			{
				ffxDispatchDescDenoiser dispatch{};
				dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER;
				dispatch.commandList = commands;
				dispatch.linearDepth = resources[Depth];
				dispatch.motionVectors = resources[Motion];
				dispatch.normals = resources[Normals];
				dispatch.specularAlbedo = resources[SpecularAlbedo];
				dispatch.diffuseAlbedo = resources[DiffuseAlbedo];
				dispatch.motionVectorScale = { 1.f, 1.f, 1.f };
				dispatch.jitterOffsets = { jitterX, jitterY };
				const auto view = camera.CameraView.Transpose();
				const auto projection = camera.CameraProjUnjittered.Transpose();
				const auto& previous = camera.CameraPreviousPosAdjust;
				const auto& position = camera.CameraPosAdjust;
				dispatch.cameraPositionDelta = { previous.x - position.x, previous.y - position.y, previous.z - position.z };
				static_assert(sizeof(view) == sizeof(dispatch.view) && sizeof(projection) == sizeof(dispatch.projection));
				std::memcpy(&dispatch.view, &view, sizeof(dispatch.view));
				std::memcpy(&dispatch.projection, &projection, sizeof(dispatch.projection));
				dispatch.linearDepthBounds = { 0.01f, 1000000.f };
				dispatch.renderSize = size;
				dispatch.frameIndex = frame;
				dispatch.flags = FFX_DENOISER_DISPATCH_NON_ENCODED_ALBEDO;
				if (reset || !hasHistory || lastFrame + 1 != frame || lastScope != scope)
					dispatch.flags |= FFX_DENOISER_DISPATCH_RESET;
				ffxDispatchDescDenoiserAmbientOcclusion occlusion{};
				ffxDispatchDescDenoiserDirectDiffuse shadow{};
				ffxDispatchDescDenoiserIndirectDiffuse diffuse{};
				ffxDispatchDescDenoiserIndirectSpecular specular{};
				auto* tail = &dispatch.header;
				const auto append = [&](auto& item, ffxStructType_t type, uint32_t bit, UINT input, UINT output) {
					if (!(signals & bit))
						return;
					item.header.type = type;
					item.signal.input = resources[input];
					item.signal.output = resources[output];
					item.signal.checkerboardOrigin = (checker & bit) ? frame & 1u : 0u;
					tail->pNext = &item.header;
					tail = &item.header;
				};
				append(occlusion, FFX_API_DISPATCH_DESC_TYPE_DENOISER_AMBIENT_OCCLUSION, kIlluminationRRAO, OcclusionIn, OcclusionOut);
				append(shadow, FFX_API_DISPATCH_DESC_TYPE_DENOISER_DIRECT_DIFFUSE, kIlluminationRRShadow, DiffuseIn, DiffuseOut);
				append(diffuse, FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_DIFFUSE, kIlluminationRRGI, DiffuseIn, DiffuseOut);
				append(specular, FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_SPECULAR, kIlluminationRRSpecular, SpecularIn, SpecularOut);
				// Protect the prior resolve's output read when reusing the same provider texture.
				commands->ResourceBarrier(packedCount + UINT(hasHistory), packed.data());
				const auto status = api.Dispatch(&context, &dispatch.header);
				if (status != FFX_API_RETURN_OK) {
					failed = true;
					logger::warn("[Raytraced Illumination] FSR RR dispatch failed for mask {} (FFX {}). Using native denoising.", signals, uint32_t(status));
					return false;
				}
				commands->ResourceBarrier(1, &packed[packedCount]);
				hasHistory = true;
				lastFrame = frame;
				lastScope = scope;
				return true;
			}
		};
	}

	struct IlluminationRegeneration::State
	{
		struct Program : IlluminationFilter, Provider
		{};
		std::shared_ptr<Program> program;
		std::array<std::shared_ptr<Context>, 3> contexts;
		uint32_t signals = 0, checker = 0, quarter = 0, width = 0, height = 0;

		void Initialize(ID3D12Device* device, const IlluminationFilterInputs& inputs, const State* previous)
		{
			const auto desc = inputs.diffuse->GetDesc();
			width = UINT(desc.Width);
			height = desc.Height;
			if (!width || !height || inputs.receivers->GetDesc().DepthOrArraySize < kIlluminationRRInputLayers)
				throw std::runtime_error("missing raster guides");
			for (auto* surface : { inputs.receivers, inputs.specular, inputs.distances }) {
				const auto d = surface->GetDesc();
				if (d.Width != width || d.Height != height || d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
					throw std::runtime_error("incompatible regeneration surfaces");
			}
			if (previous)
				program = previous->program;
			if (!program) {
				auto loaded = std::make_shared<Program>();
				loaded->Open();
				loaded->Load(device, 1, kUavCount, kWords, "IlluminationRegeneration.dxil", L"RaytracedIllumination::Regeneration");
				program = std::move(loaded);
			}

			const auto prepare = [&](size_t index, uint32_t requested) {
				if (!(requested & signals))
					return;
				auto& context = contexts[index];
				if (previous && previous->contexts[index] && !previous->contexts[index]->failed &&
					!(((previous->checker ^ checker) | (previous->quarter ^ quarter)) & requested)) {
					context = previous->contexts[index];
					return;
				}
				const bool reduced = (requested & quarter) && inputs.scale == 1;
				try {
					context = std::make_shared<Context>();
					context->Prepare(program->api, device, checker, requested,
						reduced ? ReceiverExtent(width) : width, reduced ? ReceiverExtent(height) : height);
					context->Bind(device, inputs);
				} catch (const std::exception& e) {
					context.reset();
					logger::warn("[Raytraced Illumination] FSR RR setup failed for mask {}: {}. Using native denoising.", requested, e.what());
				}
			};
			prepare(0, kIlluminationRRGI);
			prepare(1, kIlluminationRRSpecular);
			prepare(2, kIlluminationRRAO);
		}

		uint32_t Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs)
		{
			if (!program)
				return 0;
			const auto* graphics = globals::game::graphicsState;
			uint32_t success = 0;
			for (auto& entry : contexts) {
				if (!entry || entry->failed)
					continue;
				auto& context = *entry;
				const auto& settings = *inputs.settings;
				const auto& trace = context.signals == kIlluminationRRGI       ? settings.giTrace :
				                    context.signals == kIlluminationRRSpecular ? settings.reflectionTrace :
				                                                                 settings.aoTrace;
				if (!context.Configure(program->api, trace.fsr))
					continue;
				const uint32_t stride = trace.quarter && inputs.scale == 1 ? kIlluminationScale : 1;
				const auto columns = stride == 1 ? width : ReceiverExtent(width);
				const auto rows = context.size.height;
				const float offset = trace.quarter ? 0.5f * (kIlluminationScale - 1) / kIlluminationScale : 0.f;
				const float jitterX = graphics->projectionPosScaleX * float(columns) * 0.5f + offset;
				const float jitterY = -graphics->projectionPosScaleY * float(rows) * 0.5f + offset;
				const auto run = [&](uint32_t resolve) {
					const Constants params{ columns, rows, context.signals, context.checker, inputs.frame, resolve, stride, width, height };
					ID3D12DescriptorHeap* heaps[]{ context.heap.get() };
					commands->SetDescriptorHeaps(1, heaps);
					commands->SetComputeRootSignature(program->root.get());
					commands->SetPipelineState(program->pipeline.get());
					commands->SetComputeRootDescriptorTable(0, context.heap->GetGPUDescriptorHandleForHeapStart());
					commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
					commands->Dispatch(((resolve ? width : context.size.width) + kIlluminationGroup - 1) / kIlluminationGroup,
						((resolve ? height : rows) + kIlluminationGroup - 1) / kIlluminationGroup, 1);
				};
				// AO preserves the RGB written by GI when both resolve into the same UAV.
				if (context.signals == kIlluminationRRAO && (success & kIlluminationRRGI)) {
					const auto ready = CD3DX12_RESOURCE_BARRIER::UAV(inputs.diffuse);
					commands->ResourceBarrier(1, &ready);
				}
				run(0);
				const bool reset = (inputs.resetSignals & context.signals) != 0;
				if (context.Dispatch(program->api, commands, inputs.frame, inputs.scope, reset, jitterX, jitterY, globals::game::frameBufferCached.nonVR)) {
					run(1);
					success |= context.signals;
				}
			}
			return success;
		}
	};

	uint32_t IlluminationRegeneration::Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, std::shared_ptr<void>& retain) noexcept
	{
		retain.reset();
		const uint32_t signals = inputs.signals & kAll;
		const uint32_t checker = inputs.checker & signals;
		if (!signals || !inputs.receivers || !inputs.diffuse || !inputs.specular || !inputs.distances) {
			active.reset();
			return 0;
		}
		CS_GPU_PASS("RaytracedIllumination::RayRegeneration");
		try {
			const auto quarter = inputs.quarter & signals;
			if (!active || active->signals != signals || active->checker != checker || active->quarter != quarter) {
				auto previous = std::move(active);
				active = std::make_shared<State>();
				active->signals = signals;
				active->checker = checker;
				active->quarter = quarter;
				active->Initialize(device, inputs, previous.get());
			}
			retain = active;
			return active->Dispatch(commands, inputs);
		} catch (const std::exception& e) {
			logger::warn("[Raytraced Illumination] FSR RR unavailable for mask {}: {}. Using native denoising.", signals, e.what());
			return 0;
		}
	}

	namespace
	{
		struct ShadowConstants
		{
			Matrix inverseViewProjection, previousViewProjection;
			float4 eye, previousAdjust, viewDepth;
			UINT width, height, scale, frame;
			UINT layer, phase, checker, reuse;
			UINT previous, cameraScale;
			float jitterX, jitterY;
		};
		constexpr UINT kShadowWords = sizeof(ShadowConstants) / sizeof(uint32_t);
		constexpr UINT kHistoryCount = 2;
		constexpr TextureSlot kShadowViews[]{ Depth, Motion, Normals, SpecularAlbedo, DiffuseAlbedo, DiffuseIn, DiffuseOut };
		constexpr UINT kShadowUavs = 1 + kHistoryCount + UINT(std::size(kShadowViews));
		enum ShadowPhase : UINT
		{
			NativeFilter,
			PackRegeneration,
			PublishNative,
			PublishRegeneration,
			PublishRaw
		};
	}

	struct IlluminationShadowFilter::State : Provider
	{
		std::optional<Context> rr;
		std::array<winrt::com_ptr<ID3D12Resource>, kHistoryCount> history;
		DX12::IlluminationTrace trace;
		UINT width, height, lastFrame = 0, lastScope = 0, previous = 0;
		uint64_t geometryRevision = 0;
		bool stochastic, valid = false, dominant = false, lastRegenerated = false;
		float radius = 0.f, angularRadius = 0.f;

		State(ID3D12Device* device, UINT columns, UINT rows, const ShadowTraceControls& controls) :
			trace(controls.shadowTrace), width(columns), height(rows), stochastic(controls.stochastic)
		{
			if (trace.rayRegeneration) {
				try {
					Open();
					rr.emplace().Prepare(api, device, trace.checkerboard ? kIlluminationRRShadow : 0u, kIlluminationRRShadow, width, height);
				} catch (const std::exception& error) {
					rr.reset();
					logger::warn("[Raytraced Illumination] FSR shadow setup failed: {}. Using native shadows.", error.what());
				}
			}
			if (stochastic || trace.checkerboard || trace.rayRegeneration) {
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
			for (const auto view : kShadowViews)
				append(rr ? rr->textures[view].get() : nullptr, Format(view));
			slot.filterLayout = self;
			slot.filterViews = std::move(views);
			return slot.filterViews.get();
		}
	};

	IlluminationShadowFilter::IlluminationShadowFilter(ID3D12Device* adapter)
	{
		device.copy_from(adapter);
		Load(adapter, 1, kShadowUavs, kShadowWords, "IlluminationShadowFilter.dxil", L"RaytracedIllumination::ShadowFilter");
	}

	void IlluminationShadowFilter::Record(ID3D12GraphicsCommandList4* commands, ShadowMaskFrame& slot, const ShadowTraceControls& controls)
	{
		ZoneScopedN("RaytracedIllumination::ShadowFilter");
		const auto& trace = controls.shadowTrace;
		const auto width = trace.quarter ? ReceiverExtent(slot.width) : slot.width;
		const auto height = trace.quarter ? ReceiverExtent(slot.height) : slot.height;
		if (!active || active->width != width || active->height != height || active->trace.quarter != trace.quarter ||
			active->trace.checkerboard != trace.checkerboard || active->trace.rayRegeneration != trace.rayRegeneration ||
			active->stochastic != controls.stochastic)
			active = std::make_shared<State>(device.get(), width, height, controls);
		auto& state = *active;
		auto* heap = state.Bind(device.get(), slot, active);
		const bool sun = controls.dominantLight != float4{};
		const bool reset = !state.valid || state.lastFrame + 1 != slot.frame || state.lastScope != slot.scene->scope ||
		                   state.geometryRevision != slot.scene->geometryRevision || state.trace != trace || state.dominant != sun || state.radius != controls.emitterRadius ||
		                   state.angularRadius != controls.dominantLight.w;
		const auto& camera = slot.camera;
		const auto& inverse = camera.CameraViewInverse;
		const auto& view = camera.CameraView;
		const auto& proj = camera.CameraProj;
		const auto& stable = camera.CameraProjUnjittered;
		const float jx = (proj.m[0][2] - stable.m[0][2]) * 0.5f;
		const float jy = -(proj.m[1][2] - stable.m[1][2]) * 0.5f;
		const UINT scale = trace.quarter ? kIlluminationScale : 1u;
		ShadowConstants constants{
			camera.CameraViewProjInverse, camera.CameraPreviousViewProjUnjittered,
			{ inverse.m[0][3], inverse.m[1][3], inverse.m[2][3], 1.f },
			camera.CameraPosAdjust - camera.CameraPreviousPosAdjust,
			{ view.m[2][0], view.m[2][1], view.m[2][2], view.m[2][3] },
			slot.width, slot.height, scale, slot.frame, slot.lightVisibilityCapacity, NativeFilter, UINT(trace.checkerboard), UINT(!reset),
			state.previous, controls.allQuarter && !slot.diagnosticStride ? kIlluminationScale : 1u, jx, jy
		};
		D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(slot.rawShadow.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		commands->ResourceBarrier(1, &barrier);
		const auto bind = [&] {
			commands->SetDescriptorHeaps(1, &heap);
			commands->SetComputeRootSignature(root.get());
			commands->SetPipelineState(pipeline.get());
			commands->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		};
		bind();
		const auto run = [&](ShadowPhase phase, UINT columns, UINT rows) {
			constants.phase = phase;
			commands->SetComputeRoot32BitConstants(1, kShadowWords, &constants, 0);
			commands->Dispatch((columns + kIlluminationGroup - 1) / kIlluminationGroup, (rows + kIlluminationGroup - 1) / kIlluminationGroup, 1);
		};

		bool regenerated = false;
		if (state.rr && !state.rr->failed && state.rr->Configure(state.api, trace.fsr)) {
			run(PackRegeneration, state.rr->size.width, height);
			const float offset = 0.5f * (scale - 1) / scale;
			regenerated = state.rr->Dispatch(state.api, commands, slot.frame, slot.scene->scope, reset, jx * width + offset, jy * height + offset, camera);
			bind();
		}
		if (regenerated != state.lastRegenerated)
			constants.reuse = 0;
		state.lastRegenerated = regenerated;
		if (!regenerated && state.history[0]) {
			run(NativeFilter, width, height);
			const D3D12_RESOURCE_BARRIER history[]{
				CD3DX12_RESOURCE_BARRIER::UAV(state.history[0].get()),
				CD3DX12_RESOURCE_BARRIER::UAV(state.history[1].get())
			};
			commands->ResourceBarrier(UINT(std::size(history)), history);
			state.previous ^= 1u;
		}
		run(regenerated ? PublishRegeneration : state.history[0] ? PublishNative :
																   PublishRaw,
			slot.width, slot.height);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		commands->ResourceBarrier(1, &barrier);
		state.valid = true;
		state.trace = trace;
		state.lastFrame = slot.frame;
		state.lastScope = slot.scene->scope;
		state.geometryRevision = slot.scene->geometryRevision;
		state.dominant = sun;
		state.radius = controls.emitterRadius;
		state.angularRadius = controls.dominantLight.w;
	}
}
