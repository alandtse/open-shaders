#include "IlluminationRegeneration.h"

#include "../../../package/Shaders/Common/RaytracedIllumination.hlsli"
#include "Globals.h"
#include "GpuPass.h"
#include "NativeResourceUpload.h"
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
		constexpr uint32_t kAll = kIlluminationRRGI | kIlluminationRRSpecular;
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
			TextureCount
		};
		constexpr UINT kUavCount = 3 + TextureCount;

		struct Constants
		{
			uint32_t width, height, signals, checker, frame, resolve;
		};
		constexpr UINT kWords = sizeof(Constants) / sizeof(uint32_t);

		constexpr uint32_t ToSdkSignals(uint32_t signals)
		{
			uint32_t flags = 0;
			if (signals & kIlluminationRRGI)
				flags |= FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE;
			if (signals & kIlluminationRRSpecular)
				flags |= FFX_DENOISER_SIGNAL_INDIRECT_SPECULAR;
			return flags;
		}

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

		struct Context
		{
			ffxContext context = nullptr;
			PfnFfxDestroyContext destroy = nullptr;
			std::array<winrt::com_ptr<ID3D12Resource>, TextureCount> textures;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			FfxApiDimensions2D size{};
			uint32_t signals = 0, checker = 0;
			bool failed = false;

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

			void Prepare(const ffxFunctions& api, ID3D12Device* device, const IlluminationFilterInputs& inputs,
				uint32_t mask, uint32_t width, uint32_t height)
			{
				signals = mask;
				checker = mask & inputs.checker;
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
				const auto addSignal = [&](uint32_t bit, UINT input, UINT output) {
					if (signals & bit) {
						add(input, checker & bit ? size.width / 2 : size.width);
						add(output, size.width);
					}
				};
				addSignal(kIlluminationRRGI, DiffuseIn, DiffuseOut);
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

				for (UINT i = 0; i < TextureCount; ++i)
					if (descs[i].Width)
						textures[i] = Util::CreateNativeResource(device, D3D12_HEAP_TYPE_DEFAULT, descs[i],
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RaytracedIllumination::RayRegeneration");
				Bind(device, inputs);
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
				uint32_t frame, bool reset, float jitterX, float jitterY)
			{
				const auto resource = [&](UINT slot) {
					return ffxApiGetResourceDX12(textures[slot].get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
				};
				ffxDispatchDescDenoiser dispatch{};
				dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER;
				dispatch.commandList = commands;
				dispatch.linearDepth = resource(Depth);
				dispatch.motionVectors = resource(Motion);
				dispatch.normals = resource(Normals);
				dispatch.specularAlbedo = resource(SpecularAlbedo);
				dispatch.diffuseAlbedo = resource(DiffuseAlbedo);
				dispatch.motionVectorScale = { 1.f, 1.f, 1.f };
				dispatch.jitterOffsets = { jitterX, jitterY };
				const auto& camera = globals::game::frameBufferCached.nonVR;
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
				if (reset)
					dispatch.flags |= FFX_DENOISER_DISPATCH_RESET;
				ffxDispatchDescDenoiserIndirectDiffuse diffuse{};
				ffxDispatchDescDenoiserIndirectSpecular specular{};
				auto* tail = &dispatch.header;
				const auto append = [&](auto& item, ffxStructType_t type, uint32_t bit, UINT input, UINT output) {
					if (!(signals & bit))
						return;
					item.header.type = type;
					item.signal.input = resource(input);
					item.signal.output = resource(output);
					item.signal.checkerboardOrigin = (checker & bit) ? frame & 1u : 0u;
					tail->pNext = &item.header;
					tail = &item.header;
				};
				append(diffuse, FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_DIFFUSE, kIlluminationRRGI, DiffuseIn, DiffuseOut);
				append(specular, FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_SPECULAR, kIlluminationRRSpecular, SpecularIn, SpecularOut);
				const auto status = api.Dispatch(&context, &dispatch.header);
				if (status != FFX_API_RETURN_OK) {
					failed = true;
					logger::warn("[Raytraced Illumination] FSR RR dispatch failed for mask {} (FFX {}). Using native denoising.", signals, uint32_t(status));
				}
				return !failed;
			}
		};
	}

	struct IlluminationRegeneration::State : IlluminationFilter
	{
		Module loader, provider;
		ffxFunctions api{};
		std::array<std::optional<Context>, 2> contexts;
		bool separateGuides = false, valid = false;
		uint32_t signals = 0, checker = 0, width = 0, height = 0, lastFrame = 0, lastScope = 0;

		void Initialize(ID3D12Device* device, const IlluminationFilterInputs& inputs)
		{
			loader = LoadProvider("amd_fidelityfx_loader_dx12.dll");
			ffxLoadFunctions(&api, loader.get());
			if (!api.CreateContext || !api.DestroyContext || !api.Dispatch)
				throw std::runtime_error("incomplete FidelityFX loader");
			provider = LoadProvider("amd_fidelityfx_denoiser_dx12.dll");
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
			Load(device, 1, kUavCount, kWords, "IlluminationRegeneration.dxil", L"RaytracedIllumination::Regeneration");

			const auto prepare = [&](std::optional<Context>& context, uint32_t requested) {
				try {
					context.emplace().Prepare(api, device, inputs, requested, width, height);
				} catch (const std::exception& e) {
					context.reset();
					logger::warn("[Raytraced Illumination] FSR RR setup failed for mask {}: {}. Using native denoising.", requested, e.what());
				}
			};
			// Water and the opaque receiver beneath it have different depth and motion.
			prepare(contexts[0], separateGuides ? kIlluminationRRGI : signals);
			if (separateGuides)
				prepare(contexts[1], kIlluminationRRSpecular);
		}

		uint32_t Dispatch(ID3D12GraphicsCommandList* commands, const IlluminationFilterInputs& inputs)
		{
			if (!contexts[0] && !contexts[1])
				return 0;
			const bool reset = !valid || inputs.reset || lastFrame + 1 != inputs.frame || lastScope != inputs.scope;
			valid = true;
			lastFrame = inputs.frame;
			lastScope = inputs.scope;
			const auto* graphics = globals::game::graphicsState;
			constexpr float kSampleOffset = 0.5f * (kIlluminationScale - 1) / kIlluminationScale;
			const float jitterX = graphics->projectionPosScaleX * float(width) * 0.5f + kSampleOffset;
			const float jitterY = -graphics->projectionPosScaleY * float(height) * 0.5f + kSampleOffset;

			const auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			uint32_t success = 0;
			for (auto& entry : contexts) {
				if (!entry || entry->failed)
					continue;
				auto& context = *entry;
				const auto run = [&](uint32_t resolve) {
					const Constants params{ width, height, context.signals, context.checker, inputs.frame, resolve };
					ID3D12DescriptorHeap* heaps[]{ context.heap.get() };
					commands->SetDescriptorHeaps(1, heaps);
					commands->SetComputeRootSignature(root.get());
					commands->SetPipelineState(pipeline.get());
					commands->SetComputeRootDescriptorTable(0, context.heap->GetGPUDescriptorHandleForHeapStart());
					commands->SetComputeRoot32BitConstants(1, kWords, &params, 0);
					commands->Dispatch((context.size.width + kIlluminationGroup - 1) / kIlluminationGroup,
						(height + kIlluminationGroup - 1) / kIlluminationGroup, 1);
				};
				commands->ResourceBarrier(1, &barrier);
				run(0);
				commands->ResourceBarrier(1, &barrier);
				const bool ok = context.Dispatch(api, commands, inputs.frame, reset, jitterX, jitterY);
				commands->ResourceBarrier(1, &barrier);
				if (ok) {
					run(1);
					commands->ResourceBarrier(1, &barrier);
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
			const bool separate = inputs.waterReflections && signals == kAll;
			if (!active || active->signals != signals || active->checker != checker || active->separateGuides != separate) {
				active = std::make_shared<State>();
				active->signals = signals;
				active->checker = checker;
				active->separateGuides = separate;
				active->Initialize(device, inputs);
			}
			retain = active;
			return active->Dispatch(commands, inputs);
		} catch (const std::exception& e) {
			logger::warn("[Raytraced Illumination] FSR RR unavailable for mask {}: {}. Using native denoising.", signals, e.what());
			return 0;
		}
	}
}
