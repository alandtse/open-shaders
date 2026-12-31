#pragma once

#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeRuntimeCapture.h"
#include "DX12NativeShadowTrace.h"
#include "DirectLighting.h"
#include "Feature.h"
#include "GlowingSurfaces.h"
#include "IlluminationSettings.h"
#include "IlluminationWorld.h"
#include "NativeLightPublication.h"
#include "RaytracedIllumination.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Native
{
	/** @brief Flat world-camera snapshot copied from the engine camera table. */
	struct CameraStateEntry
	{
		RE::BSGraphics::ViewData viewData;
		RE::NiPoint3 posAdjust;
		RE::NiPoint3 previousPosAdjust;
		bool useJitter;
	};

	/** @brief Reads an engine camera state entry into a flat snapshot. */
	[[nodiscard]] std::optional<CameraStateEntry> ReadCameraStateEntry(RE::BSGraphics::CameraStateData& entry, bool jittered);
	/** @brief Returns the current world camera state entry when available. */
	[[nodiscard]] std::optional<CameraStateEntry> GetWorldCameraStateEntry();

	/** @brief Builds world camera constants from a camera state entry. */
	[[nodiscard]] globals::FrameBuffer BuildWorldCameraFrameBuffer(const CameraStateEntry& entry);
}

/** @brief Publishes the native scene and dispatches primary DXR visibility. */
struct DX12NativeScene final
{
	/** @brief Draws native scene settings. */
	void DrawSettings();
	/** @brief Draws developer-only native scene diagnostics. */
	void DrawDevSettings();
	/** @brief Reports whether RT shadow overdrive is enabled. */
	bool RTShadowsOverdrive() const { return rtShadowsOverdrive.load(std::memory_order_relaxed); }
	/** @brief True for standalone RT Shadows or the fallback mask when direct lighting is unavailable. */
	bool UsesPerLightVisibility() const { return perLightVisibility.load(std::memory_order_relaxed); }
	/** @brief Returns the native light spatial settings. Traced direct light keeps every lamp where its author placed it. */
	DX12Native::NativeLightSettings NativeLLFSpatialSettings() const
	{
		return ReplacesShadowMaps() ? DX12Native::NativeLightSettings{ 0, 0 } : DX12Native::NativeLightSettings{ runtimeUnificationRadius.load(), preparedExclusionRadius.load() };
	}
	/** @brief Returns the light observation interval in frames. */
	uint32_t NativeLLFObservationInterval() const;
	/** @brief Returns diagnostic native scene status JSON. */
	json GetStatus() const;
	/** @brief Reports whether a geometry is present in the published TLAS. */
	bool CasterInTlas(RE::BSGeometry& geometry) const;
	/** @brief Records caster coverage counts for a geometry. */
	void AuditCasterCoverage(RE::BSGeometry& geometry) const;
	/** @brief Returns the current published top-level acceleration structure. */
	std::shared_ptr<const DX12Native::TopLevel> GetPublishedScene() const { return runtime ? runtime->acceleration.GetScene() : nullptr; }
	/** @brief Reports whether native scene work is enabled. */
	bool AllowsNativeSceneWork() const;
	/** @brief Draws the native scene diagnostic overlay. */
	void DrawOverlay();
	/** @brief Reports whether the native scene overlay is visible. */
	bool IsOverlayVisible() const;
	/** @brief Returns a render-pass observer for rigid caster observation. */
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass);
	/** @brief Select the frame's RTI consumers before light inventory observation. */
	void LatchIllumination();
	/** @brief Prepares native scene work before shadow maps. */
	void PreShadowMaps();
	/** @brief Prepares a loading destination through the acceleration worker. */
	void PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid);
	/** @brief Reports whether a whole-cell build was deferred for budget. */
	bool IsWholeCellBudgetDeferred(uint64_t revision) const { return runtime && runtime->acceleration.WholeCellBudgetDeferred(revision); }
	/** @brief Retires a budget-deferred whole-cell build. */
	bool RetireBudgetDeferredWholeCell(uint64_t revision)
	{
		if (!IsWholeCellBudgetDeferred(revision))
			return false;
		runtime->acceleration.Reset();
		runtime->geometryCapture.Reset();
		illuminationWorld.Reset();
		illumination.Reset();
		shareReceiver = false;
		shadowLightScope.store(0, std::memory_order_release);
		return true;
	}
	/** @brief Cancels runtime work for obsolete placements before the grid removes them. */
	void RejectRuntimePlacements(std::span<const DX12::ReferencePlacement> stale)
	{
		if (runtime)
			runtime->geometryCapture.RejectPlacements(stale);
	}
	/** @brief Loads native scene settings. */
	void LoadSettings(json& a_input);
	/** @brief Saves native scene settings. */
	static void SaveSettings(json& output, const DX12NativeScene* instance);
	/** @brief Dispatches visibility after opaque rendering. */
	void OnOpaqueRasterReady();
	/** @brief Share the current world camera's signed DXR depth with the material pass and composite. */
	[[nodiscard]] ID3D11ShaderResourceView* IlluminationDepth();
	/** @brief Consume the signed primary distance from this frame's DXR receiver. */
	DX12Native::IlluminationPass* SubmitIllumination(DX12Native::IlluminationInputs inputs);
	/** @brief Bind RT-only settings even when screen AO is the sole deferred signal. */
	ID3D11ShaderResourceView* IlluminationControls() { return illumination.Controls(frameIllumination, WantsCoverage()); }
	/** @brief Suppress engine SSAO only until present and only after the replacement is submitted. */
	void UpdateRasterAO(bool compositeReady, bool primaryReady, bool tracedAOReady);
	/** @brief Retire reconstruction histories and the secondary pipeline after a shader change. */
	void ResetIllumination()
	{
		illumination.ClearShader();
		if (runtime)
			runtime->shadows.ClearMotionShader();
		directLighting.Reset();
	}
	void PrepareIlluminationShader() { illumination.PrepareShader(); }
	/** @brief Whether traced visibility stands in for every shadow map this frame. */
	bool ReplacesShadowMaps() const;
	/** @brief Returns the glowing surfaces that act as lamps in this scene, or null. */
	std::shared_ptr<const DX12Native::GlowingSurfaces::Emitters> GlowingLamps() const { return glowingSurfaces.Get(); }
	/** @brief Whether direct light tracing failed and waits for a reset. */
	bool DirectLightingFailed() const { return directLighting.Failed(); }
	/** @brief Counts a shadow-map draw and returns whether traced visibility makes it unnecessary. */
	bool SkipShadowMapDraw();
	/** @brief Binds the world visibility volume for a compute pass, or clears the slots while shadow maps are in use. */
	void BindTracedVisibilityCompute(ID3D11DeviceContext* context) const;
	/** @brief Binds the world visibility volume for a pixel pass with isolated state. */
	void BindTracedVisibilityPixel(ID3D11DeviceContext* context) const;
	/** @brief Installs post-load camera hooks. */
	void PostPostLoad();
	/** @brief Prewarms native resources when frame jitter is ready. */
	void OnFrameJitterReady();
	/** @brief Records a built world camera entry. */
	void OnWorldCameraBuilt(const DX12Native::CameraStateEntry& entry, bool jittered);
	/** @brief Advances native producers once the world camera is published. */
	void OnWorldCameraPublished();
	/** @brief Reports whether the native frame is ready for dispatch. */
	bool IsNativeFrameReady() const;
	/** @brief Tracks loading menu transitions. */
	void OnLoadingMenuEvent(bool opening);
	/** @brief Applies pending loading resets at scene transitions. */
	void OnSceneTransitionReset(bool a_opening);
	/** @brief Releases native scene state when native DX12 stops. */
	void OnRuntimeDisabled();
	/** @brief Dispatches primary native visibility for the current frame. */
	void DispatchNativeVisibility(bool finalConsumer = false);
	/** @brief Binds published native visibility for consumers. */
	bool BindNativeVisibility(uint32_t frame, bool worldConsumer = false);
	/** @brief Returns the shadow slot index for a light in a frame. */
	uint32_t NativeShadowSlot(uint32_t frame, uint32_t index, const NativeLLF::Frame* pinned = nullptr) const;

private:
	bool CanTraceNativeShadowsInCurrentCell() const;
	void BindShadowVisibility(uint32_t frame, bool worldConsumer);
	void TraceDirectLighting(uint32_t frame, bool worldConsumer);
	bool nativeSessionStarted = false;
	std::atomic<bool> loadingResetPending{ false };
	void ApplyPendingLoadingReset();
	void ResetNativeFrameState();
	std::optional<GraphicsBackend> backend, shadowBackend;
	std::atomic<std::shared_ptr<const std::string>> shadowBackendFailure;
	bool EnsureShadowBackend();
	bool CanPrepareNativeFrame() const;
	void PrepareNativeFrame();
	void ObserveRigidCasterReady(RE::BSGeometry& geometry, uint32_t frame, const RE::BSShaderProperty* verifiedProperty);
	void PrewarmShadowResources(uint32_t frame, uint32_t scope);
	DX12Native::ShadowTraceControls ShadowControls(bool overdrive) const;
	std::atomic<uint32_t> renderOwnerThread{ 0 };
	uint32_t preparedNativeFrame = UINT32_MAX, preparedNativeScope = 0;
	uint64_t tracedMoverRevision = 0, tracedActorRevision = 0;
	bool preparingNativeFrame = false;
	uint32_t dispatchOfferFrame = UINT32_MAX, consumerTimingFrame = UINT32_MAX;
	int64_t dispatchOfferQpc = 0;
	struct Runtime
	{
		DX12Native::RuntimeGeometryCapture geometryCapture;
		DX12Native::AccelerationWorker acceleration;
		DX12Native::ShadowMaskTrace shadows;
	};
	std::optional<Runtime> runtime;
	DX12Native::IlluminationWorld illuminationWorld;
	DX12Native::IlluminationPass illumination;
	DX12Native::DirectLightingPass directLighting;
	DX12Native::GlowingSurfaces glowingSurfaces;
	// Shadow frames are pooled, so a pointer would match a later trace in the same slot and skip it.
	uint64_t directReceiverValue = 0, attemptedReceiverValue = 0;
	uint32_t settingsFrame = UINT32_MAX, rejectedCameraFrame = UINT32_MAX, glowFrame = UINT32_MAX;
	uint64_t glowRevision = 0;
	uint32_t directRetryFrame = UINT32_MAX;
	uint32_t illuminationScope = 0;
	std::atomic<bool> needWorld{ false };
	DX12::IlluminationSettings frameIllumination;
	const RE::ImageSpaceManager::SAOEffectParams* suppressedAO = nullptr;  // Identity only. Never dereference a saved engine pointer.
	std::atomic<bool> perLightVisibility{ true };
	float4 dominantLight{};
	bool shareReceiver = false;
	std::unique_ptr<DX12Native::NativeCharacterCasters> characterCasters;
	SharedFence nativeVisibilityConsumed;
	std::shared_ptr<const DX12Native::ShadowMaskFrame> boundCurrent;
	bool handOverFailureLogged = false;
	uint64_t tracedInventoryRevision = 0;
	struct RetiringVisibility
	{
		std::shared_ptr<const DX12Native::ShadowMaskFrame> frame;
		uint64_t consumed = 0;
	};
	std::array<RetiringVisibility, 6> retiringVisibility;
	void CollectVisibility(bool drain);
	void RetireNativeVisibility();
	struct SettingsDefaults
	{
		static constexpr bool staticLightGuides = true, overdrive = false, softShadows = true, debugRTLights = false;
		static constexpr float shadowSoftness = 0.65f;
		static constexpr uint32_t runtimeRadius = DX12Native::kDefaultRuntimeUnificationRadius;
		static constexpr uint32_t preparedRadius = DX12Native::kDefaultPreparedExclusionRadius;
	};
	std::atomic<bool> staticLightGuides{ SettingsDefaults::staticLightGuides };
	std::atomic<bool> rtShadowsOverdrive{ SettingsDefaults::overdrive };
	std::atomic<bool> softShadows{ SettingsDefaults::softShadows };
	std::atomic<float> shadowSoftness{ SettingsDefaults::shadowSoftness };
	std::atomic<uint32_t> shadowLightScope{ 0 };
	std::atomic<uint32_t> nativeReadyFrame{ UINT32_MAX };
	std::atomic<bool> debugRTLights{ SettingsDefaults::debugRTLights };
	bool WantsLightPreview() const;
	static constexpr uint32_t kCoverageView = 4;
	bool WantsShadowDiagnostic() const;
	bool WantsCoverage() const;
	void DrawShadowDiagnostic();
	std::atomic<uint32_t> shadowDiagnosticMode{ 0 }, shadowDiagnosticLight{ 0 }, shadowDiagnosticGeometry{ 0 };
	std::atomic<bool> shadowDiagnosticReceiverOnly{ false };
	std::array<std::atomic<uint64_t>, 8> geometryRejectionCounts{};
	std::atomic<uint32_t> runtimeUnificationRadius{ SettingsDefaults::runtimeRadius };
	std::atomic<uint32_t> preparedExclusionRadius{ SettingsDefaults::preparedRadius };
	std::atomic<bool> coverageAudit{ false };
	mutable std::atomic<uint64_t> coveredCasterChecks{ 0 }, missingCasterChecks{ 0 };
};
