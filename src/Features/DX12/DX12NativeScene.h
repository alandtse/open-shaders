#pragma once

#include "../OverlayFeature.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeRuntimeCapture.h"
#include "DX12NativeShadowTrace.h"
#include "NativeLightPublication.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Util
{
	struct CameraStateEntry;
}

// Native primary DXR receiver and per-light surface visibility.
struct DX12NativeScene final : OverlayFeature
{
	std::string GetName() override { return "DX12 Native Scene"; }
	std::string GetShortName() override { return "DX12NativeScene"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool IsCore() const override { return true; }
	bool IsAlwaysEnabled() const override { return true; }
	bool IsInMenu() const override { return false; }
	bool IsInFeatureList() const override { return false; }
	bool SupportsVR() override { return false; }

	void DrawSettings() override;
	void DrawDevSettings();
	bool RTShadowsOverdrive() const { return rtShadowsOverdrive.load(std::memory_order_relaxed); }
	DX12Native::NativeLightSettings NativeLLFSpatialSettings() const { return { runtimeUnificationRadius.load(), preparedExclusionRadius.load() }; }
	uint32_t NativeLLFObservationInterval() const;
	void RegisterUxActions() override;
	json GetStatus() const;
	bool CasterInTlas(RE::BSGeometry& geometry) const;
	void AuditCasterCoverage(RE::BSGeometry& geometry) const;
	std::shared_ptr<const DX12Native::TopLevel> GetPublishedScene() const { return runtime ? runtime->acceleration.GetScene() : nullptr; }
	// Native scene work follows boot-latched NativeLLF ownership.
	bool AllowsNativeSceneWork() const;
	void DrawOverlay() override;
	bool IsOverlayVisible() const override;
	bool WantsRenderPassHook() const override;
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass) override;
	bool WantsPreShadowMapsHook() const override;
	void PreShadowMaps() override;
	// Prepares a loading destination through the same acceleration worker without scene ownership.
	void PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid);
	// Retires a whole-cell build when it cannot fit the current DXGI budget.
	bool IsWholeCellBudgetDeferred(uint64_t revision) const { return runtime && runtime->acceleration.WholeCellBudgetDeferred(revision); }
	bool RetireBudgetDeferredWholeCell(uint64_t revision)
	{
		if (!IsWholeCellBudgetDeferred(revision))
			return false;
		runtime->acceleration.Reset();
		runtime->geometryCapture.Reset();
		shadowLightScope.store(0, std::memory_order_release);
		return true;
	}
	void LoadSettings(json& a_input) override;
	void SaveSettings(json& a_output) override;
	void RestoreDefaultSettings() override;
	bool WantsOpaqueRasterReadyHook() const override;
	void OnOpaqueRasterReady() override;
	void PostPostLoad() override;
	void OnFrameJitterReady();
	void OnWorldCameraBuilt(const Util::CameraStateEntry& entry, bool jittered);
	void OnWorldCameraPublished();
	// Observe CPU-backed opaque rigid geometry from SCM or normal render passes.
	void ObserveRigidCaster(RE::BSGeometry& geometry);
	// Frame-wide policy established before SCM scheduling.
	bool IsNativeFrameReady() const;
	void OnLoadingMenuEvent(bool opening) override;
	bool WantsLoadingMenuEvent() const override { return true; }
	void OnSceneTransitionReset(bool a_opening) override;
	void OnRuntimeDisabled() override;
	// Submit once the world camera and ordered light inventory are available.
	void DispatchNativeVisibility(bool finalConsumer = false);
	void BindNativeVisibility(uint32_t frame, bool worldConsumer = false);
	uint32_t NativeShadowSlot(uint32_t frame, uint32_t index, const NativeLLF::Frame* pinned = nullptr) const;

private:
	// Gates native scene work; never disables DX11 baseline shadows.
	bool CanTraceNativeShadowsInCurrentCell() const;
	bool nativeSessionStarted = false;  // Render/main-thread lifecycle.
	std::atomic<bool> loadingResetPending{ false };
	void ApplyPendingLoadingReset();
	void ResetNativeFrameState();
	std::optional<GraphicsBackend> backend, shadowBackend;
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
	std::unique_ptr<DX12Native::NativeCharacterCasters> characterCasters;
	SharedFence nativeVisibilityConsumed;
	std::shared_ptr<const DX12Native::ShadowMaskFrame> boundCurrent;
	uint64_t tracedInventoryRevision = 0;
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
	// One immutable, ordered light selection shared by SCM and the RayQuery dispatch.
	std::atomic<uint32_t> shadowLightScope{ 0 };
	std::atomic<uint32_t> nativeReadyFrame{ UINT32_MAX };
	std::atomic<bool> debugRTLights{ SettingsDefaults::debugRTLights };
	bool WantsLightPreview() const;
	bool WantsShadowDiagnostic() const;
	void DrawShadowDiagnostic();
	std::atomic<uint32_t> shadowDiagnosticMode{ 0 }, shadowDiagnosticLight{ 0 }, shadowDiagnosticGeometry{ 0 };
	std::atomic<bool> shadowDiagnosticReceiverOnly{ false };
	std::array<std::atomic<uint64_t>, 8> geometryRejectionCounts{};
	std::atomic<uint32_t> runtimeUnificationRadius{ SettingsDefaults::runtimeRadius };
	std::atomic<uint32_t> preparedExclusionRadius{ SettingsDefaults::preparedRadius };
	std::atomic<bool> coverageAudit{ false };
	mutable std::atomic<uint64_t> coveredCasterChecks{ 0 }, missingCasterChecks{ 0 };
};
