#pragma once

#include "Feature.h"
#include "Utils/LazyShader.h"
#include "Utils/Subrect.h"
#ifdef DEVBENCH_BRIDGE_ENABLED
#	include "Features/Screenshot/BurstAdapter.h"
#endif
#include <DirectXTex.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>

class Texture2D;

class ScreenshotSequenceCapture;

struct ScreenshotFeature : public Feature
{
	/** Leaves the native sequence controller idle until capture is requested. */
	ScreenshotFeature();
	/** @brief Stops the background screenshot worker thread on destruction. */
	virtual ~ScreenshotFeature();
	virtual std::string GetName() override { return "Screenshot"; }
	virtual std::string GetDisplayName() override { return T("feature.screenshot.name", "Screenshot"); }
	virtual std::string GetShortName() override { return "Screenshot"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }

	virtual bool SupportsVR() override { return true; }  // fork: VR screenshots (per-eye Subrect presets)

	/** @brief Returns true, indicating this feature's settings are always visible in the menu. */
	virtual bool IsInMenu() const override;

	/** @brief Draws the ImGui settings UI for screenshot path, format, crop, and hotkey configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& a_json) override;
	void ApplyContextualDefaults(json& defaults) const override;
	virtual void SaveSettings(json& a_json) override;
	/** @brief Invalidates the explicit UI capture compositor. */
	void ClearShaderCache() override;
	/** @brief Resets transient state (no-op for this feature). */
	virtual void Reset() override;
	/** @brief Called after all features are loaded (no-op for this feature). */
	virtual void PostPostLoad() override;
	void RegisterUxActions() override;

	/** @brief How a requested capture ended, reported from the save worker thread. */
	struct CaptureResult
	{
		bool ok = false;
		uint32_t width = 0;
		uint32_t height = 0;
		/** @brief True only when the saved image is a source drawn without the HUD. */
		bool uiExcluded = false;
		/** @brief Engine frame whose image was copied on the render thread. */
		uint32_t renderFrame = 0;
	};

	/** @brief One capture to an explicit PNG path, of the whole source or a UV sub-region, with an optional completion callback. */
	struct CaptureRequest
	{
		std::filesystem::path outputPath;
		std::optional<Util::Subrect::UVRegion> region;
		/** @brief Use a HUD-free source when one exists (flat SDR or HDR); otherwise the capture includes the HUD and reports it. */
		bool excludeUi = false;
		std::function<void(const CaptureResult&)> onComplete;
	};

	/**
	 * @brief Queues one capture for the next present. The file is a PNG at request.outputPath and gets
	 *        no crop preset, clipboard copy or HUD notice, so a tool can call it between user captures.
	 *        A user capture requested in the same frame is served on the following frame.
	 * @return False when another request is already waiting or a frame sequence is active.
	 */
	bool RequestCapture(CaptureRequest request);

	/** @brief Captures a screenshot from the current back buffer and enqueues it for async encoding and save. A request saves to its own path instead of the user's screenshot folder. */
	void Capture(std::optional<CaptureRequest> request = std::nullopt);
	/** @brief Polls GPU readbacks and requested captures on the render thread before wrapped buffers are cleared. */
	void ProcessCaptureRequest();
	/** Dispatches the explicit, versioned native frame-sequence API. */
	json HandleSequenceRequest(const json& request);
#ifdef DEVBENCH_BRIDGE_ENABLED
	/** Supplies DevBench's registered golden-reference capture provider. */
	json HandleReferenceCapture(const json& request, std::function<void(const json&)> completion);
	/**
	 * @brief Starts a DevBench `capture` burst on the native sequence engine; the frames land as <prefix>_NNNN.png in
	 *        request.outputDir with a manifest beside them. a_progress and a_finished run on the render thread.
	 * @return False with a reason in a_error when the burst cannot start.
	 */
	bool StartBurst(OS::Capture::Burst::Request request, OS::Capture::Burst::Adapter::Notify a_progress, OS::Capture::Burst::Adapter::Notify a_finished, uint64_t& a_runId, std::string& a_error);
	/** @return The latest burst's status when a_runId names it. */
	[[nodiscard]] std::optional<OS::Capture::Burst::Status> GetBurstStatus(uint64_t a_runId) const;
#endif
	/** Stops frame scheduling when the feature is disabled. */
	void OnRuntimeDisabled() override;
	/** @brief Copies the scene before the HUD draws when an SDR capture is pending, so screenshots exclude the HUD and menu blur. */
	void SnapshotCleanScene();
	/** @brief Returns this frame's pre-UI snapshot, or nullptr if none was taken. */
	ID3D11Texture2D* GetFreshCleanScene() const;
	/**
	 * @brief Drops a queued vanilla Multi-Screenshot (Ctrl+PrintScreen) while vanilla screenshots are disabled.
	 * Its TestCameraPath mode locks game time to 33 ms per frame, speeding the game up. Call after input dispatch.
	 */
	void SuppressVanillaMultiScreenshot() const;
	bool applyCropToScreenshot = true;

	// Settings
	std::string screenshotPath = "Screenshots";
	// HDR PNG quantization (7-16); used when HDR Display captures the back buffer.
	unsigned int hdrPngBitDepth = 11;
	bool hdrUseAvif = false;
	// Strip cICP from HDR PNGs so Discord falls back to the embedded ICC profile.
	bool fixDiscordHdr = true;
	// SDR output.
	bool sdrUsePng = true;
	// After save, put the file path on the clipboard (CF_HDROP).
	bool copyToClipboard = true;
	// Suppress the game's own PrintScreen capture by clearing bAllowScreenShot in memory, and its Multi-Screenshot.
	bool disableVanillaScreenshot = true;

	std::atomic<bool> captureRequested{ false };

private:
#ifdef DEVBENCH_BRIDGE_ENABLED
	OS::Capture::Burst::Adapter burstAdapter;
#endif
	const std::unique_ptr<ScreenshotSequenceCapture> sequenceCapture;
	int sequenceFrameCount;
	int sequenceIntervalFrames = 1;
	int sequenceStartDelayFrames = 0;
	bool uiSequencePending = false;
	std::string uiSequenceId;
	std::string uiSequenceMessage;
	std::chrono::steady_clock::time_point nextSequencePoll{};
	void DrawSequenceSettings();
	struct PendingScreenshot
	{
		winrt::com_ptr<ID3D11Texture2D> stagingTexture;
		DirectX::ScratchImage image;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t width = 0;
		uint32_t height = 0;
		std::filesystem::path outputPath;
		bool saveAsHdrPng = false;
		bool saveAsHdrAvif = false;
		bool saveAsSdrPng = false;
		int hdrPngBitDepth = 11;
		bool fixDiscordHdr = true;
		bool copyToClipboard = false;
		bool silent = false;
		bool uiExcluded = false;
		uint32_t renderFrame = 0;
		std::function<void(const CaptureResult&)> onComplete;
	};

	std::mutex pendingRequestMutex;
	std::optional<CaptureRequest> pendingRequest;

	std::mutex screenshotQueueMutex;
	std::condition_variable screenshotQueueCV;
	std::queue<PendingScreenshot> screenshotQueue;
	std::thread screenshotWorker;
	bool screenshotWorkerRunning = false;
	std::atomic<uint32_t> screenshotsInFlight{ 0 };
	// Render thread only: the worker never touches the immediate context.
	std::vector<PendingScreenshot> pendingReadbacks;
	Util::Subrect::Controller subrect;
	// bAllowScreenShot as loaded from Skyrim.ini, captured before we first override it.
	std::optional<bool> vanillaScreenshotDefault;

	// SRV-readable copy used when the capture source's own SRV can't be sampled
	// directly (kFRAMEBUFFER on flat aliases the swap-chain backbuffer).
	winrt::com_ptr<ID3D11Texture2D> previewCacheTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> previewCacheSRV;
	std::unique_ptr<Texture2D> compositeTexture;
	Util::LazyShader<ID3D11ComputeShader> compositeCS;
	bool compositeCSFailureLogged = false;
	ID3D11ComputeShader* GetCompositeCS();
	std::unique_ptr<Texture2D> cleanSceneTexture;
	uint32_t cleanSceneFrame = UINT32_MAX;
	// Render thread only: a request already waited one frame for its pre-UI snapshot.
	bool captureDeferred = false;
	// Render thread only: set while the crop preview is drawn so the next frame snapshots the clean scene.
	bool previewVisible = false;

	/** @brief Polls in-flight staging copies without stalling and enqueues the finished ones for encoding. */
	void ProcessPendingReadbacks();
	/** @brief Writes bAllowScreenShot:Display in memory from disableVanillaScreenshot, restoring the ini value when off. */
	void ApplyVanillaScreenshotSetting();
	void EnsureWorkerThread();
	void StopWorkerThread();
	void EnqueueScreenshot(PendingScreenshot&& screenshot);
	void ScreenshotWorkerLoop();
	void EnsurePreviewCache(ID3D11Texture2D* sourceTexture);
	/** @brief Combines frame-generation scene and UI buffers for a displayed-frame capture. */
	ID3D11Texture2D* CompositeCapture(ID3D11Texture2D* sourceTexture, ID3D11ShaderResourceView* sceneSRV, ID3D11ShaderResourceView* uiSRV);
	static void ShowInGameNotification(std::string message);
};
