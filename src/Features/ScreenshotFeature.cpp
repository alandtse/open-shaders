// Screenshot Feature
// Non-blocking screenshot tool. GPU copy and readback run on the
// render thread; encoding and disk I/O run on a dedicated worker thread so
// capture does not stall the frame.

#include "Features/ScreenshotFeature.h"
#include "Features/Screenshot/SequenceCapture.h"
#include "Features/Screenshot/SequencePolicy.h"
#include "Features/Screenshot/Service.h"
#include "Utils/StringUtils.h"

#include <PCH.h>

#include "Features/HDRDisplay.h"
#include "Features/Screenshot/Avif.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/HdrPngMetadata.h"
#include "Utils/UILayout.h"

#define I18N_KEY_PREFIX "feature.screenshot."

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <shlobj.h>  // DROPFILES (CF_HDROP clipboard)
// Declarations only; the implementation lives in Utils/StbImageWriteImpl.c.
// stb_image.h precedes the HDR-PNG header for the stbi_us typedef.
#include <stb_image.h>
#include <stb_image_write.h>
#include <stb_image_write_hdr_png.h>

#include <format>
#include <fstream>
#include <functional>
#include <vector>

namespace
{
	// Capture source for the current runtime. SRV is non-owning - the texture's
	// lifetime is owned by the slot or a caller-held com_ptr.
	struct CaptureSource
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		ID3D11ShaderResourceView* uiSRV = nullptr;
		// kFRAMEBUFFER's SRV aliases the swap-chain backbuffer, which ImGui's DX11
		// backend can't sample directly. When true, the preview path copies through
		// the SRV-readable cache instead.
		bool needsPreviewCache = false;
		bool uiExcluded = false;
		const char* description = "(none)";
	};

	enum class UiMode
	{
		MenuDefault,
		Include,
		Exclude
	};

	struct CaptureStateGuard
	{
		ID3D11DeviceContext* context;
		ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		winrt::com_ptr<ID3D11ComputeShader> shader;
		ID3D11ClassInstance* instances[256]{};
		UINT instanceCount = ARRAYSIZE(instances);
		ID3D11ShaderResourceView* srvs[2]{};
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11Buffer> cb;

		explicit CaptureStateGuard(ID3D11DeviceContext* a_context) :
			context(a_context)
		{
			context->OMGetRenderTargets(ARRAYSIZE(rtvs), rtvs, dsv.put());
			context->CSGetShader(shader.put(), instances, &instanceCount);
			context->CSGetShaderResources(0, ARRAYSIZE(srvs), srvs);
			context->CSGetUnorderedAccessViews(0, 1, uav.put());
			context->CSGetConstantBuffers(0, 1, cb.put());
			context->OMSetRenderTargets(0, nullptr, nullptr);
			ID3D11UnorderedAccessView* nullUAV = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		}

		~CaptureStateGuard()
		{
			ID3D11ShaderResourceView* nullSRVs[2]{};
			context->CSSetShaderResources(0, ARRAYSIZE(nullSRVs), nullSRVs);
			auto* savedUAV = uav.get();
			const UINT keepCounter = UINT32_MAX;
			context->CSSetUnorderedAccessViews(0, 1, &savedUAV, &keepCounter);
			context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, dsv.get());
			context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
			auto* savedCB = cb.get();
			context->CSSetConstantBuffers(0, 1, &savedCB);
			context->CSSetShader(shader.get(), instances, instanceCount);
			for (auto* rtv : rtvs)
				if (rtv)
					rtv->Release();
			for (auto* srv : srvs)
				if (srv)
					srv->Release();
			for (UINT i = 0; i < instanceCount; ++i)
				if (instances[i])
					instances[i]->Release();
		}
	};

	/** @brief Reads a completed staging copy on the render thread without waiting for the GPU. */
	HRESULT PopulateScratchImageFromStagingTexture(
		ID3D11DeviceContext* context,
		ID3D11Texture2D* stagingTexture,
		DXGI_FORMAT format,
		uint32_t width,
		uint32_t height,
		DirectX::ScratchImage& image)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (const HRESULT mapHr = context->Map(stagingTexture, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped); FAILED(mapHr)) {
			return mapHr;
		}
		if (!mapped.pData || mapped.RowPitch == 0) {
			context->Unmap(stagingTexture, 0);
			return E_FAIL;
		}

		const HRESULT initHr = image.Initialize2D(format, width, height, 1, 1);
		if (FAILED(initHr)) {
			context->Unmap(stagingTexture, 0);
			return initHr;
		}

		const auto* destImage = image.GetImage(0, 0, 0);
		if (!destImage) {
			context->Unmap(stagingTexture, 0);
			return E_FAIL;
		}

		// Driver-mapped region can be smaller than height * mapped.RowPitch
		// (alignment quirks, partial mappings). Cap by mapped.DepthPitch and
		// clamp each row's copy to whichever of source/dest pitches is smaller -
		// stepping past either side hits unmapped memory and the copy crashes
		// inside rep movsb (see crash 2026-05-19).
		const size_t bytesPerRow = std::min<size_t>(destImage->rowPitch, mapped.RowPitch);
		const size_t mappedDepth = mapped.DepthPitch != 0 ? mapped.DepthPitch :
		                                                    mapped.RowPitch * destImage->height;
		const size_t maxRowsBySize = mapped.RowPitch > 0 ? (mappedDepth / mapped.RowPitch) : 0;
		const size_t rowsToCopy = std::min<size_t>(destImage->height, maxRowsBySize);

		auto* destPixels = image.GetPixels();
		const auto* srcPixels = static_cast<const uint8_t*>(mapped.pData);

		// Initialize2D leaves the pixel buffer uninitialized. If the mapped
		// region is short (rowsToCopy < height) or narrow (bytesPerRow <
		// destImage->rowPitch), the gaps would otherwise read back as
		// undefined memory and SaveToWICFile would encode garbage. Zero-fill
		// up front so any uncopied bytes encode as deterministic black.
		std::memset(destPixels, 0, image.GetPixelsSize());

		for (size_t row = 0; row < rowsToCopy; ++row) {
			memcpy(
				destPixels + row * destImage->rowPitch,
				srcPixels + row * mapped.RowPitch,
				bytesPerRow);
		}

		context->Unmap(stagingTexture, 0);
		return S_OK;
	}

	void StripAlphaForBmp(DirectX::ScratchImage& image)
	{
		const DirectX::Image* firstImage = image.GetImage(0, 0, 0);
		if (!firstImage || firstImage->pixels == nullptr) {
			return;
		}

		const DXGI_FORMAT format = firstImage->format;
		if (format != DXGI_FORMAT_R8G8B8A8_UNORM &&
			format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
			format != DXGI_FORMAT_B8G8R8A8_UNORM &&
			format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
			return;
		}

		auto* pixels = image.GetPixels();
		const size_t rowPitch = firstImage->rowPitch;
		for (size_t y = 0; y < firstImage->height; ++y) {
			uint8_t* row = pixels + y * rowPitch;
			for (size_t x = 0; x < firstImage->width; ++x) {
				row[x * 4 + 3] = 0xFF;
			}
		}
	}

	// Tonemaps a linear RGB ScratchImage in-place: Reinhard c/(1+c), then gamma-2.2.
	void TonemapHdrToSrgb(DirectX::ScratchImage& image)
	{
		using namespace DirectX;
		DirectX::ScratchImage tonemapped;
		const HRESULT hr = TransformImage(
			image.GetImages(),
			image.GetImageCount(),
			image.GetMetadata(),
			[](XMVECTOR* outPixels, const XMVECTOR* inPixels, size_t width, size_t /*y*/) {
				const XMVECTOR one = XMVectorSplatOne();
				const XMVECTOR invGamma = XMVectorReplicate(1.0f / 2.2f);
				for (size_t i = 0; i < width; ++i) {
					XMVECTOR c = XMVectorMax(inPixels[i], XMVectorZero());
					const XMVECTOR rgb = XMVectorDivide(c, XMVectorAdd(c, one));
					const XMVECTOR gammaCorrected = XMVectorPow(rgb, invGamma);
					outPixels[i] = XMVectorSelect(gammaCorrected, c, g_XMSelect1110);
				}
			},
			tonemapped);
		if (SUCCEEDED(hr)) {
			image = std::move(tonemapped);
		}
	}

	const DirectX::Image* PrepareBmpImage(DirectX::ScratchImage& sourceImage, DirectX::ScratchImage& convertedImage)
	{
		if (sourceImage.GetMetadata().format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
			TonemapHdrToSrgb(sourceImage);
		}

		if (SUCCEEDED(DirectX::Convert(
				sourceImage.GetImages(),
				sourceImage.GetImageCount(),
				sourceImage.GetMetadata(),
				DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
				DirectX::TEX_FILTER_SRGB,
				0.0f,
				convertedImage))) {
			return convertedImage.GetImage(0, 0, 0);
		}

		return sourceImage.GetImage(0, 0, 0);
	}

	// Game-root-relative paths (e.g. "Screenshots") must be absolute for CF_HDROP / Discord.
	std::filesystem::path ResolveToAbsoluteGamePath(const std::filesystem::path& path)
	{
		if (path.is_absolute()) {
			return path;
		}
		wchar_t buffer[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
		if (length > 0 && length < MAX_PATH) {
			return std::filesystem::path(buffer).parent_path() / path;
		}
		std::error_code ec;
		return std::filesystem::absolute(path, ec);
	}

	bool CopyFilePathToClipboardHDrop(const std::wstring& absolutePath)
	{
		if (absolutePath.empty()) {
			return false;
		}

		const size_t pathChars = absolutePath.size();
		const size_t bytes = sizeof(DROPFILES) + (pathChars + 2) * sizeof(wchar_t);
		HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
		if (!hMem) {
			return false;
		}

		auto* drop = static_cast<DROPFILES*>(GlobalLock(hMem));
		if (!drop) {
			GlobalFree(hMem);
			return false;
		}

		drop->pFiles = sizeof(DROPFILES);
		drop->fWide = TRUE;

		auto* files = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(drop) + sizeof(DROPFILES));
		memcpy(files, absolutePath.c_str(), (pathChars + 1) * sizeof(wchar_t));

		GlobalUnlock(hMem);

		for (int attempt = 0; attempt < 8; ++attempt) {
			if (attempt > 0) {
				Sleep(1 << (attempt - 1));
			}
			if (!OpenClipboard(nullptr)) {
				continue;
			}
			EmptyClipboard();
			const bool placed = SetClipboardData(CF_HDROP, hMem) != nullptr;
			CloseClipboard();
			if (placed) {
				return true;
			}
		}

		GlobalFree(hMem);
		return false;
	}

	void RunOnMainThread(std::function<void()> fn)
	{
		if (auto* taskInterface = SKSE::GetTaskInterface()) {
			taskInterface->AddTask(std::move(fn));
		} else {
			fn();
		}
	}

	void CopySavedPathToClipboard(bool enabled, const std::filesystem::path& path)
	{
		if (!enabled || path.empty()) {
			return;
		}

		const auto absolutePath = ResolveToAbsoluteGamePath(path);
		std::error_code ec;
		if (!std::filesystem::exists(absolutePath, ec)) {
			logger::warn("Screenshot not found for clipboard: {}", Util::PathHelpers::ToUtf8(absolutePath));
			return;
		}
		if (std::filesystem::file_size(absolutePath, ec) == 0) {
			logger::warn("Screenshot file is empty, skipping clipboard: {}", Util::PathHelpers::ToUtf8(absolutePath));
			return;
		}

		if (!CopyFilePathToClipboardHDrop(absolutePath.wstring())) {
			logger::warn("Screenshot saved but clipboard copy failed.");
		}
	}

	// Resolves the slot's underlying texture, falling back to QueryInterface on
	// SRV/RTV when slot.texture is null (kFRAMEBUFFER on flat aliases the swap-
	// chain backbuffer that way). `holder` keeps the QI refcount alive across
	// the caller's use of the returned pointer.
	ID3D11Texture2D* ResolveSlotTexture(
		const RE::BSGraphics::RenderTargetData& slot,
		winrt::com_ptr<ID3D11Texture2D>& holder)
	{
		if (slot.texture) {
			return Util::AsReal(slot.texture);
		}
		auto resolveFromView = [&](ID3D11View* view) -> ID3D11Texture2D* {
			if (!view) {
				return nullptr;
			}
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			if (!resource) {
				return nullptr;
			}
			if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), holder.put_void()))) {
				return nullptr;
			}
			return holder.get();
		};
		if (auto* tex = resolveFromView(Util::AsReal(slot.SRV))) {
			return tex;
		}
		return resolveFromView(Util::AsReal(slot.RTV));
	}

	// ApplyHDR has encoded the back buffer before the actual Present.
	ID3D11Texture2D* ResolveDisplayedBackBuffer(winrt::com_ptr<ID3D11Texture2D>& holder)
	{
		auto& upscaling = globals::features::upscaling;
		if (upscaling.d3d12SwapChainActive &&
			upscaling.dx12SwapChain.swapChainBufferWrapped &&
			upscaling.dx12SwapChain.swapChainBufferWrapped->resource11) {
			holder.copy_from(upscaling.dx12SwapChain.swapChainBufferWrapped->resource11);
			return holder.get();
		}

		if (!globals::d3d::swapChain) {
			return nullptr;
		}

		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		if (FAILED(globals::d3d::swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), backBuffer.put_void()))) {
			return nullptr;
		}
		holder = std::move(backBuffer);
		return holder.get();
	}

	bool IsFlatHdrScreenshotCapture()
	{
		return !globals::game::isVR &&
		       globals::features::hdrDisplay.loaded &&
		       globals::features::hdrDisplay.settings.enableHDR;
	}

	// Picks the capture source:
	//   VR                 -> kTOTAL (final SBS composite submitted to the HMD).
	//   HDR + CS menu open -> clean HDR composite (no UI, no menu blur).
	//   HDR enabled        -> swap-chain back buffer after ApplyHDR (PQ HDR10 / PQ float).
	//   Flat SDR           -> kFRAMEBUFFER (tonemapped UNORM).
	// forCapture: post-blur screenshot uses the snapshot; pre-blur preview uses hdrTexture.
	CaptureSource SelectCaptureSource(winrt::com_ptr<ID3D11Texture2D>& holder, bool forCapture, UiMode uiMode = UiMode::MenuDefault)
	{
		CaptureSource src;
		auto* renderer = globals::game::renderer;
		if (!renderer) {
			return src;
		}

		if (globals::game::isVR) {
			// Real object is VR-sized (kVRTOTAL) here; the multi-runtime build's
			// compile-time array type stays kTOTAL-sized.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warray-bounds"
			auto& slot = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kVR_FRAMEBUFFER];
#pragma clang diagnostic pop
			src.texture = ResolveSlotTexture(slot, holder);
			src.srv = Util::AsReal(slot.SRV);
			src.description = "kVR_FRAMEBUFFER (VR final composite)";
			return src;
		}

		if (IsFlatHdrScreenshotCapture()) {
			// Recompose from the clean scene with no UI buffer.
			auto& hdr = globals::features::hdrDisplay;
			if (!hdr.hdrTexture || !hdr.outputTexture || !hdr.hdrDataCB || !hdr.GetHDROutputCS())
				return src;

			const bool wantClean = uiMode == UiMode::Exclude || (uiMode == UiMode::MenuDefault && Menu::GetSingleton()->IsEnabled);
			if (wantClean && hdr.outputTexture && hdr.outputTexture->srv) {
				ID3D11ShaderResourceView* sceneSRV =
					(forCapture && hdr.IsCleanSceneCaptureFresh()) ? hdr.cleanSceneCapture->srv.get() :
																	 (hdr.hdrTexture ? hdr.hdrTexture->srv.get() : nullptr);
				if (sceneSRV) {
					if (ID3D11Texture2D* clean = hdr.ComposeCleanCapture(sceneSRV, /*sdrPreview=*/!forCapture)) {
						src.texture = clean;
						src.srv = hdr.outputTexture->srv.get();
						src.needsPreviewCache = false;
						src.uiExcluded = true;
						src.description = "HDR clean composite (no UI, no menu blur)";
						return src;
					}
				}
			}
		}

		if (!IsFlatHdrScreenshotCapture() && uiMode != UiMode::Include) {
			if (auto* clean = globals::features::screenshotFeature.GetFreshCleanScene()) {
				src.texture = clean;
				src.uiExcluded = true;
				src.description = "Pre-UI scene snapshot (no HUD, no menu blur)";
				return src;
			}
		}

		auto& upscaling = globals::features::upscaling;
		if (IsFlatHdrScreenshotCapture() || upscaling.d3d12SwapChainActive) {
			src.texture = ResolveDisplayedBackBuffer(holder);
			if (uiMode == UiMode::Include && upscaling.d3d12SwapChainActive && globals::features::hdrDisplay.IsFGCompositingThisFrame()) {
				if (!upscaling.dx12SwapChain.swapChainBufferWrapped || !upscaling.dx12SwapChain.uiBufferWrapped)
					return {};
				src.srv = upscaling.dx12SwapChain.swapChainBufferWrapped->srv;
				src.uiSRV = upscaling.dx12SwapChain.uiBufferWrapped->srv;
			}
			src.needsPreviewCache = true;
			src.description = "Swap chain back buffer (display composite)";
			return src;
		}

		auto& slot = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];
		src.texture = ResolveSlotTexture(slot, holder);
		src.srv = Util::AsReal(slot.SRV);
		src.needsPreviewCache = true;
		src.description = "kFRAMEBUFFER";
		return src;
	}

	// True when our hotkey is the single PrintScreen key vanilla binds. Anything
	// else (different key, chord, modifier) means the user wants both ours and
	// vanilla independently.
	bool HotkeyCollidesWithVanilla()
	{
		const auto& combo = Menu::GetSingleton()->GetSettings().ScreenshotKey;
		return combo.size() == 1 &&
		       combo[0].GetDevice() == InputDeviceType::Keyboard &&
		       combo[0].GetKey() == VK_SNAPSHOT;
	}

	std::filesystem::path BuildScreenshotPath(const std::string& screenshotPath, const char* extension)
	{
		SYSTEMTIME st;
		GetLocalTime(&st);
		char buf[80];
		snprintf(buf, sizeof(buf), "OS_%04d-%02d-%02d_%02d-%02d-%02d_%03d%s",
			st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond,
			st.wMilliseconds,
			extension);
		return ResolveToAbsoluteGamePath(Util::PathHelpers::FromUtf8(screenshotPath) / buf);
	}

	// JxlColorEncoding code points the stb HDR-PNG writer signals via cICP/iCCP.
	// 9 = BT.2100/BT.2020 primaries, 16 = PQ transfer (the combo that makes the
	// writer embed the PQ ICC profile). Our HDR capture is already BT.2020 PQ.
	constexpr unsigned char kPrimariesBT2100 = 9;
	constexpr unsigned char kTransferPQ = 16;

	// The HDR composite back buffer is already BT.2020 PQ in one of these formats;
	// anything else takes the SDR save path.
	bool IsHdrCaptureFormat(DXGI_FORMAT format)
	{
		return format == DXGI_FORMAT_R10G10B10A2_UNORM ||
		       format == DXGI_FORMAT_R16G16B16A16_FLOAT;
	}

	// Quantize a 16-bit PQ sample to `bits` significant bits (file-size knob mirroring
	// the old encoder's hdrPngBitDepth). bits >= 16 is a no-op.
	inline uint16_t QuantizePqSample(uint16_t v, int bits)
	{
		if (bits >= 16) {
			return v;
		}
		const int drop = 16 - bits;
		const uint32_t bias = 1u << (drop - 1);
		const uint32_t r = ((static_cast<uint32_t>(v) + bias) >> drop) << drop;
		return static_cast<uint16_t>(r > 0xFFFFu ? 0xFFFFu : r);
	}

	// stbi_write_func: accumulate the encoded PNG into a byte buffer so we can splice
	// the cLLi metadata chunk in before writing to disk.
	void StbWriteToVector(void* context, void* data, int size)
	{
		auto* out = static_cast<std::vector<uint8_t>*>(context);
		const auto* bytes = static_cast<const uint8_t*>(data);
		out->insert(out->end(), bytes, bytes + size);
	}

	// Build a tight RGB uint16 buffer. The capture is already BT.2020 PQ, so this only
	// expands bit depth (no colour transform) and applies quantization. comp = 3.
	bool BuildPqRgb16(const DirectX::Image& image, DXGI_FORMAT format, int bits, std::vector<uint16_t>& outRgb)
	{
		const size_t w = image.width, h = image.height;
		outRgb.resize(w * h * 3);
		const uint8_t* srcRow = image.pixels;
		size_t o = 0;

		if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
			for (size_t y = 0; y < h; ++y) {
				const uint16_t* px = reinterpret_cast<const uint16_t*>(srcRow);
				for (size_t x = 0; x < w; ++x, px += 4) {
					for (int c = 0; c < 3; ++c) {
						float f = DirectX::PackedVector::XMConvertHalfToFloat(px[c]);
						f = f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
						outRgb[o++] = QuantizePqSample(static_cast<uint16_t>(f * 65535.0f + 0.5f), bits);
					}
				}
				srcRow += image.rowPitch;
			}
		} else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
			for (size_t y = 0; y < h; ++y) {
				const uint32_t* px = reinterpret_cast<const uint32_t*>(srcRow);
				for (size_t x = 0; x < w; ++x) {
					const uint32_t p = px[x];
					const uint32_t ch[3] = { p & 0x3FFu, (p >> 10) & 0x3FFu, (p >> 20) & 0x3FFu };
					for (int c = 0; c < 3; ++c) {
						outRgb[o++] = QuantizePqSample(static_cast<uint16_t>((ch[c] * 65535u + 511u) / 1023u), bits);
					}
				}
				srcRow += image.rowPitch;
			}
		} else {
			return false;
		}
		return true;
	}

	bool SaveHdrPng(
		const DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		int quantizationBits,
		DXGI_FORMAT format)
	{
		const DirectX::Image* firstImage = image.GetImage(0, 0, 0);
		if (!firstImage || !IsHdrCaptureFormat(format) || firstImage->format != format) {
			return false;
		}

		std::vector<uint16_t> rgb;
		if (!BuildPqRgb16(*firstImage, format, quantizationBits, rgb)) {
			return false;
		}

		// Encode into memory so we can splice in the cLLi metadata chunk (the stb
		// writer emits cICP/sBIT/iCCP/cHRM but not content-light-level).
		std::vector<uint8_t> png;
		const int ok = stbi_write_hdr_png_to_func(
			&StbWriteToVector, &png,
			static_cast<int>(firstImage->width),
			static_cast<int>(firstImage->height),
			3, rgb.data(), 0,
			kPrimariesBT2100, kTransferPQ);
		if (ok == 0 || png.empty()) {
			return false;
		}

		// The stb writer hard-codes sBIT=16; rewrite it to the real quantized
		// significant-bit depth so the chunk doesn't over-claim precision.
		Util::HdrPng::PatchSbitChunk(png, static_cast<uint8_t>(std::clamp(quantizationBits, 1, 16)));

		// Best-effort static HDR metadata (mDCv mastering display + cLLi content light
		// level); skip silently if a splice fails so a valid PNG still ships.
		Util::HdrPng::InsertChunkBeforeIdat(png, Util::HdrPng::BuildMdcvChunk());
		const auto cll = Util::HdrPng::ComputeContentLightLevel(
			rgb.data(), static_cast<size_t>(firstImage->width) * firstImage->height);
		Util::HdrPng::InsertChunkBeforeIdat(png, Util::HdrPng::BuildClliChunk(cll));

		std::ofstream os(outputPath, std::ios::binary);
		if (!os) {
			return false;
		}
		os.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
		// Close before checking state: close() flushes, and a flush/write error
		// (e.g. disk full) only surfaces on the stream after the final flush.
		os.close();
		const bool success = static_cast<bool>(os);
		if (!success) {
			// Don't leave a truncated PNG behind on a partial write/flush failure.
			std::error_code ec;
			std::filesystem::remove(outputPath, ec);
		}
		return success;
	}

	/** @brief Removes the cICP chunk from a PNG; Discord misreads it, while the iCCP profile still describes the HDR colour space. */
	bool StripPngCicpChunk(const std::filesystem::path& path)
	{
		constexpr size_t kPngSignatureSize = 8;
		constexpr size_t kChunkTypeOffset = 4;
		constexpr size_t kChunkOverhead = 12;  // length + type + CRC

		std::error_code ec;
		const auto fileSize = std::filesystem::file_size(path, ec);
		if (ec) {
			return false;
		}
		std::string data(fileSize, '\0');
		{
			std::ifstream file(path, std::ios::binary);
			if (!file.read(data.data(), static_cast<std::streamsize>(data.size()))) {
				return false;
			}
		}

		for (size_t offset = kPngSignatureSize; offset + kChunkOverhead <= data.size();) {
			uint32_t length;
			std::memcpy(&length, &data[offset], sizeof(length));
			const size_t chunkSize = kChunkOverhead + _byteswap_ulong(length);
			const auto* type = &data[offset + kChunkTypeOffset];
			// cICP must precede IDAT, so stop there.
			if (offset + chunkSize > data.size() || std::memcmp(type, "IDAT", 4) == 0) {
				return false;
			}
			if (std::memcmp(type, "cICP", 4) == 0) {
				data.erase(offset, chunkSize);
				return Util::FileHelpers::WriteFileAtomically(path, data, "HDR screenshot");
			}
			offset += chunkSize;
		}
		return false;
	}

	bool SaveSdrScreenshot(
		DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		bool saveAsPng)
	{
		StripAlphaForBmp(image);
		DirectX::ScratchImage convertedImage;
		const DirectX::Image* saveImage = PrepareBmpImage(image, convertedImage);
		if (!saveImage) {
			return false;
		}

		const GUID& codec = saveAsPng ?
		                        DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG) :
		                        DirectX::GetWICCodec(DirectX::WIC_CODEC_BMP);
		const auto wicFlags = saveAsPng ? DirectX::WIC_FLAGS_FORCE_SRGB : DirectX::WIC_FLAGS_NONE;
		return SUCCEEDED(DirectX::SaveToWICFile(
			*saveImage,
			wicFlags,
			codec,
			outputPath.c_str()));
	}

	bool SaveScreenshotToDisk(
		DirectX::ScratchImage& image,
		const std::filesystem::path& outputPath,
		DXGI_FORMAT format,
		int hdrPngBitDepth,
		bool saveAsHdrPng,
		bool saveAsHdrAvif,
		bool saveAsSdrPng)
	{
		if (saveAsHdrAvif) {
			const auto* firstImage = image.GetImage(0, 0, 0);
			return firstImage && Screenshot::SaveHdrAvif(*firstImage, outputPath);
		}
		if (saveAsHdrPng) {
			return SaveHdrPng(image, outputPath, hdrPngBitDepth, format);
		}
		return SaveSdrScreenshot(image, outputPath, saveAsSdrPng);
	}

}

ScreenshotFeature::ScreenshotFeature() :
	sequenceCapture(std::make_unique<ScreenshotSequenceCapture>([] {
		ScreenshotSequenceCapture::DesktopFrame frame;
		if (IsFlatHdrScreenshotCapture()) {
			winrt::com_ptr<ID3D11Texture2D> holder;
			const auto source = SelectCaptureSource(holder, /*forCapture=*/false, UiMode::Exclude);
			if (source.uiExcluded) {
				frame.texture.copy_from(source.texture);
				frame.uiExcluded = true;
			}
			return frame;
		}
		ResolveDisplayedBackBuffer(frame.texture);
		return frame;
	})),
	sequenceFrameCount(OS::Capture::SequencePlan{}.frameCount)
{}

ScreenshotFeature::~ScreenshotFeature()
{
	StopWorkerThread();
}

bool ScreenshotFeature::IsInMenu() const
{
	return true;
}

void ScreenshotFeature::RegisterUxActions()
{
	if (auto* menu = globals::menu)
		menu->BindHotkeyAction("ScreenshotKey", [this]() {
			if (loaded)
				captureRequested = true;
		});
}

void ScreenshotFeature::PostPostLoad()
{
	ApplyVanillaScreenshotSetting();
	// fork: seed VR per-eye Subrect presets here, not in LoadSettings -- Feature::Load only
	// dispatches to LoadSettings when the JSON already has a settings block, so a fresh install
	// would skip a seed placed there. Left Eye first so it's the default (matches vanilla VR saves).
	if (globals::game::isVR) {
		subrect.SeedDefaultPresets({
			{ .name = "Left Eye", .uv = { 0.0f, 0.0f, 0.5f, 1.0f } },
			{ .name = "Right Eye", .uv = { 0.5f, 0.0f, 0.5f, 1.0f } },
			{ .name = "Full Frame", .uv = { 0.0f, 0.0f, 1.0f, 1.0f } },
		});
	}
}

void ScreenshotFeature::ApplyVanillaScreenshotSetting()
{
	// Toggles the in-memory value only; Skyrim.ini on disk is never rewritten.
	auto* setting = RE::GetINISetting("bAllowScreenShot:Display");
	if (!setting || setting->GetType() != RE::Setting::Type::kBool)
		return;
	if (!vanillaScreenshotDefault)
		vanillaScreenshotDefault = setting->GetBool();
	const bool allow = disableVanillaScreenshot ? false : *vanillaScreenshotDefault;
	if (setting->GetBool() != allow) {
		setting->data.b = allow;
		logger::info("[Screenshot] Vanilla screenshots {}", allow ? "enabled" : "disabled");
	}
}

void ScreenshotFeature::ClearShaderCache()
{
	compositeCS.Reset();
	compositeCSFailureLogged = false;
}

void ScreenshotFeature::SuppressVanillaMultiScreenshot() const
{
	// The engine's Multi-Screenshot toggle ignores bAllowScreenShot, so the queued request is cleared directly.
	if (!disableVanillaScreenshot)
		return;
	if (auto* controls = RE::MenuControls::GetSingleton(); controls && controls->screenshotHandler)
		controls->screenshotHandler->multiScreenshotQueued = false;
}

void ScreenshotFeature::LoadSettings(json& a_json)
{
	if (a_json.contains("ScreenshotPath"))
		screenshotPath = a_json["ScreenshotPath"];
	if (a_json.contains("ApplyCropToScreenshot"))
		applyCropToScreenshot = a_json["ApplyCropToScreenshot"];
	if (a_json.contains("HdrPngBitDepth"))
		hdrPngBitDepth = std::clamp<unsigned int>(a_json["HdrPngBitDepth"], 7u, 16u);
	if (a_json.contains("HdrUseAvif") && a_json["HdrUseAvif"].is_boolean())
		hdrUseAvif = a_json["HdrUseAvif"];
	if (a_json.contains("FixDiscordHdr") && a_json["FixDiscordHdr"].is_boolean())
		fixDiscordHdr = a_json["FixDiscordHdr"];
	if (a_json.contains("SdrUsePng"))
		sdrUsePng = a_json["SdrUsePng"];
	if (a_json.contains("CopyToClipboard"))
		copyToClipboard = a_json["CopyToClipboard"];
	if (a_json.contains("DisableVanillaScreenshot") && a_json["DisableVanillaScreenshot"].is_boolean())
		disableVanillaScreenshot = a_json["DisableVanillaScreenshot"];

	subrect.LoadSettings(a_json);
	ApplyVanillaScreenshotSetting();
}

void ScreenshotFeature::ApplyContextualDefaults(json& defaults) const
{
	auto crop = subrect;
	crop.LoadSettings(defaults);
	crop.SaveSettings(defaults);
}

void ScreenshotFeature::SaveSettings(json& a_json)
{
	a_json["ScreenshotPath"] = screenshotPath;
	a_json["ApplyCropToScreenshot"] = applyCropToScreenshot;
	a_json["HdrPngBitDepth"] = hdrPngBitDepth;
	a_json["HdrUseAvif"] = hdrUseAvif;
	a_json["FixDiscordHdr"] = fixDiscordHdr;
	a_json["SdrUsePng"] = sdrUsePng;
	a_json["CopyToClipboard"] = copyToClipboard;
	a_json["DisableVanillaScreenshot"] = disableVanillaScreenshot;
	subrect.SaveSettings(a_json);
}

void ScreenshotFeature::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("async_note"), "Capture and save run asynchronously without stalling the game."));

	const bool hdrCaptureAvailable = IsFlatHdrScreenshotCapture();

	if (hdrCaptureAvailable) {
		{
			const SettingsControl::ProxyScope proxy(&hdrUseAvif, 1.0f);
			int hdrFormat = hdrUseAvif ? 1 : 0;
			ImGui::RadioButton(T(TKEY("hdr_png"), "HDR PNG"), &hdrFormat, 0);
			ImGui::SameLine();
			ImGui::RadioButton(T(TKEY("hdr_avif"), "HDR AVIF"), &hdrFormat, 1);
			hdrUseAvif = hdrFormat != 0;
		}
		if (hdrUseAvif) {
			ImGui::TextWrapped("%s",
				T(TKEY("hdr_avif_note"),
					"Saves PQ/BT.2020 HDR with lossless 4:4:4 encoding. HDR10 pixels retain 10-bit precision; "
					"floating-point pixels are quantized to 12-bit. Encoding runs in the background and may take longer. "
					"Viewing requires HDR AVIF support."));
		} else {
			ImGui::TextWrapped("%s",
				T(TKEY("hdr_note"),
					"HDR enabled: saves the displayed frame as PNG with HDR10 metadata (48 bpp RGB, cICP/cLLi). "
					"Use an HDR-aware viewer such as Windows Photos (HDR on) or Special K SKIF."));
			ImGui::SliderInt(
				T(TKEY("hdr_bit_depth"), "HDR PNG bit depth"),
				reinterpret_cast<int*>(&hdrPngBitDepth),
				7,
				16,
				"%d-bit",
				ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"%s", T(TKEY("hdr_bit_depth_tooltip"),
							  "Quantization for the 48 bpp RGB PNG payload. 11-bit is a good default; "
							  "higher values increase file size with diminishing returns."));
			ImGui::Checkbox(T(TKEY("fix_discord_hdr"), "Fix Discord HDR screenshots"), &fixDiscordHdr);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"%s", T(TKEY("fix_discord_hdr_tooltip"),
							  "Removes the cICP tag from HDR PNGs, which Discord misreads and shows washed out.\n"
							  "The embedded ICC profile still describes the HDR colour space."));
		}
	} else {
		ImGui::TextWrapped("%s",
			T(TKEY("sdr_note"),
				"Enable HDR Display to capture HDR PNG or AVIF screenshots with HDR10 metadata. "
				"SDR captures use the lossless format selected below."));
	}

	if (Util::Button(T(TKEY("take_screenshot"), "Take Screenshot Now"))) {
		captureRequested = true;
	}
	ImGui::SameLine();
	ImGui::Checkbox(T(TKEY("apply_crop"), "Apply crop"), &applyCropToScreenshot);

	ImGui::SeparatorText(T(TKEY("output"), "Output"));

	ImGui::Checkbox(T(TKEY("copy_to_clipboard"), "Copy saved file to clipboard"), &copyToClipboard);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("copy_to_clipboard_tooltip"), "Places the saved screenshot on the clipboard as a file (paste in Explorer or attach in chat apps)."));

	if (!hdrCaptureAvailable) {
		const SettingsControl::ProxyScope proxy(&sdrUsePng, 1.0f);
		int sdrFormat = sdrUsePng ? 1 : 0;
		ImGui::RadioButton(T(TKEY("format_bmp"), "BMP (lossless)"), &sdrFormat, 0);
		ImGui::SameLine();
		ImGui::RadioButton(T(TKEY("format_png"), "PNG (lossless)"), &sdrFormat, 1);
		sdrUsePng = sdrFormat != 0;
	}

	char buf[260];
	strncpy_s(buf, sizeof(buf), screenshotPath.c_str(), _TRUNCATE);
	const auto& style = ImGui::GetStyle();
	const char* openLabel = T(TKEY("open"), "Open");
	const char* folderLabel = T(TKEY("folder"), "Folder");
	const float openWidth = ImGui::CalcTextSize(openLabel).x + style.FramePadding.x * 2.0f;
	const float folderWidth = ImGui::CalcTextSize(folderLabel).x;
	const float reservedWidth = openWidth + folderWidth + style.ItemSpacing.x * 2.0f;
	ImGui::SetNextItemWidth(std::max(ImGui::GetFrameHeight(), ImGui::GetContentRegionAvail().x - reservedWidth));
	if (ImGui::InputText("##ScreenshotFolder", buf, sizeof(buf))) {
		screenshotPath = buf;
	}
	Util::SameLineIfFits(openWidth);
	const bool canOpen = !screenshotPath.empty();
	ImGui::BeginDisabled(!canOpen);
	if (Util::Button(openLabel)) {
		const auto folder = ResolveToAbsoluteGamePath(Util::PathHelpers::FromUtf8(screenshotPath));
		Util::FileHelpers::EnsureDirectoryExists(folder);
		Util::FileHelpers::OpenWithShell(folder);
	}
	ImGui::EndDisabled();
	Util::SameLineIfFits(folderWidth);
	ImGui::Text("%s", folderLabel);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("folder_tooltip"),
							  "Relative paths resolve against the Skyrim install dir.\n"
							  "Absolute paths (e.g. D:\\Captures) save there directly."));
	}

	auto& menuSettings = Menu::GetSingleton()->GetSettings();
	Util::InputComboWidget(
		T(TKEY("hotkey"), "Hotkey"),
		menuSettings.ScreenshotKey,
		Menu::GetSingleton()->settingScreenshotKey,
		"Change##ScreenshotFeature");

	if (ImGui::Checkbox(T(TKEY("disable_vanilla"), "Disable vanilla screenshots"), &disableVanillaScreenshot))
		ApplyVanillaScreenshotSetting();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("disable_vanilla_tooltip"),
							  "Suppresses Skyrim's built-in PrintScreen capture while the game is running.\n"
							  "Skyrim.ini is not modified; unchecking restores its bAllowScreenShot value."));

	if (!disableVanillaScreenshot && vanillaScreenshotDefault.value_or(false) && HotkeyCollidesWithVanilla()) {
		Util::Text::WrappedWarning("%s",
			T(TKEY("hotkey_collision_vanilla"),
				"This hotkey collides with vanilla PrintScreen; both saves will fire. "
				"Enable \"Disable vanilla screenshots\" above, or pick a different hotkey."));
	}

	DrawSequenceSettings();
	ImGui::SeparatorText(T(TKEY("crop"), "Crop"));

	// Preview reflects what Capture() would save; asks next frame's pre-UI hook for a snapshot.
	previewVisible = true;
	CaptureStateGuard guard(globals::d3d::context);
	winrt::com_ptr<ID3D11Texture2D> previewTextureKeepAlive;
	const auto src = SelectCaptureSource(previewTextureKeepAlive, /*forCapture=*/false);

	ID3D11ShaderResourceView* previewView = src.srv;
	if (src.texture && (src.needsPreviewCache || !previewView)) {
		EnsurePreviewCache(src.texture);
		if (previewCacheSRV && previewCacheTexture) {
			globals::d3d::context->CopySubresourceRegion(
				previewCacheTexture.get(), 0, 0, 0, 0, src.texture, 0, nullptr);
			previewView = previewCacheSRV.get();
		}
	}

	subrect.DrawEditor(previewView, src.texture, 1.0f, 0.0f, Util::Subrect::OpaquePreviewBlendCallback);
}

void ScreenshotFeature::DrawSequenceSettings()
{
	ImGui::SeparatorText(T(TKEY("sequence"), "Frame sequence"));
	const bool active = sequenceCapture && sequenceCapture->IsActive();
	ImGui::BeginDisabled(active);
	ImGui::InputInt(T(TKEY("sequence_frames"), "Frames"), &sequenceFrameCount);
	ImGui::InputInt(T(TKEY("sequence_interval"), "Frame interval"), &sequenceIntervalFrames);
	ImGui::InputInt(T(TKEY("sequence_delay"), "Start delay (frames)"), &sequenceStartDelayFrames);
	sequenceStartDelayFrames = std::clamp(sequenceStartDelayFrames, 0, int(OS::Capture::MaximumSpanFrames));
	sequenceFrameCount = std::clamp(sequenceFrameCount, 1, int(OS::Capture::MaximumFrames));
	sequenceIntervalFrames = std::clamp(sequenceIntervalFrames, 1, int(OS::Capture::MaximumSpanFrames));
	ImGui::EndDisabled();
	ImGui::TextWrapped("%s", T(TKEY("sequence_note"), "Saves full native SDR images in the folder above, with both eyes in VR. Close the menu for an unobstructed capture. Cropping applies only to single screenshots."));
	auto dispatch = [this](json request) {
		request["contractMajor"] = 1;
		request["clientId"] = "screenshot-menu";
		request["commandId"] = OS::Capture::ServiceFoundation::NewId();
		const auto response = HandleSequenceRequest(request);
		if (!response.value("ok", false))
			throw std::runtime_error(response.at("error").value("message", "Sequence request failed"));
		const auto& result = request.at("action") == "status" ? response.at("result").at("active") : response.at("result");
		if (result.is_null())
			return response;
		uiSequenceId = result.at("requestId").get<std::string>();
		const auto state = result.at("state").get<std::string>();
		uiSequencePending = !OS::Capture::IsTerminalState(state);
		uiSequenceMessage = std::format("{}: {}/{} written, {} dropped, {} failed", state,
			result.at("written").get<uint32_t>(), result.at("requested").get<uint32_t>(),
			result.at("dropped").get<uint32_t>(), result.at("failed").get<uint32_t>());
		if (!result.value("error", std::string{}).empty())
			uiSequenceMessage += ": " + result.at("error").get<std::string>();
		return response;
	};
	try {
		ImGui::BeginDisabled(active || !loaded);
		const bool start = Util::Button(T(TKEY("sequence_start"), "Start sequence"));
		ImGui::EndDisabled();
		if (start) {
			const json sequence = {
				{ "frameCount", sequenceFrameCount }, { "useSettings", false },
				{ "schedule", { { "basis", "game_frames" }, { "intervalFrames", sequenceIntervalFrames }, { "startDelayFrames", sequenceStartDelayFrames } } },
				{ "capture", OS::Capture::NativeCaptureDescriptor(globals::game::isVR, ResolveToAbsoluteGamePath(std::filesystem::u8path(screenshotPath)), sdrUsePng) }
			};
			dispatch({ { "action", "sequence_start" }, { "sequence", sequence } });
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!active);
		const bool stop = Util::Button(T(TKEY("sequence_stop"), "Stop sequence"));
		ImGui::EndDisabled();
		if (stop) {
			const auto status = dispatch({ { "action", "status" } });
			if (!status.at("result").at("active").is_null())
				dispatch({ { "action", "sequence_stop" }, { "requestId", uiSequenceId } });
		}
		const auto now = std::chrono::steady_clock::now();
		if ((active || uiSequencePending) && now >= nextSequencePoll) {
			nextSequencePoll = now + std::chrono::seconds(1);
			if (active)
				dispatch({ { "action", "status" } });
			else if (!uiSequenceId.empty())
				dispatch({ { "action", "request_get" }, { "requestId", uiSequenceId } });
		}
	} catch (const std::exception& error) {
		uiSequenceMessage = error.what();
	}
	if (!uiSequenceMessage.empty())
		ImGui::TextWrapped("%s", uiSequenceMessage.c_str());
}

ID3D11ComputeShader* ScreenshotFeature::GetCompositeCS()
{
	return compositeCS.Get(L"Data\\Shaders\\Screenshot\\CompositeCS.hlsl", {}, "cs_5_0", "main", "Screenshot::Composite CS");
}

ID3D11Texture2D* ScreenshotFeature::CompositeCapture(ID3D11Texture2D* sourceTexture, ID3D11ShaderResourceView* sceneSRV, ID3D11ShaderResourceView* uiSRV)
{
	CS_GPU_PASS("Screenshot::Composite");
	if (!sourceTexture || !sceneSRV || !uiSRV)
		return nullptr;

	auto* computeShader = GetCompositeCS();
	if (!computeShader) {
		if (!compositeCS.Pending() && !compositeCSFailureLogged) {
			compositeCSFailureLogged = true;
			logger::error("Failed to compile screenshot compositor.");
		}
		return nullptr;
	}

	D3D11_TEXTURE2D_DESC desc{};
	sourceTexture->GetDesc(&desc);
	if (!compositeTexture || compositeTexture->desc.Width != desc.Width || compositeTexture->desc.Height != desc.Height || compositeTexture->desc.Format != desc.Format) {
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		auto texture = std::make_unique<Texture2D>(desc, "Screenshot::Composite");
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		texture->CreateSRV(srvDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		texture->CreateUAV(uavDesc);
		compositeTexture = std::move(texture);
	}

	auto* context = globals::d3d::context;
	ID3D11ShaderResourceView* srvs[2] = { sceneSRV, uiSRV };
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
	auto* uav = compositeTexture->uav.get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(computeShader, nullptr, 0);
	context->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
	srvs[0] = nullptr;
	srvs[1] = nullptr;
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
	uav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	return compositeTexture->resource.get();
}

void ScreenshotFeature::EnsurePreviewCache(ID3D11Texture2D* sourceTexture)
{
	if (!sourceTexture) {
		return;
	}
	D3D11_TEXTURE2D_DESC srcDesc{};
	sourceTexture->GetDesc(&srcDesc);

	// Reuse the cache when the source dimensions/format haven't changed.
	if (previewCacheTexture) {
		D3D11_TEXTURE2D_DESC cacheDesc{};
		previewCacheTexture->GetDesc(&cacheDesc);
		if (cacheDesc.Width == srcDesc.Width &&
			cacheDesc.Height == srcDesc.Height &&
			cacheDesc.Format == srcDesc.Format) {
			return;
		}
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
	}

	// SRV-readable copy. Match source format for CopySubresourceRegion compatibility.
	D3D11_TEXTURE2D_DESC cacheDesc = srcDesc;
	cacheDesc.MipLevels = 1;
	cacheDesc.ArraySize = 1;
	cacheDesc.SampleDesc.Count = 1;
	cacheDesc.SampleDesc.Quality = 0;
	cacheDesc.Usage = D3D11_USAGE_DEFAULT;
	cacheDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	cacheDesc.CPUAccessFlags = 0;
	cacheDesc.MiscFlags = 0;

	if (FAILED(globals::d3d::device->CreateTexture2D(&cacheDesc, nullptr, previewCacheTexture.put()))) {
		previewCacheTexture = nullptr;
		return;
	}
	Util::SetResourceName(previewCacheTexture.get(), "Screenshot::PreviewCache");
	if (FAILED(globals::d3d::device->CreateShaderResourceView(
			previewCacheTexture.get(), nullptr, previewCacheSRV.put()))) {
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
		return;
	}
	Util::SetResourceName(previewCacheSRV.get(), "Screenshot::PreviewCache SRV");
}

void ScreenshotFeature::Reset()
{
	if (previewCacheTexture && !Menu::GetSingleton()->IsOpen()) {
		previewCacheSRV = nullptr;
		previewCacheTexture = nullptr;
	}
}

bool ScreenshotFeature::RequestCapture(CaptureRequest request)
{
	{
		std::lock_guard lock(pendingRequestMutex);
		if (pendingRequest || (sequenceCapture && sequenceCapture->IsActive()))
			return false;
		pendingRequest = std::move(request);
	}
	return true;
}

void ScreenshotFeature::SnapshotCleanScene()
{
	const bool previewWanted = std::exchange(previewVisible, false);
	constexpr uint32_t kIdleReleaseFrames = 600;
	if (cleanSceneTexture && globals::state->frameCount - cleanSceneFrame > kIdleReleaseFrames)
		cleanSceneTexture.reset();
	if (!loaded || globals::game::isVR || IsFlatHdrScreenshotCapture() || !globals::game::renderer)
		return;
	bool requestWanted = false;
	{
		std::lock_guard lock(pendingRequestMutex);
		requestWanted = pendingRequest && pendingRequest->excludeUi;
	}
	if (!(captureRequested || requestWanted || previewWanted))
		return;

	winrt::com_ptr<ID3D11Texture2D> sceneKeepAlive;
	auto* scene = globals::features::upscaling.d3d12SwapChainActive ?
	                  ResolveDisplayedBackBuffer(sceneKeepAlive) :
	                  ResolveSlotTexture(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER], sceneKeepAlive);
	if (!scene)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	scene->GetDesc(&desc);
	if (!cleanSceneTexture || cleanSceneTexture->desc.Width != desc.Width || cleanSceneTexture->desc.Height != desc.Height || cleanSceneTexture->desc.Format != desc.Format) {
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = 0;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		cleanSceneTexture = std::make_unique<Texture2D>(desc, "Screenshot::CleanScene");
	}
	CS_GPU_PASS("Screenshot::CleanScene");
	globals::d3d::context->CopyResource(cleanSceneTexture->resource.get(), scene);
	cleanSceneFrame = globals::state->frameCount;
}

ID3D11Texture2D* ScreenshotFeature::GetFreshCleanScene() const
{
	return cleanSceneTexture && cleanSceneFrame == globals::state->frameCount ? cleanSceneTexture->resource.get() : nullptr;
}

void ScreenshotFeature::ProcessCaptureRequest()
{
	ProcessPendingReadbacks();
	if (sequenceCapture)
		sequenceCapture->Tick(loaded);
#ifdef DEVBENCH_BRIDGE_ENABLED
	burstAdapter.Tick([this](const json& a_request) { return HandleSequenceRequest(a_request); });
#endif
	std::optional<CaptureRequest> request;
	bool stillRequested = false;
	{
		std::lock_guard lock(pendingRequestMutex);
		if (sequenceCapture && sequenceCapture->IsActive())
			return;
		const bool cleanRequested = pendingRequest ? pendingRequest->excludeUi : captureRequested.load();
		if (cleanRequested && !globals::game::isVR && !IsFlatHdrScreenshotCapture() && !GetFreshCleanScene() && !captureDeferred) {
			captureDeferred = true;
			return;
		}
		if (IsFlatHdrScreenshotCapture() && !globals::features::hdrDisplay.GetHDROutputCS() &&
			globals::features::hdrDisplay.hdrOutputCS.Pending())
			return;
		if (pendingRequest && !pendingRequest->excludeUi && !globals::game::isVR &&
			globals::features::upscaling.d3d12SwapChainActive && globals::features::hdrDisplay.IsFGCompositingThisFrame() &&
			!GetCompositeCS() &&
			compositeCS.Pending())
			return;
		captureDeferred = false;
		request.swap(pendingRequest);
		stillRequested = request.has_value() || captureRequested.exchange(false);
		if (stillRequested)
			++screenshotsInFlight;
	}
	if (stillRequested) {
		const SKSE::stl::scope_exit releaseCapture([this] { --screenshotsInFlight; });
		// Capture moves the request, so keep a once-only handle to still answer a caller
		// waiting on a throw without invoking a throwing callback a second time.
		std::function<void(const CaptureResult&)> onComplete;
		if (request && request->onComplete) {
			request->onComplete = onComplete = [callback = std::move(request->onComplete), done = std::make_shared<std::atomic_bool>(false)](const CaptureResult& result) {
				if (!done->exchange(true))
					callback(result);
			};
		}
		const auto failCaller = [&onComplete]() {
			if (!onComplete)
				return;
			try {
				onComplete({});
			} catch (...) {
				logger::error("Screenshot completion callback threw.");
			}
		};
		try {
			Capture(std::move(request));
		} catch (const std::exception& e) {
			logger::error("Screenshot capture failed: {}", e.what());
			failCaller();
		} catch (...) {
			logger::error("Screenshot capture failed with an unknown exception.");
			failCaller();
		}
	}
}

json ScreenshotFeature::HandleSequenceRequest(const json& request)
{
	std::lock_guard lock(pendingRequestMutex);
	return sequenceCapture->HandleRequest(request, loaded, pendingRequest.has_value() || captureRequested.load() || screenshotsInFlight.load() != 0);
}

#ifdef DEVBENCH_BRIDGE_ENABLED
bool ScreenshotFeature::StartBurst(OS::Capture::Burst::Request request, OS::Capture::Burst::Adapter::Notify a_progress, OS::Capture::Burst::Adapter::Notify a_finished, uint64_t& a_runId, std::string& a_error)
{
	return burstAdapter.Start(
		std::move(request), globals::game::isVR, [this](const json& a_request) { return HandleSequenceRequest(a_request); },
		std::move(a_progress), std::move(a_finished), a_runId, a_error);
}

std::optional<OS::Capture::Burst::Status> ScreenshotFeature::GetBurstStatus(uint64_t a_runId) const
{
	return burstAdapter.GetStatus(a_runId);
}

json ScreenshotFeature::HandleReferenceCapture(const json& request, std::function<void(const json&)> completion)
{
	std::lock_guard lock(pendingRequestMutex);
	return sequenceCapture->HandleReferenceRequest(request, loaded, pendingRequest.has_value() || captureRequested.load() || screenshotsInFlight.load() != 0, std::move(completion));
}
#endif

void ScreenshotFeature::OnRuntimeDisabled()
{
	if (sequenceCapture)
		sequenceCapture->Stop();
}

void ScreenshotFeature::ProcessPendingReadbacks()
{
	std::erase_if(pendingReadbacks, [this](PendingScreenshot& screenshot) {
		const HRESULT hr = PopulateScratchImageFromStagingTexture(
			globals::d3d::context, screenshot.stagingTexture.get(), screenshot.format,
			screenshot.width, screenshot.height, screenshot.image);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
			return false;
		screenshot.stagingTexture = nullptr;
		if (FAILED(hr)) {
			logger::error("Failed to map screenshot staging texture.");
			screenshot.image.Release();
		}
		try {
			EnsureWorkerThread();
			EnqueueScreenshot(std::move(screenshot));
		} catch (const std::exception& e) {
			logger::error("Screenshot failed: could not hand off to worker thread: {}", e.what());
			--screenshotsInFlight;
			try {
				if (screenshot.onComplete)
					screenshot.onComplete({});
			} catch (...) {
				logger::error("Screenshot completion callback threw.");
			}
		}
		return true;
	});
}

void ScreenshotFeature::EnsureWorkerThread()
{
	if (screenshotWorker.joinable()) {
		return;
	}

	screenshotWorkerRunning = true;
	screenshotWorker = std::thread(&ScreenshotFeature::ScreenshotWorkerLoop, this);
}

void ScreenshotFeature::StopWorkerThread()
{
	{
		std::lock_guard<std::mutex> lock(screenshotQueueMutex);
		screenshotWorkerRunning = false;
	}
	screenshotQueueCV.notify_all();

	if (screenshotWorker.joinable()) {
		screenshotWorker.join();
	}
}

void ScreenshotFeature::EnqueueScreenshot(PendingScreenshot&& screenshot)
{
	{
		std::lock_guard<std::mutex> lock(screenshotQueueMutex);
		screenshotQueue.push(std::move(screenshot));
	}
	screenshotQueueCV.notify_one();
}

void ScreenshotFeature::ScreenshotWorkerLoop()
{
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	while (true) {
		PendingScreenshot screenshot;
		{
			std::unique_lock<std::mutex> lock(screenshotQueueMutex);
			screenshotQueueCV.wait(lock, [this] {
				return !screenshotQueue.empty() || !screenshotWorkerRunning;
			});

			if (!screenshotWorkerRunning && screenshotQueue.empty()) {
				break;
			}

			screenshot = std::move(screenshotQueue.front());
			screenshotQueue.pop();
		}
		const auto finish = [&screenshot](bool ok) {
			if (!screenshot.onComplete)
				return;
			try {
				screenshot.onComplete({ ok, screenshot.width, screenshot.height, screenshot.uiExcluded, screenshot.renderFrame });
			} catch (const std::exception& e) {
				logger::error("Screenshot completion callback threw: {}", e.what());
			}
		};

		const SKSE::stl::scope_exit complete([this] { --screenshotsInFlight; });
		Util::FileHelpers::EnsureDirectoryExists(screenshot.outputPath.parent_path());

		const bool saveOk = screenshot.image.GetImageCount() != 0 && SaveScreenshotToDisk(
																		 screenshot.image,
																		 screenshot.outputPath,
																		 screenshot.format,
																		 screenshot.hdrPngBitDepth,
																		 screenshot.saveAsHdrPng,
																		 screenshot.saveAsHdrAvif,
																		 screenshot.saveAsSdrPng);
		if (!saveOk) {
			logger::error(
				"Failed to save {} screenshot.",
				screenshot.saveAsHdrAvif ? "HDR AVIF" : (screenshot.saveAsHdrPng ? "HDR PNG" : "SDR"));
		}

		if (saveOk && screenshot.saveAsHdrPng && screenshot.fixDiscordHdr && !StripPngCicpChunk(screenshot.outputPath)) {
			logger::warn("Failed to strip cICP chunk from HDR PNG for Discord.");
		}

		if (saveOk) {
			CopySavedPathToClipboard(screenshot.copyToClipboard, screenshot.outputPath);
		}

		if (!saveOk) {
			if (!screenshot.silent)
				ShowInGameNotification("Screenshot failed - see OpenShaders.log");
		} else {
			logger::info("Saved screenshot to {}", Util::PathHelpers::ToUtf8(screenshot.outputPath));
			if (!screenshot.silent) {
				ShowInGameNotification(std::format("Screenshot saved: {}",
					Util::PathHelpers::ToUtf8(screenshot.outputPath.filename())));
			}
		}
		finish(saveOk);
	}
	CoUninitialize();
}

void ScreenshotFeature::ShowInGameNotification(std::string message)
{
	// ShowHUDMessage must run on the game's main thread. Third arg dedupes spam-clicks.
	RunOnMainThread([msg = std::move(message)]() {
		RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, true);
	});
}

void ScreenshotFeature::Capture(std::optional<CaptureRequest> request)
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	const auto fail = [&request]() {
		if (request && request->onComplete)
			request->onComplete({});
	};

	if (!device || !context) {
		fail();
		return;
	}

	CaptureStateGuard guard(context);
	winrt::com_ptr<ID3D11Texture2D> sourceTextureKeepAlive;
	const auto src = SelectCaptureSource(sourceTextureKeepAlive, /*forCapture=*/true,
		request ? (request->excludeUi ? UiMode::Exclude : UiMode::Include) : UiMode::MenuDefault);
	logger::debug("Capturing from {}", src.description);

	if (!src.texture) {
		logger::error("Failed to acquire screenshot source texture ({}).", src.description);
		fail();
		return;
	}
	ID3D11Texture2D* sourceTexture = src.uiSRV ? CompositeCapture(src.texture, src.srv, src.uiSRV) : src.texture;
	if (!sourceTexture) {
		logger::error("Failed to composite screenshot UI.");
		fail();
		return;
	}

	D3D11_TEXTURE2D_DESC srcDesc{};
	sourceTexture->GetDesc(&srcDesc);

	uint32_t copyX = 0;
	uint32_t copyY = 0;
	uint32_t copyW = srcDesc.Width;
	uint32_t copyH = srcDesc.Height;

	if (request && request->region) {
		const auto region = Util::Subrect::UVToPixelRegion(*request->region, srcDesc.Width, srcDesc.Height);
		copyX = region.x;
		copyY = region.y;
		copyW = region.w;
		copyH = region.h;
	} else if (applyCropToScreenshot && !request) {
		auto region = subrect.GetPixelRegion(srcDesc.Width, srcDesc.Height);
		copyX = region.x;
		copyY = region.y;
		copyW = region.w;
		copyH = region.h;
	}

	D3D11_TEXTURE2D_DESC stagingDesc = srcDesc;
	stagingDesc.Width = copyW;
	stagingDesc.Height = copyH;
	stagingDesc.MipLevels = 1;
	stagingDesc.ArraySize = 1;
	stagingDesc.SampleDesc.Count = 1;
	stagingDesc.SampleDesc.Quality = 0;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.BindFlags = 0;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	stagingDesc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> stagingTexture;
	if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.put()))) {
		logger::error("Failed to create screenshot staging texture.");
		fail();
		return;
	}
	Util::SetResourceName(stagingTexture.get(), "Screenshot::Staging");

	D3D11_BOX sourceRegion{};
	sourceRegion.left = copyX;
	sourceRegion.top = copyY;
	sourceRegion.front = 0;
	sourceRegion.right = copyX + copyW;
	sourceRegion.bottom = copyY + copyH;
	sourceRegion.back = 1;

	context->CopySubresourceRegion(stagingTexture.get(), 0, 0, 0, 0, sourceTexture, 0, &sourceRegion);

	// Match SelectCaptureSource: only the flat HDR back-buffer path uses HDR encoding.
	// Do not key off DXGI format alone — kFRAMEBUFFER can be float/HDR-sized in SDR mode.
	const bool flatHdrCapture = IsFlatHdrScreenshotCapture();
	if (flatHdrCapture && !IsHdrCaptureFormat(srcDesc.Format)) {
		logger::error("Unsupported HDR screenshot format: {}", static_cast<uint32_t>(srcDesc.Format));
		fail();
		return;
	}
	const bool saveAsHdrAvif = !request && flatHdrCapture && hdrUseAvif;
	const bool saveAsHdrPng = flatHdrCapture && !saveAsHdrAvif;
	const bool saveAsSdrPng = !flatHdrCapture && (sdrUsePng || request);

	PendingScreenshot screenshot;
	screenshot.stagingTexture = std::move(stagingTexture);
	screenshot.format = srcDesc.Format;
	screenshot.width = copyW;
	screenshot.height = copyH;
	screenshot.saveAsHdrPng = saveAsHdrPng;
	screenshot.saveAsHdrAvif = saveAsHdrAvif;
	screenshot.saveAsSdrPng = saveAsSdrPng;
	screenshot.hdrPngBitDepth = static_cast<int>(hdrPngBitDepth);
	screenshot.fixDiscordHdr = fixDiscordHdr;
	screenshot.outputPath = request ? request->outputPath : BuildScreenshotPath(screenshotPath, saveAsHdrAvif ? ".avif" : (saveAsHdrPng || saveAsSdrPng ? ".png" : ".bmp"));
	screenshot.copyToClipboard = copyToClipboard && !request;
	screenshot.silent = request.has_value();
	screenshot.uiExcluded = src.uiExcluded;
	screenshot.renderFrame = globals::game::graphicsState->GetFrameCount();
	if (request)
		screenshot.onComplete = std::move(request->onComplete);
	pendingReadbacks.push_back(std::move(screenshot));
	++screenshotsInFlight;
}
#undef I18N_KEY_PREFIX
