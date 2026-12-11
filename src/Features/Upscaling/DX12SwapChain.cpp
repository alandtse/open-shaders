#include "DX12SwapChain.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <algorithm>
#include <dxgi1_6.h>
#include <utility>

#include "../HDRDisplay.h"
#include "../ScreenshotFeature.h"
#include "../Upscaling.h"
#include "FidelityFX.h"
#include "Hooks.h"
#include "Streamline.h"
#include "Utils/D3D.h"

/** @brief Drains queued presents before releasing Anti-Lag state, retaining it if draining fails. */
DX12SwapChain::~DX12SwapChain()
{
	const bool released = CS::AntiLag2::Shutdown(antiLag2Context, [] {
			auto& fidelityFX = globals::features::upscaling.fidelityFX;
			if (!fidelityFX.swapChainContext)
				return true;
			ffx::DispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
			return ffxModule.Dispatch && ffx::Dispatch(fidelityFX.swapChainContext, wait) == ffx::ReturnCode::Ok; }, [this] {
			if (globals::features::upscaling.fidelityFX.swapChainContext) {
				antiLag2Enabled = false;
				if (swapChain)
					PublishAntiLag2SwapChainData();
			} });
	if (!released)
		logger::warn("[AntiLag2] Shutdown drain failed; retaining context and driver interface");
}

/** @brief Initializes Anti-Lag on the persistent D3D12 device and records driver availability. */
void DX12SwapChain::InitializeAntiLag2()
{
	const HRESULT hr = CS::AntiLag2::InitializeContext(antiLag2Context, d3d12Device.get(), AMD::AntiLag2DX12::Initialize);
	logger::info("[AntiLag2] Initialize hr=0x{:08X} available={}", static_cast<unsigned int>(hr), hr == S_OK);
}

/** @brief Applies session-enabled Anti-Lag latency reduction before input with FPS limiting disabled. */
void DX12SwapChain::UpdateAntiLag2BeforeInput()
{
	if (!antiLag2Context)
		return;
	const HRESULT hr = CS::AntiLag2::Update(antiLag2Context.get(), true);
	antiLag2Enabled = antiLag2Context->m_enabled;
	if (FAILED(hr) && !std::exchange(antiLag2UpdateFailureLogged, true))
		logger::warn("[AntiLag2] Update failed: {}", DX::com_exception(hr).what());
}

/** @brief Publishes the Anti-Lag context and enabled state through the FSR swap-chain handshake. */
void DX12SwapChain::PublishAntiLag2SwapChainData()
{
	struct AntiLag2Data
	{
		AMD::AntiLag2DX12::Context* context;
		bool enabled;
	};
	const AntiLag2Data data{ antiLag2Context.get(), antiLag2Enabled };
	static constexpr GUID kFfxAntiLag2Data = { 0x5083ae5b, 0x8070, 0x4fca, { 0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13 } };
	const HRESULT hr = swapChain->SetPrivateData(kFfxAntiLag2Data, sizeof(data), &data);
	if (FAILED(hr) && !std::exchange(antiLag2PrivateDataFailureLogged, true))
		logger::warn("[AntiLag2] FFX private-data handshake failed: {}", DX::com_exception(hr).what());
}

/** @brief Marks rendering completion for Anti-Lag before the swap chain presents. */
void DX12SwapChain::MarkAntiLag2EndOfFrame()
{
	if (!antiLag2Enabled)
		return;
	const HRESULT hr = AMD::AntiLag2DX12::MarkEndOfFrameRendering(antiLag2Context.get());
	if (FAILED(hr) && !std::exchange(antiLag2MarkFailureLogged, true))
		logger::warn("[AntiLag2] End-of-frame marker failed: {}", DX::com_exception(hr).what());
}

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter)
{
	// Idempotent: the DLSS-G probe binds Streamline to this device; a second call from
	// the FSR path must not replace it out from under that binding.
	if (d3d12Device)
		return;

	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Device)));

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	queueDesc.NodeMask = 0;

	DX::ThrowIfFailed(d3d12Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueue)));
	commandQueue->SetName(L"DX12SwapChain::CommandQueue");

	for (UINT i = 0; i < kMaxBackBuffers; i++) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocators[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocators[i].get(), nullptr, IID_PPV_ARGS(&commandLists[i])));
		commandLists[i]->Close();
	}
}

void DX12SwapChain::ReleaseD3D12Device()
{
	for (UINT i = 0; i < kMaxBackBuffers; i++) {
		commandLists[i] = nullptr;
		commandAllocators[i] = nullptr;
	}
	commandQueue = nullptr;
	if (auto* device = d3d12Device.detach())
		logger::info("[DX12SwapChain] Released unused D3D12 device ({} references remain)", device->Release());
}

void DX12SwapChain::CreateSwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);
	InitializeAntiLag2();

	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(dxgiFactory.put())));

	// Runtime format negotiation for swap chain
	DXGI_FORMAT attemptedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	DXGI_FORMAT negotiatedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	bool isVR = globals::game::isVR;
	bool fallbackUsed = false;

	// Test R10G10B10A2 support (applies to both VR and non-VR for HDR capability)
	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = { DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12_FORMAT_SUPPORT2_NONE };
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)))) {
		if ((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
			logger::warn("[DX12SwapChain] R10G10B10A2_UNORM not supported as render target, falling back to R8G8B8A8_UNORM");
			negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			fallbackUsed = true;
		} else if (isVR) {
			logger::info("[DX12SwapChain] VR detected with R10G10B10A2_UNORM support, attempting HDR");
		}
	} else {
		logger::warn("[DX12SwapChain] CheckFeatureSupport failed for R10G10B10A2_UNORM, falling back to R8G8B8A8_UNORM");
		negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		fallbackUsed = true;
	}

	logger::info("[DX12SwapChain] Swap chain format negotiation: attempted={}, negotiated={}, VR={}, fallback={}",
		static_cast<uint32_t>(attemptedFormat),
		static_cast<uint32_t>(negotiatedFormat),
		isVR ? "true" : "false",
		fallbackUsed ? "true" : "false");

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = negotiatedFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	backBufferCount = 2;
	swapChainDesc.BufferCount = 2;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	swapChainDesc.Flags = a_swapChainDesc.Flags;

	ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 ffxSwapChainDesc{};

	ffxSwapChainDesc.desc = &swapChainDesc;
	ffxSwapChainDesc.dxgiFactory = dxgiFactory.get();
	ffxSwapChainDesc.fullscreenDesc = nullptr;
	ffxSwapChainDesc.gameQueue = commandQueue.get();
	ffxSwapChainDesc.hwnd = a_swapChainDesc.OutputWindow;
	ffxSwapChainDesc.swapchain = &swapChain;

	auto& fidelityFX = globals::features::upscaling.fidelityFX;

	if (ffx::CreateContext(fidelityFX.swapChainContext, nullptr, ffxSwapChainDesc) != ffx::ReturnCode::Ok) {
		logger::critical("[FidelityFX] Failed to create swap chain context!");
	}

	DX::ThrowIfFailed(swapChain->GetBuffer(0, IID_PPV_ARGS(&swapChainBuffers[0])));
	DX::ThrowIfFailed(swapChain->GetBuffer(1, IID_PPV_ARGS(&swapChainBuffers[1])));

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	// Set color space based on HDR Display feature state and negotiated format
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	bool enableHDR = hdr && hdr->settings.enableHDR;
	// Only set HDR color space if not falling back to SDR format
	SetColorSpace(enableHDR && !fallbackUsed);

	fidelityFX.SetupFrameGeneration();
}

void DX12SwapChain::CreateSwapChainDirect(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);

	IDXGIFactory4* factoryRaw{};
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(&factoryRaw)));

	// CreateSwapChainForHwnd must go through the SL-upgraded factory (a mandatory manual
	// hook), or Streamline never recognizes the swap chain as its own.
	auto& streamlineDX12 = globals::features::upscaling.streamlineDX12;
	if (streamlineDX12.slUpgradeInterface)
		streamlineDX12.slUpgradeInterface((void**)&factoryRaw);
	winrt::com_ptr<IDXGIFactory4> dxgiFactory;
	dxgiFactory.attach(factoryRaw);

	DXGI_FORMAT attemptedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	DXGI_FORMAT negotiatedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
	bool fallbackUsed = false;

	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = { DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12_FORMAT_SUPPORT2_NONE };
	if (SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)))) {
		if ((formatSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
			logger::warn("[DX12SwapChain] R10G10B10A2_UNORM not supported as render target, falling back to R8G8B8A8_UNORM");
			negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			fallbackUsed = true;
		}
	} else {
		logger::warn("[DX12SwapChain] CheckFeatureSupport failed for R10G10B10A2_UNORM, falling back to R8G8B8A8_UNORM");
		negotiatedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		fallbackUsed = true;
	}

	logger::info("[DX12SwapChain] Direct swap chain format negotiation: attempted={}, negotiated={}, fallback={}",
		static_cast<uint32_t>(attemptedFormat),
		static_cast<uint32_t>(negotiatedFormat),
		fallbackUsed ? "true" : "false");

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = negotiatedFormat;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	// The SL pacer holds one backbuffer for composition while flipping generated frames; a
	// two-buffer chain leaves it no slack. Sized from the hardware multiplier, not the live
	// setting, because this runs before user settings are loaded.
	backBufferCount = std::clamp<UINT>(streamlineDX12.dlssgMaxFramesToGenerate + 2, 3, kMaxBackBuffers);
	swapChainDesc.BufferCount = backBufferCount;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	// No FRAME_LATENCY_WAITABLE_OBJECT: waiting on it serializes presents to one in
	// flight, which makes the SL pacer drop every interpolated frame.
	swapChainDesc.Flags = a_swapChainDesc.Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

	winrt::com_ptr<IDXGISwapChain1> swapChain1;
	DX::ThrowIfFailed(dxgiFactory->CreateSwapChainForHwnd(
		commandQueue.get(),
		a_swapChainDesc.OutputWindow,
		&swapChainDesc,
		nullptr,
		nullptr,
		swapChain1.put()));

	DX::ThrowIfFailed(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain)));

	for (UINT i = 0; i < backBufferCount; i++) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(&swapChainBuffers[i])));
		const std::wstring bufferName = L"DX12SwapChain::DirectBackBuffer[" + std::to_wstring(i) + L"]";
		swapChainBuffers[i]->SetName(bufferName.c_str());
	}

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	bool enableHDR = hdr && hdr->settings.enableHDR;
	SetColorSpace(enableHDR && !fallbackUsed);

	useDLSSG = true;
	logger::info("[DX12SwapChain] Created direct swap chain for DLSS-G ({}x{})", swapChainDesc.Width, swapChainDesc.Height);
}

namespace
{
	struct AntiLag2SwapChainProxy final : DXGISwapChainProxy
	{
		using DXGISwapChainProxy::DXGISwapChainProxy;
		HRESULT STDMETHODCALLTYPE Present(UINT syncInterval, UINT flags) override
		{
			return globals::features::upscaling.dx12SwapChain.PresentWithAntiLag2(syncInterval, flags);
		}
	};
}

void DX12SwapChain::CreateInterop()
{
	interopFence.Create(d3d12Device.get(), d3d11Device.get(), "DX12SwapChain::InteropFence");

	RecreateWrappedResources(swapChainDesc);
	if (antiLag2Context && !CS::AntiLag2::InstallInputHook(antiLag2Context, Hooks::InstallBeforeInputPoll)) {
		logger::warn("[AntiLag2] Input hook installation failed; leaving Anti-Lag disabled");
	}
	if (antiLag2Context) {
		swapChainProxy = new AntiLag2SwapChainProxy(swapChain);
	} else
		swapChainProxy = new DXGISwapChainProxy(swapChain);
}

void DX12SwapChain::RecreateWrappedResources(const DXGI_SWAP_CHAIN_DESC1& desc)
{
	D3D11_TEXTURE2D_DESC texDesc11{};
	texDesc11.Width = desc.Width;
	texDesc11.Height = desc.Height;
	texDesc11.MipLevels = 1;
	texDesc11.ArraySize = 1;
	texDesc11.Format = desc.Format;
	texDesc11.SampleDesc.Count = 1;
	texDesc11.SampleDesc.Quality = 0;
	texDesc11.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

	// Build both replacements before releasing the active resources so a failed
	// allocation cannot leave the proxy with only half of its interop textures.
	auto newSwapChainBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::SwapChainBuffer");

	// UI buffer uses R8G8B8A8_UNORM - vanilla UI is SDR and 8-bit precision
	texDesc11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	auto newUiBuffer = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::UIBuffer");

	delete swapChainBufferWrapped;
	delete uiBufferWrapped;
	for (auto& copy : dlssgInputCopies)
		RetireDLSSGInputCopy(copy);
	swapChainBufferWrapped = newSwapChainBuffer.release();
	uiBufferWrapped = newUiBuffer.release();

	globals::features::upscaling.frameGenerationPrepared = false;

	const float clearColor[4]{};
	d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, clearColor);
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);
}

DXGISwapChainProxy* DX12SwapChain::GetSwapChainProxy()
{
	return swapChainProxy;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11Device)));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(&d3d11Context)));
}

HRESULT DX12SwapChain::GetBuffer(UINT buffer, REFIID riid, void** ppSurface)
{
	if (!ppSurface)
		return E_POINTER;

	*ppSurface = nullptr;
	if (buffer != 0 || !swapChainBufferWrapped || !swapChainBufferWrapped->resource11)
		return DXGI_ERROR_INVALID_CALL;

	// IDXGISwapChain::GetBuffer returns an owned COM reference. Returning the raw
	// pointer here let the caller's Release destroy the shared texture while the
	// D3D12 side still retained and submitted its corresponding resource.
	return swapChainBufferWrapped->resource11->QueryInterface(riid, ppSurface);
}

HRESULT DX12SwapChain::ResizeBuffers(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
	if (!swapChain)
		return DXGI_ERROR_INVALID_CALL;

	// DXGI defines zero as "preserve the current buffer count". FidelityFX's
	// frame-generation swap-chain stores the supplied value verbatim and uses it
	// as its replacement-buffer count, so forwarding zero leaves it with no valid
	// source resource at the next Present.
	const UINT effectiveBufferCount = bufferCount ? bufferCount : swapChainDesc.BufferCount;
	if (!bufferCount)
		logger::warn("[FidelityFX] Normalized ResizeBuffers count from 0 to {} to preserve replacement buffers", effectiveBufferCount);
	if (effectiveBufferCount != backBufferCount) {
		logger::error("[DX12SwapChain] Rejected unsupported resize buffer count change {} -> {}", backBufferCount, effectiveBufferCount);
		return DXGI_ERROR_UNSUPPORTED;
	}

	// Streamline uses the resize arguments verbatim when allocating its proxy textures.
	if (useDLSSG && (!width || !height)) {
		HWND hwnd{};
		const HRESULT hr = swapChain->GetHwnd(&hwnd);
		if (FAILED(hr))
			return hr;
		RECT client{};
		if (!GetClientRect(hwnd, &client))
			return HRESULT_FROM_WIN32(GetLastError());
		if (!width)
			width = static_cast<UINT>(std::max(1L, client.right));
		if (!height)
			height = static_cast<UINT>(std::max(1L, client.bottom));
	}

	// These references are to FidelityFX replacement buffers. They must not keep
	// the old generation alive across the provider's resize, and must be refreshed
	// before CS records another copy.
	for (UINT i = 0; i < backBufferCount; i++) {
		swapChainBuffers[i] = nullptr;
	}
	const HRESULT result = swapChain->ResizeBuffers(effectiveBufferCount, width, height, format, flags);
	if (FAILED(result)) {
		// The resize didn't take effect, so the pre-resize buffers should still be
		// valid (unless the device itself is gone, in which case this also fails
		// and Present's null guard below is the last line of defense).
		for (UINT i = 0; i < backBufferCount; i++) {
			swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put()));
		}
		return result;
	}

	DXGI_SWAP_CHAIN_DESC1 resizedDesc{};
	const HRESULT descResult = swapChain->GetDesc1(&resizedDesc);
	if (FAILED(descResult)) {
		// The resize itself succeeded; only the desc query failed. Re-fetch the
		// (already resized) buffers so Present isn't left with nulls.
		for (UINT i = 0; i < backBufferCount; i++) {
			swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put()));
		}
		return descResult;
	}

	const bool wrappedResourcesChanged = resizedDesc.Width != swapChainDesc.Width ||
	                                     resizedDesc.Height != swapChainDesc.Height ||
	                                     resizedDesc.Format != swapChainDesc.Format;
	if (wrappedResourcesChanged)
		RecreateWrappedResources(resizedDesc);
	swapChainDesc = resizedDesc;

	for (UINT i = 0; i < backBufferCount; i++) {
		DX::ThrowIfFailed(swapChain->GetBuffer(i, IID_PPV_ARGS(swapChainBuffers[i].put())));
	}
	frameIndex = swapChain->GetCurrentBackBufferIndex();
	return S_OK;
}

template <bool WithAntiLag2>
HRESULT DX12SwapChain::PresentImpl(UINT SyncInterval, UINT Flags)
{
	auto& upscaling = globals::features::upscaling;
	auto* ui = globals::game::ui;
	const bool presenting = !(Flags & DXGI_PRESENT_TEST);
	const bool worldRendered = globals::state->worldRenderedThisFrame;
	const bool loadingScreen = presenting && !worldRendered && ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
	if (presenting && lastPresentWasLoadingScreen && worldRendered && ui) {
		const auto fader = ui->GetMenu<RE::FaderMenu>();
		if (fader && fader->GetRuntimeData().isActive) {
			// The outgoing world can reach the proxy before the first black fade is drawn.
			constexpr float black[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			d3d11Context->ClearRenderTargetView(swapChainBufferWrapped->rtv, black);
			upscaling.frameGenerationPrepared = false;
		}
	}

	// Scale UI brightness BEFORE fence sync so the D3D11 UIBrightnessCS dispatch
	// is covered by the D3D11→D3D12 fence. Without this, FidelityFX may read
	// uiBufferWrapped on D3D12 before the PQ encoding completes on D3D11.
	// Only runs when HDR Display feature is loaded (UIBrightnessCS may not exist otherwise)
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	if (hdr)
		hdr->ScaleUIBrightnessForFG();

	globals::features::screenshotFeature.ProcessCaptureRequest();

	bool isHDR = hdr && hdr->settings.enableHDR;

	// Wait for D3D11 to finish (includes ApplyHDR scene encoding AND UIBrightnessCS)
	const uint64_t d3d11SignalValue = interopFence.Next();
	DX::ThrowIfFailed(d3d11Context->Signal(interopFence.fence11.get(), d3d11SignalValue));
	DX::ThrowIfFailed(commandQueue->Wait(interopFence.fence12.get(), d3d11SignalValue));

	// New frame, reset
	if (frameFenceValues[frameIndex]) {
		DWORD waitError = 0;
		const auto outcome = interopFence.CpuWaitOutcome(frameFenceValues[frameIndex], kFrameFenceTimeoutMs, &waitError);
		if (outcome == SharedFence::WaitOutcome::kTimeout) {
			static bool timeoutLogged = false;
			if (!std::exchange(timeoutLogged, true))
				logger::warn("[DX12SwapChain] frame fence did not retire within {} ms; skipping presents until it does", kFrameFenceTimeoutMs);
			return DXGI_ERROR_WAS_STILL_DRAWING;
		}
		if (outcome == SharedFence::WaitOutcome::kFailed)
			return waitError ? HRESULT_FROM_WIN32(waitError) : DXGI_ERROR_DEVICE_REMOVED;
	}
	DX::ThrowIfFailed(commandAllocators[frameIndex]->Reset());
	DX::ThrowIfFailed(commandLists[frameIndex]->Reset(commandAllocators[frameIndex].get(), nullptr));
	ReleaseRetiredDLSSGInputCopies();

	// Copy shared texture to swap chain buffer
	{
		auto fakeSwapChain = swapChainBufferWrapped->resource.get();
		auto realSwapChain = swapChainBuffers[frameIndex].get();
		// Null only after a resize failure severe enough that even the pre-resize
		// buffers couldn't be re-fetched (e.g. device removed) -- skip this frame's
		// copy/present rather than pass a null resource to D3D12.
		if (!realSwapChain)
			return DXGI_ERROR_DEVICE_REMOVED;
		{
			const D3D12_RESOURCE_BARRIER barriers[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		}

		commandLists[frameIndex]->CopyResource(realSwapChain, fakeSwapChain);

		{
			const D3D12_RESOURCE_BARRIER barriers[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
			};
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		}
	}

	if (useDLSSG) {
		auto& streamlineDX12 = upscaling.streamlineDX12;
		streamlineDX12.EnsureFrameToken();
		// The full per-frame PCL marker sequence is structural for interpolation
		// (eSimulationStart is emitted at the Reflex sleep site).
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eSimulationEnd);
		streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitStart);
		// Skip tagging/interpolation without valid per-frame constants -- otherwise
		// DLSS-G interpolates against stale or default camera data.
		if (streamlineDX12.CheckFrameConstants(streamlineDX12.viewport)) {
			if (const auto inputs = CopyDLSSGInputs(commandLists[frameIndex].get())) {
				streamlineDX12.TagDX12Resources(commandLists[frameIndex].get(),
					(*inputs)[kDLSSGDepth], (*inputs)[kDLSSGMotionVectors], (*inputs)[kDLSSGHUDLessColor], (*inputs)[kDLSSGUIColorAndAlpha],
					swapChainDesc.Width, swapChainDesc.Height);
				streamlineDX12.ConfigureDLSSG(upscaling.ShouldUseFrameGenerationThisFrame());
			} else {
				streamlineDX12.ConfigureDLSSG(false);
			}
		} else {
			streamlineDX12.ConfigureDLSSG(false);
		}
	} else {
		if constexpr (WithAntiLag2)
			PublishAntiLag2SwapChainData();
		upscaling.fidelityFX.Present(upscaling.ShouldUseFrameGenerationThisFrame(), isHDR);
	}

	DX::ThrowIfFailed(commandLists[frameIndex]->Close());

	if (useDLSSG)
		upscaling.streamlineDX12.QueueWaitForDLSSGInputs(commandQueue.get());

	ID3D12CommandList* commandListsToExecute[] = { commandLists[frameIndex].get() };
	commandQueue->ExecuteCommandLists(1, commandListsToExecute);
	if constexpr (WithAntiLag2)
		MarkAntiLag2EndOfFrame();

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::eRenderSubmitEnd);
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentStart);
	}

	// Present the frame
	DX::ThrowIfFailed(swapChain->Present(SyncInterval, Flags));
	if (presenting)
		lastPresentWasLoadingScreen = loadingScreen;

	if (useDLSSG) {
		upscaling.streamlineDX12.EmitPCLMarker(sl::PCLMarker::ePresentEnd);
		upscaling.streamlineDX12.TrackDLSSGInputFence();
	}

	// Wait for D3D12 to finish
	const uint64_t d3d12SignalValue = interopFence.Next();
	DX::ThrowIfFailed(commandQueue->Signal(interopFence.fence12.get(), d3d12SignalValue));
	frameFenceValues[frameIndex] = d3d12SignalValue;
	DX::ThrowIfFailed(d3d11Context->Wait(interopFence.fence11.get(), d3d12SignalValue));

	// Update the frame index
	frameIndex = swapChain->GetCurrentBackBufferIndex();

	ClearUIBuffer();

	// If VSync is disabled, use frame limiter to prevent tearing and optimise pacing
	if (SyncInterval == 0)
		upscaling.FrameLimiter();

	// Main_PostProcessing::thunk doesn't run on loading-screen frames, so its own
	// per-frame reset can't clear a stale true left over from the last gameplay
	// frame; reset here too so frame-gen doesn't interpolate through a transition.
	upscaling.frameGenerationPrepared = false;

	return S_OK;
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	return PresentImpl<false>(SyncInterval, Flags);
}

HRESULT DX12SwapChain::PresentWithAntiLag2(UINT SyncInterval, UINT Flags)
{
	return PresentImpl<true>(SyncInterval, Flags);
}

HRESULT DX12SwapChain::GetDevice(REFIID uuid, void** ppDevice)
{
	if (uuid == __uuidof(ID3D11Device) || uuid == __uuidof(ID3D11Device1) || uuid == __uuidof(ID3D11Device2) || uuid == __uuidof(ID3D11Device3) || uuid == __uuidof(ID3D11Device4) || uuid == __uuidof(ID3D11Device5)) {
		// COM out-pointers carry a reference the caller releases
		d3d11Device->AddRef();
		*ppDevice = d3d11Device.get();
		return S_OK;
	}

	return swapChain->GetDevice(uuid, ppDevice);
}

HANDLE DX12SwapChain::GetFrameLatencyWaitableObject()
{
	return swapChain->GetFrameLatencyWaitableObject();
}

WrappedResource::WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device, const std::string& a_name)
{
	// Create D3D11 shared texture directly instead of wrapping D3D12 resource
	a_texDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	auto throwIfFailed = [&](HRESULT a_result, const char* a_operation) {
		if (FAILED(a_result)) {
			logger::error(
				"[DX12SwapChain] Wrapped resource '{}' {} failed: HRESULT 0x{:08X}, dimensions {}x{}, format {}, bind flags 0x{:X}, misc flags 0x{:X}",
				a_name.empty() ? "<unnamed>" : a_name.c_str(),
				a_operation,
				static_cast<uint32_t>(a_result),
				a_texDesc.Width,
				a_texDesc.Height,
				static_cast<uint32_t>(a_texDesc.Format),
				a_texDesc.BindFlags,
				a_texDesc.MiscFlags);
		}
		DX::ThrowIfFailed(a_result);
	};

	// The raw members are assigned only at the end: a throw before those detaches would
	// leak them, since a partially constructed object runs no destructor.
	winrt::com_ptr<ID3D11Texture2D> texture11;
	throwIfFailed(a_d3d11Device->CreateTexture2D(&a_texDesc, nullptr, texture11.put()), "CreateTexture2D");
	if (!a_name.empty())
		Util::SetResourceName(texture11.get(), "%s", a_name.c_str());

	// Get shared handle from D3D11 texture to enable D3D12 access
	winrt::com_ptr<IDXGIResource1> dxgiResource;
	throwIfFailed(texture11->QueryInterface(IID_PPV_ARGS(dxgiResource.put())), "QueryInterface(IDXGIResource1)");
	winrt::handle sharedHandle;
	throwIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, sharedHandle.put()), "CreateSharedHandle");

	// Open the shared D3D11 texture as D3D12 resource
	winrt::com_ptr<ID3D12Resource> resource12;
	throwIfFailed(a_d3d12Device->OpenSharedHandle(sharedHandle.get(), IID_PPV_ARGS(resource12.put())), "OpenSharedHandle");
	if (!a_name.empty())
		resource12->SetName(winrt::to_hstring(a_name).c_str());

	winrt::com_ptr<ID3D11ShaderResourceView> srv11;
	if (a_texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = a_texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		throwIfFailed(a_d3d11Device->CreateShaderResourceView(texture11.get(), &srvDesc, srv11.put()), "CreateShaderResourceView");
		if (!a_name.empty())
			Util::SetResourceName(srv11.get(), "%s SRV", a_name.c_str());
	}

	winrt::com_ptr<ID3D11UnorderedAccessView> uav11;
	if (a_texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
		if (a_texDesc.ArraySize > 1) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = a_texDesc.ArraySize;

			throwIfFailed(a_d3d11Device->CreateUnorderedAccessView(texture11.get(), &uavDesc, uav11.put()), "CreateUnorderedAccessView");
		} else {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;

			throwIfFailed(a_d3d11Device->CreateUnorderedAccessView(texture11.get(), &uavDesc, uav11.put()), "CreateUnorderedAccessView");
		}
		if (!a_name.empty())
			Util::SetResourceName(uav11.get(), "%s UAV", a_name.c_str());
	}

	winrt::com_ptr<ID3D11RenderTargetView> rtv11;
	if (a_texDesc.BindFlags & D3D11_BIND_RENDER_TARGET) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		rtvDesc.Format = a_texDesc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		throwIfFailed(a_d3d11Device->CreateRenderTargetView(texture11.get(), &rtvDesc, rtv11.put()), "CreateRenderTargetView");
		if (!a_name.empty())
			Util::SetResourceName(rtv11.get(), "%s RTV", a_name.c_str());
	}

	resource11 = texture11.detach();
	srv = srv11.detach();
	uav = uav11.detach();
	rtv = rtv11.detach();
	resource = std::move(resource12);
}

WrappedResource::~WrappedResource()
{
	if (resource11) {
		resource11->Release();
		resource11 = nullptr;
	}
	if (srv) {
		srv->Release();
		srv = nullptr;
	}
	if (uav) {
		uav->Release();
		uav = nullptr;
	}
	if (rtv) {
		rtv->Release();
		rtv = nullptr;
	}
	// resource (winrt::com_ptr) will be automatically released
}

void SharedFence::Create(ID3D12Device* a_device12, ID3D11Device5* a_device11, const char* a_name)
{
	DX::ThrowIfFailed(a_device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)));
	winrt::handle sharedHandle;
	DX::ThrowIfFailed(a_device12->CreateSharedHandle(fence12.get(), nullptr, GENERIC_ALL, nullptr, sharedHandle.put()));
	DX::ThrowIfFailed(a_device11->OpenSharedFence(sharedHandle.get(), IID_PPV_ARGS(&fence11)));

	fence12->SetName(winrt::to_hstring(a_name).c_str());
	Util::SetResourceName(fence11.get(), "%s", a_name);
}

SharedFence::WaitOutcome SharedFence::CpuWaitOutcome(uint64_t a_value, DWORD a_timeoutMs, DWORD* a_error) const
{
	const auto failed = [a_error](DWORD a_lastError) {
		if (a_error)
			*a_error = a_lastError;
		return WaitOutcome::kFailed;
	};
	if (!fence12 || a_value == 0)
		return WaitOutcome::kComplete;
	if (fence12->GetCompletedValue() >= a_value)
		return WaitOutcome::kComplete;

	winrt::handle fenceEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr));
	if (!fenceEvent)
		return failed(GetLastError());
	if (const HRESULT registration = fence12->SetEventOnCompletion(a_value, fenceEvent.get()); FAILED(registration))
		return failed(static_cast<DWORD>(registration));

	winrt::com_ptr<ID3D12Device> device12;
	DWORD waitedMs = 0;
	while (waitedMs < a_timeoutMs) {
		const DWORD sliceMs = std::min<DWORD>(kRemovalPollMs, a_timeoutMs - waitedMs);
		const DWORD waitResult = WaitForSingleObject(fenceEvent.get(), sliceMs);
		if (waitResult == WAIT_OBJECT_0)
			return WaitOutcome::kComplete;
		if (waitResult != WAIT_TIMEOUT)
			return failed(GetLastError());
		waitedMs += sliceMs;
		if (!device12)
			fence12->GetDevice(IID_PPV_ARGS(&device12));
		if (device12 && FAILED(device12->GetDeviceRemovedReason()))
			return WaitOutcome::kFailed;
	}

	return WaitOutcome::kTimeout;
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain = a_swapChain;
}

/****IUknown****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
		return E_POINTER;

	// The proxy only implements IDXGISwapChain; handing it out for IDXGISwapChain1+ would expose a short vtable
	*ppvObj = nullptr;
	if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGIDeviceSubObject) && riid != __uuidof(IDXGISwapChain))
		return E_NOINTERFACE;

	AddRef();
	*ppvObj = this;
	return S_OK;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return swapChain->AddRef();
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	return swapChain->Release();
}

/****IDXGIObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData)
{
	return swapChain->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown)
{
	return swapChain->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData)
{
	return swapChain->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent)
{
	return swapChain->GetParent(riid, ppParent);
}

/****IDXGIDeviceSubObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice)
{
	return globals::features::upscaling.dx12SwapChain.GetDevice(riid, ppDevice);
}

/****IDXGISwapChain****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags)
{
	return globals::features::upscaling.dx12SwapChain.Present(SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT buffer, _In_ REFIID riid, _COM_Outptr_ void** ppSurface)
{
	return globals::features::upscaling.dx12SwapChain.GetBuffer(buffer, riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL Fullscreen, _In_opt_ IDXGIOutput* pTarget)
{
	return swapChain->SetFullscreenState(Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget)
{
	return swapChain->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc)
{
	return swapChain->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	return globals::features::upscaling.dx12SwapChain.ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(_In_ const DXGI_MODE_DESC* pNewTargetParameters)
{
	return swapChain->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput)
{
	return swapChain->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats)
{
	return swapChain->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(_Out_ UINT* pLastPresentCount)
{
	return swapChain->GetLastPresentCount(pLastPresentCount);
}

void DX12SwapChain::SetColorSpace(bool enableHDR)
{
	if (!swapChain)
		return;

	if (enableHDR) {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		logger::info("[DX12SwapChain] Set color space to HDR10 (PQ/BT.2020)");
	} else {
		swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
		logger::info("[DX12SwapChain] Set color space to SDR (sRGB)");
	}
}

void DX12SwapChain::ClearUIBuffer()
{
	if (!uiBufferWrapped)
		return;

	CS_GPU_PASS("DX12SwapChain::ClearUIBuffer");
	const float clearColor[4]{};
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);
}

void DX12SwapChain::RetireDLSSGInputCopy(winrt::com_ptr<ID3D12Resource>& a_copy)
{
	if (!a_copy)
		return;
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	retiredDLSSGInputCopies.push_back({ std::move(a_copy), *std::max_element(std::begin(frameFenceValues), std::end(frameFenceValues)),
		streamline.dlssgInputFence.GetFence(), streamline.dlssgInputFence.GetTarget(), streamline.dlssgInputTargetsTracked, streamline.dlssgInputTargetStale });
}

void DX12SwapChain::ReleaseRetiredDLSSGInputCopies()
{
	if (retiredDLSSGInputCopies.empty() || !interopFence.fence12)
		return;
	const uint64_t presentDone = interopFence.fence12->GetCompletedValue();
	const auto& streamline = globals::features::upscaling.streamlineDX12;
	auto* inputFence = streamline.dlssgInputFence.GetFence();
	const uint64_t dlssgDone = inputFence ? inputFence->GetCompletedValue() : 0;
	// Latch the first target tracked after a stale retirement; waiting on the newest one never ends while DLSS-G lags.
	for (auto& retired : retiredDLSSGInputCopies) {
		if (retired.dlssgTargetStale && inputFence && streamline.dlssgInputTargetsTracked > retired.dlssgTargetsTracked) {
			retired.dlssgFence = inputFence;
			retired.dlssgFenceValue = streamline.dlssgInputFence.GetTarget();
			retired.dlssgTargetStale = false;
		}
	}
	std::erase_if(retiredDLSSGInputCopies, [&](const RetiredDLSSGInputCopy& a_retired) {
		if (presentDone < a_retired.presentFenceValue)
			return false;
		if (!streamline.dlssgResourcesRetained)
			return true;
		if (!a_retired.dlssgFence || a_retired.dlssgFence != inputFence)
			return true;
		return dlssgDone >= a_retired.dlssgFenceValue;
	});
}

std::optional<std::array<ID3D12Resource*, DX12SwapChain::kDLSSGInputCount>> DX12SwapChain::CopyDLSSGInputs(ID3D12GraphicsCommandList* a_commandList)
{
	static constexpr const wchar_t* kCopyNames[kDLSSGInputCount] = {
		L"DX12SwapChain::DLSSGDepthCopy",
		L"DX12SwapChain::DLSSGMotionVectorCopy",
		L"DX12SwapChain::DLSSGHUDLessColorCopy",
		L"DX12SwapChain::DLSSGUIColorAndAlphaCopy",
	};
	const WrappedResource* sources[kDLSSGInputCount] = { depthBufferShared12, motionVectorBufferShared12, swapChainBufferWrapped, uiBufferWrapped };

	std::array<ID3D12Resource*, kDLSSGInputCount> copies{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCopy{};
	std::array<D3D12_RESOURCE_BARRIER, kDLSSGInputCount * 2> toCommon{};
	uint32_t barrierCount = 0;
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		auto* source = sources[i] ? sources[i]->resource.get() : nullptr;
		if (!source)
			continue;
		auto sourceDesc = source->GetDesc();
		auto& copy = dlssgInputCopies[i];
		if (copy) {
			const auto copyDesc = copy->GetDesc();
			if (copyDesc.Width != sourceDesc.Width || copyDesc.Height != sourceDesc.Height || copyDesc.Format != sourceDesc.Format)
				RetireDLSSGInputCopy(copy);
		}
		if (!copy) {
			sourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
			sourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			sourceDesc.Alignment = 0;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
			if (FAILED(d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &sourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(copy.put())))) {
				static bool errorLogged = false;
				if (!std::exchange(errorLogged, true))
					logger::error("[DX12SwapChain] Could not allocate a DLSS-G input copy; frame generation is skipped this frame");
				return std::nullopt;
			}
			copy->SetName(kCopyNames[i]);
		}
		copies[i] = copy.get();
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		toCopy[barrierCount] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		toCommon[barrierCount++] = CD3DX12_RESOURCE_BARRIER::Transition(copies[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	}
	if (!barrierCount)
		return copies;

	a_commandList->ResourceBarrier(barrierCount, toCopy.data());
	for (uint32_t i = 0; i < kDLSSGInputCount; ++i) {
		if (copies[i])
			a_commandList->CopyResource(copies[i], sources[i]->resource.get());
	}
	a_commandList->ResourceBarrier(barrierCount, toCommon.data());
	return copies;
}

DX12SwapChain::BlurResources DX12SwapChain::GetBlurResources() const
{
	BlurResources res;
	if (swapChainBufferWrapped) {
		res.backbufferTex = swapChainBufferWrapped->resource11;
		res.backbufferRTV = swapChainBufferWrapped->rtv;
		res.backbufferSRV = swapChainBufferWrapped->srv;
	}
	if (uiBufferWrapped) {
		res.uiBufferSRV = uiBufferWrapped->srv;
		res.uiBufferRTV = uiBufferWrapped->rtv;
	}
	return res;
}

void DX12SwapChain::CreateSharedResources()
{
	auto renderer = globals::game::renderer;

	// Create depth buffer
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	main.texture->GetDesc(Util::AsW32(&texDesc));
	texDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::DepthBufferShared");

	// Create motion vector buffer
	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	motionVector.texture->GetDesc(Util::AsW32(&texDesc));
	motionVectorBufferShared12 = new WrappedResource(texDesc, d3d11Device.get(), d3d12Device.get(), "DX12SwapChain::MotionVectorBufferShared");
}
