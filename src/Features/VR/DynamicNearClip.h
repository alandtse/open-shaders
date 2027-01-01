#pragma once

#include "Buffer.h"
#include "NearClipController.h"
#include "Utils/LazyShader.h"
#include "Utils/StagingReadbackRing.h"
#include <array>
#include <limits>
#include <memory>
#include <optional>

/** @brief VR world-camera near-plane controller and asynchronous two-eye depth probe. */
class VRDynamicNearClip
{
public:
	/** @brief User-configurable adaptive near-clip settings. */
	VRNearClipSettings settings;

	/** @brief Install the verified Skyrim VR 1.4.15 camera preparation call hook. */
	void Install();
	/** @brief Allocate the tiny probe/readback resources; failure leaves the engine camera intact. */
	void SetupResources();
	/** @brief Recreate the standalone probe shader after a cache clear. */
	void ClearShaderCache();
	/** @brief Set the source frustums before Skyrim rebuilds projections and culling data. */
	void BeforeCameraUpdate();
	/** @brief Sample the existing world depth prepass or completed opaque depth. */
	void CaptureDepth(const RE::NiCamera* camera, ID3D11ShaderResourceView* prepassDepth = nullptr, ID3D11ShaderResourceView* terrainDepth = nullptr);
	/** @brief Begin sampling within the existing world depth prepass. */
	void BeginWorldDepth();
	/** @brief Finish the world depth prepass and submit its probe. */
	void FinishWorldDepth();
	/** @brief Whether the near clip is switched on and its hook, shader and readback all work. */
	bool CanRun() const;
	/** @brief Whether this camera frame uses the adaptive override, including pending restoration. */
	bool IsControllingCamera() const { return controlledCamera.get() != nullptr; }
	/** @brief Draw controls and observed projection values in the VR settings panel. */
	void DrawSettings();
	/** @brief Draw the optional diagnostic HUD in the helper's headset context. */
	void DrawReadout();

private:
	struct EyeDepth
	{
		float absoluteNearest;
		float relevantNearest;
		uint32_t validSamples;
		uint32_t padding;
	};
	struct alignas(16) ProbeConstants
	{
		float4 cameraData;
		uint32_t width;
		uint32_t height;
		uint32_t hasTerrainDepth;
		float padding = 0.0f;
	};
	static_assert(sizeof(ProbeConstants) == 32);
	static_assert(sizeof(EyeDepth) == 16);

	void RestoreCamera();
	void ReadDepth(double now);
	bool CheckProjection(const float4& cameraData);
	ID3D11ComputeShader* GetProbeShader();
	void Fail(const char* reason);
	void WaitForCamera(const char* reason);
	void DrawValues();
	void UpdateVanillaFogOverride();

	VRNearClipController controller;
	RE::NiPointer<RE::NiCamera> controlledCamera;
	std::array<float, 2> savedNear{};
	float savedBufferNear = 0.0f;
	float savedMinimum = 0.0f;
	float savedRatio = 0.0f;
	float appliedNear = 0.0f;
	float targetNear = 0.1f;
	std::array<float, 2> observedNear{};
	std::array<float, 2> cachedNear{};
	float observedEngineNear = 0.0f;
	std::array<float, 2> inputNear{};
	std::array<float, 2> inputFar{};
	float inputMinimumNear = 0.0f;
	float inputFarNearRatio = 0.0f;
	// "No sample yet" sentinel, detected downstream via std::isfinite(); real
	// under -ffast-math, harmless here since these are never involved in
	// fast-math-optimized arithmetic before that check.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnan-infinity-disabled"
	std::array<float, 2> nearest{ std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity() };
	std::array<float, 2> absoluteNearest{ std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity() };
#pragma clang diagnostic pop
	uint64_t acceptedSerial = 0;
	uint32_t updateFrame = UINT32_MAX;
	uint32_t captureFrame = UINT32_MAX;
	double lastUpdate = 0.0;
	double lastSample = 0.0;
	double lastLog = 0.0;
	double lastProjectionLog = 0.0;
	bool hookReady = false;
	bool resourcesReady = false;
	bool failed = false;
	bool ssgiReleaseResetPending = false;
	std::optional<bool> vanillaFogBeforeOverride;
	const char* status = "Waiting for camera";
	Util::LazyShader<ID3D11ComputeShader> probeShader;
	winrt::com_ptr<ID3D11Buffer> probeResult;
	winrt::com_ptr<ID3D11UnorderedAccessView> probeUAV;
	std::unique_ptr<ConstantBuffer> probeConstants;
	/** @brief Per slot: the wall-clock time the depth was captured. */
	Util::StagingReadbackRing<ID3D11Buffer, 3, double> readbacks;
	bool collectingWorldDepth = false;
};
