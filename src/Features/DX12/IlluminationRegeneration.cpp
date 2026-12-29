#include "IlluminationRegeneration.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "Globals.h"
#include "GpuPass.h"
#include "IlluminationSettings.h"
#include "NativePipelineStartup.h"
#include "NativeResourceUpload.h"
#include "NativeShaders.h"
#include "Utils/FileSystem.h"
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
		enum TextureSlot : UINT
		{
			Depth,
			Motion,
			Normals,
			SpecularAlbedo,
			DiffuseAlbedo,
			DiffuseIn,
			DiffuseOut,
			TextureCount
		};
		constexpr UINT kUavCount = 2 + TextureCount;
		static_assert(DiffuseOut + 1 == TextureCount);

		struct Constants
		{
			uint32_t width, height, checker, frame, resolve, stride, targetWidth, targetHeight;
		};
		constexpr uint32_t kPack = 0, kApply = 1, kTrackDepth = 2;
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);

		constexpr uint32_t kIndirectDiffuse = FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE;

		constexpr DXGI_FORMAT Format(UINT slot)
		{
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

		struct RegenerationProgram : IlluminationFilter
		{
			ffxFunctions api{};

			void Open()
			{
				static const auto functions = [] {
					auto loader = LoadProvider("amd_fidelityfx_loader_dx12.dll");
					ffxFunctions result{};
					ffxLoadFunctions(&result, loader.get());
					if (!result.CreateContext || !result.DestroyContext || !result.Dispatch || !result.Configure)
						throw std::runtime_error("incomplete FidelityFX loader");
					auto denoiser = LoadProvider("amd_fidelityfx_denoiser_dx12.dll");
					// The loader caches provider entry points beyond context destruction, so both DLLs must stay resident until exit.
					(void)loader.release();
					(void)denoiser.release();
					return result;
				}();
				api = functions;
			}
		};

		struct Context
		{
			ffxContext context = nullptr;
			PfnFfxDestroyContext destroy = nullptr;
			std::array<winrt::com_ptr<ID3D12Resource>, TextureCount> textures;
			std::array<FfxApiResource, TextureCount> resources{};
			std::array<D3D12_RESOURCE_BARRIER, TextureCount> packed{};
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			FfxApiDimensions2D size{};
			bool checker = false, failed = false, hasHistory = false;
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
					logger::warn("[Raytraced Illumination] FSR RR rejected GI settings. Using native denoising.");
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
				query.signalFlags = kIndirectDiffuse;
				query.checkerboardSignalFlags = checker ? kIndirectDiffuse : 0u;
				query.gpuMemoryUsage = &usage;
				if (api.Query && api.Query(nullptr, &query.header) == FFX_API_RETURN_OK && usage.totalUsageInBytes)
					return usage.totalUsageInBytes;
				constexpr uint64_t kEstimatedBytesPerPixel = 256;
				constexpr uint64_t kFixedAllowance = 128 * VideoMemoryBudget::kMiB;
				return uint64_t(size.width) * size.height * kEstimatedBytesPerPixel + kFixedAllowance;
			}

			void Prepare(const ffxFunctions& api, ID3D12Device* device, bool checkerboard, uint32_t width, uint32_t height)
			{
				constexpr UINT kMinimumProviderExtent = 64;
				if (width < kMinimumProviderExtent || height < kMinimumProviderExtent)
					throw std::runtime_error("trace grid too small for FidelityFX");
				checker = checkerboard;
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
				add(DiffuseIn, checker ? size.width / 2 : size.width);
				add(DiffuseOut, size.width);
				if (bytes > VideoMemoryBudget::Query(device, 0).effectiveBytes)
					DX::ThrowIfFailed(E_OUTOFMEMORY);

				ffxCreateBackendDX12Desc backend{};
				backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backend.device = device;
				ffxCreateContextDescDenoiser create{};
				create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
				create.header.pNext = &backend.header;
				create.version = FFX_DENOISER_VERSION;
				create.maxRenderSize = size;
				create.signalFlags = kIndirectDiffuse;
				create.checkerboardSignalFlags = checker ? kIndirectDiffuse : 0u;
				destroy = api.DestroyContext;
				const auto status = api.CreateContext(&context, &create.header, nullptr);
				if (status == FFX_API_RETURN_ERROR_MEMORY)
					DX::ThrowIfFailed(E_OUTOFMEMORY);
				if (status != FFX_API_RETURN_OK || !context)
					throw std::runtime_error(std::format("FidelityFX context creation failed ({})", uint32_t(status)));

				for (UINT i = 0; i < TextureCount; ++i) {
					textures[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descs[i],
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::RayRegeneration");
					auto* texture = textures[i].get();
					resources[i] = ffxApiGetResourceDX12(texture, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
					packed[i] = CD3DX12_RESOURCE_BARRIER::UAV(texture);
				}
				logger::info("[Raytraced Illumination] FSR RR GI at {}x{}, checkerboard {}, estimated {} MiB.",
					width, height, checker, bytes / VideoMemoryBudget::kMiB);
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
				for (auto* output : { inputs.diffuse, inputs.distances })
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
				ffxDispatchDescDenoiserIndirectDiffuse diffuse{};
				diffuse.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_DIFFUSE;
				diffuse.signal.input = resources[DiffuseIn];
				diffuse.signal.output = resources[DiffuseOut];
				diffuse.signal.checkerboardOrigin = checker ? frame & 1u : 0u;
				dispatch.header.pNext = &diffuse.header;
				// Protect the prior resolve's output read when reusing the same provider texture.
				commands->ResourceBarrier(UINT(DiffuseOut) + UINT(hasHistory), packed.data());
				const auto status = api.Dispatch(&context, &dispatch.header);
				if (status != FFX_API_RETURN_OK) {
					failed = true;
					logger::warn("[Raytraced Illumination] FSR RR GI dispatch failed (FFX {}). Using native denoising.", uint32_t(status));
					return false;
				}
				commands->ResourceBarrier(1, &packed[DiffuseOut]);
				hasHistory = true;
				lastFrame = frame;
				lastScope = scope;
				return true;
			}
		};
	}

	Startup::Program Startup::BuildRegeneration(ID3D12Device* device, bool)
	{
		IlluminationFilter result;
		result.Load(device, 1, kUavCount, kWords, Shaders::kRegeneration, L"RaytracedIllumination::Regeneration");
		return { std::move(result.root), std::move(result.pipeline) };
	}

	struct IlluminationRegeneration::State
	{
		std::shared_ptr<RegenerationProgram> program;
		std::unique_ptr<Context> context;
		uint32_t checker = 0, quarter = 0, width = 0, height = 0;

		void Initialize(ID3D12Device* device, const IlluminationFilterInputs& inputs, const State* previous)
		{
			const auto desc = inputs.diffuse->GetDesc();
			width = UINT(desc.Width);
			height = desc.Height;
			if (!width || !height || inputs.receivers->GetDesc().DepthOrArraySize < kIlluminationRRInputLayers)
				throw std::runtime_error("missing raster guides");
			for (auto* surface : { inputs.receivers, inputs.diffuse, inputs.distances }) {
				const auto d = surface->GetDesc();
				if (d.Width != width || d.Height != height || d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
					throw std::runtime_error("incompatible regeneration surfaces");
			}
			if (previous)
				program = previous->program;
			if (!program) {
				auto loaded = std::make_shared<RegenerationProgram>();
				loaded->Open();
				auto prepared = Startup::AcquireOrBuild(device, Startup::Stage::Regeneration, Startup::BuildRegeneration);
				loaded->root = std::move(prepared.root);
				loaded->pipeline = std::move(prepared.pipeline);
				program = std::move(loaded);
			}

			auto prepared = std::make_unique<Context>();
			prepared->Prepare(program->api, device, checker != 0,
				quarter ? ReceiverExtent(width) : width, quarter ? ReceiverExtent(height) : height);
			prepared->Bind(device, inputs);
			context = std::move(prepared);
		}

		uint32_t Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs)
		{
			const auto& trace = inputs.settings->giTrace;
			if (!context || context->failed || !context->Configure(program->api, trace.fsr))
				return 0;
			const auto* graphics = globals::game::graphicsState;
			const uint32_t stride = trace.quarter ? kIlluminationScale : 1;
			const auto columns = stride == 1 ? width : ReceiverExtent(width);
			const auto rows = context->size.height;
			const auto lane = QuarterLane(inputs.frame, trace.checkerboard, kDiffuseLane);
			const auto jitter = [stride](float projection, UINT extent, UINT offset) {
				const float shift = stride == 1 ? 0.f : (0.5f - float(offset)) / float(stride);
				return projection * float(extent) * 0.5f + shift;
			};
			const float jitterX = jitter(graphics->projectionPosScaleX, columns, lane % kIlluminationScale);
			const float jitterY = jitter(-graphics->projectionPosScaleY, rows, lane / kIlluminationScale);
			const auto run = [&](uint32_t resolve) {
				const Constants params{ columns, rows, checker, inputs.frame, resolve, stride, width, height };
				ID3D12DescriptorHeap* heaps[]{ context->heap.get() };
				commands->SetDescriptorHeaps(1, heaps);
				commands->SetComputeRootSignature(program->root.get());
				commands->SetPipelineState(program->pipeline.get());
				commands->SetComputeRootDescriptorTable(0, context->heap->GetGPUDescriptorHandleForHeapStart());
				commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
				commands->Dispatch(((resolve == kApply ? width : context->size.width) + kIlluminationGroup - 1) / kIlluminationGroup,
					((resolve == kApply ? height : rows) + kIlluminationGroup - 1) / kIlluminationGroup, 1);
			};
			run(kTrackDepth);
			const std::array tracked{ context->packed[Depth], context->packed[Motion] };
			commands->ResourceBarrier(UINT(tracked.size()), tracked.data());
			run(kPack);
			const bool reset = (inputs.resetSignals & kHitGI) != 0;
			if (!context->Dispatch(program->api, commands, inputs.frame, inputs.scope, reset, jitterX, jitterY, globals::game::frameBufferCached.nonVR))
				return 0;
			run(kApply);
			return kHitGI;
		}
	};

	uint32_t IlluminationRegeneration::Record(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
		const IlluminationFilterInputs& inputs, std::shared_ptr<void>& retain) noexcept
	{
		retain.reset();
		const uint32_t signals = inputs.signals & kHitGI;
		const uint32_t checker = inputs.checker & signals;
		if (!signals || !inputs.receivers || !inputs.diffuse || !inputs.distances) {
			active.reset();
			retry = {};
			return 0;
		}
		const auto quarter = inputs.quarter & signals;
		const FilterRetry::Variant variant{ signals, checker, quarter };
		if (retry.Blocked(variant))
			return 0;
		CS_GPU_PASS("RaytracedIllumination::RayRegeneration");
		try {
			if (!active || active->checker != checker || active->quarter != quarter) {
				auto next = std::make_shared<State>();
				next->checker = checker;
				next->quarter = quarter;
				next->Initialize(device, inputs, active.get());
				active = std::move(next);
				retry = {};
			}
			retain = active;
			return active->Dispatch(commands, inputs);
		} catch (...) {
			active.reset();
			retry.Fail(variant, "FSR RR unavailable for GI. Using native denoising.");
			return 0;
		}
	}
}
