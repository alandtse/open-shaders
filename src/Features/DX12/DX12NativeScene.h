#pragma once

#include "../OverlayFeature.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeLightWorker.h"
#include "DX12NativeRasterCapture.h"
#include "DX12NativeRuntimeCapture.h"
#include "DX12NativeShadowTrace.h"
#include "SCMNativePolicy.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

/** @brief Independent early opaque raster capture for native DX12. */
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
	uint32_t NativeShadowConfig(uint32_t frame) const;
	float NativeShadowDepthTolerance() const { return receiverTolerance; }
	float NativeShadowRelativeTolerance() const { return receiverRelativeTolerance; }
	bool ForcePortalStrict() const { return forcePortalStrict.load(std::memory_order_relaxed); }
	uint32_t ParticleLightMode() const { return particleLightMode.load(std::memory_order_relaxed); }
	DX12Native::NativeLightSettings NativeLLFSpatialSettings() const { return { runtimeUnificationRadius.load(), preparedExclusionRadius.load(), additivePreparedEmission.load(), false }; }
	uint32_t NativeLLFObservationInterval() const { return lightObservationFrames.load(std::memory_order_relaxed); }
	bool ShadowOverdriveEnabled() const { return shadowOverdrive.load(std::memory_order_relaxed); }
	void RegisterUxActions() override;
	json GetStatus() const;
	bool CasterInTlas(RE::BSGeometry& geometry) const;
	void AuditCasterCoverage(RE::BSGeometry& geometry) const;
	bool WantsExactShadowOrigins() const { return frameExactShadowLights.load(std::memory_order_relaxed); }
	void ObserveScheduledShadowOrigin(const RE::NiLight* light, const RE::NiPoint3& origin);
	std::shared_ptr<const DX12Native::TopLevel> GetPublishedScene() const { return acceleration.GetScene(); }
	/** @brief The selected mode's exterior preparation and shadow contribution setting. */
	bool AllowsOutdoorContribution() const;
	/** @brief Comparison never admits native scene work, even for interiors. */
	bool AllowsNativeSceneWork() const;
	bool AllowsScenePreparation(bool exterior) const { return AllowsNativeSceneWork() && (!exterior || AllowsOutdoorContribution()); }
	void DrawOverlay() override;
	bool IsOverlayVisible() const override;
	bool WantsRenderPassHook() const override;
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass) override;
	bool WantsPreShadowMapsHook() const override;
	void PreShadowMaps() override;
	/** @brief Prepares a loading destination through the same acceleration worker without scene ownership. */
	void PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid);
	/** @brief Retires a whole-cell build when it cannot fit the current DXGI budget. */
	bool RetireBudgetDeferredWholeCell(uint64_t revision)
	{
		if (!acceleration.WholeCellBudgetDeferred(revision))
			return false;
		acceleration.Reset();
		shadowLightScope.store(0, std::memory_order_release);
		shadowLights.store(nullptr, std::memory_order_release);
		return true;
	}
	void LoadSettings(json& a_input) override;
	void SaveSettings(json& a_output) override;
	void RestoreDefaultSettings() override;
	bool WantsOpaqueRasterReadyHook() const override;
	void OnOpaqueRasterReady() override;
	bool WantsDepthPrepassReadyHook() const override;
	void OnDepthPrepassReady() override;
	/** @brief Observe CPU-backed opaque rigid geometry from SCM or normal render passes. */
	void ObserveSCMRigidCaster(RE::BSGeometry& geometry, bool requireStability = false);
	/** @brief SCM hands native-owned lights' static casters to RayQuery and retains movers. */
	bool OwnsStaticForLight(RE::BSShadowLight* light, int32_t slot) const;
	/** @brief Frame-wide policy established before SCM scheduling. */
	DX12::SCMNativeMode GetFrameNativeMode() const;
	// Snapshot LLF/SCM point-light parameters without altering the DX11 light.
	void ObserveRuntimeLight(RE::BSShadowLight* light, uint32_t referenceID, bool flickers,
		const RE::NiPoint3& restOrigin);
	void OnLoadingMenuEvent(bool opening) override;
	void OnSceneTransitionReset(bool a_opening) override;
	void OnRuntimeDisabled() override;

	/** @brief Raw mode-sized shadow output, independently fenced for Native Composite. */
	std::shared_ptr<const DX12Native::ShadowMaskFrame> GetShadowMask(uint32_t frame) const;
	void BindNativeVisibility(uint32_t frame);
	uint32_t NativeShadowSlot(uint32_t frame, uint32_t index) const;
	uint32_t NativeShadowSlotForSource(uint32_t frame, const RE::NiLight* source) const;

private:
	/** @brief Gates native scene work; never disables DX11 baseline shadows. */
	bool CanOffloadShadowsInCurrentCell() const;
	bool nativeSessionStarted = false;  // Render/main-thread lifecycle.
	std::atomic<bool> loadingResetPending{ false };
	void ApplyPendingLoadingReset();
	std::optional<GraphicsBackend> backend;
	DX12Native::RasterCapture raster;
	DX12Native::RuntimeGeometryCapture geometryCapture;
	DX12Native::AccelerationWorker acceleration;
	DX12Native::ShadowMaskTrace shadows;
	std::unique_ptr<DX12Native::NativeCharacterCasters> characterCasters;
	std::atomic<uint32_t> characterUpdateInterval{ 1u };
	SharedFence nativeVisibilityConsumed;
	std::shared_ptr<const DX12Native::ShadowMaskFrame> boundCurrent, boundPrevious, boundOlder;
	std::vector<uint32_t> boundSlots;
	std::unordered_map<uintptr_t, uint32_t> boundSourceSlots;
	void RetireNativeVisibility();
	std::atomic<bool> shadowOverdrive{ true }, nearExclusion{ true };
	std::atomic<bool> forcePortalStrict{ false };
	std::atomic<uint32_t> particleLightMode{ 0u };  // 0 original, 1 point, 2 spot
	float exclusionRadiusPerLight = 16.0f, shadowReach = 1.2f;
	bool stochasticEmitterSampling = true;
	float emitterRadiusMultiplier = 0.65f;
	// One immutable, ordered light selection shared by SCM and the RayQuery dispatch.
	std::atomic<std::shared_ptr<const std::vector<DX12::PreparedLight>>> shadowLights;
	std::atomic<uint32_t> shadowLightScope{ 0 };
	std::atomic<DX12::SCMNativeMode> frameNativeMode{ DX12::SCMNativeMode::Disabled };
	std::atomic<uint32_t> frameNativeModeID{ UINT32_MAX };
	std::atomic<bool> outdoorShadowOffloading{ false };  // Off by default; vanilla raster shadows are unaffected.
	std::atomic<bool> outdoorFullRT{ false };
	std::atomic<bool> debugOffloadLights{ false };
	std::atomic<bool> debugRTLights{ false };
	bool WantsLightPreview(DX12::SCMNativeMode mode) const;
	uint32_t fullRTQuality = DX12Native::kShadowQualityQuality;
	int qualitySpatialRadius = 1, performanceSpatialRadius = 2;
	bool qualityFilterDirect = false, performanceFilterDirect = true;
	float receiverTolerance = 2.0f, receiverRelativeTolerance = 0.002f;
	std::atomic<uint32_t> runtimeUnificationRadius{ DX12Native::kDefaultRuntimeUnificationRadius };
	std::atomic<uint32_t> preparedExclusionRadius{ DX12Native::kDefaultPreparedExclusionRadius };
	std::atomic<bool> additivePreparedEmission{ true };
	std::atomic<uint32_t> lightObservationFrames{ DX12Native::kDefaultLightObservationFrames };
	std::shared_ptr<const DX12Native::NativeLightPublication> CollectFullRTLights(uint32_t frame);
	bool ObserveFullRuntimeLights();
	DX12Native::NativeLightWorker lightWorker;
	std::shared_ptr<const DX12::Grid> fullRequestedGrid;
	std::shared_ptr<const std::vector<DX12Native::NativeRuntimeEmitter>> fullRuntimeSnapshot, fullRequestedRuntime;
	DX12Native::NativeLightSettings fullRequestedSettings;
	uint32_t fullRuntimeCell = 0, fullLastObservation = 0, fullLastRequestFrame = 0;
	bool fullObserved = false;
	void ResetFullLightInventory();
	struct RuntimeLightSample
	{
		const RE::NiLight* source = nullptr;  // Identity of the SCM light actually observed.
		uint32_t referenceID = 0;             // Corresponding prepared native-scene emitter.
		DX12::PreparedLight value;
	};
	std::atomic<bool> coverageAudit{ false };
	std::atomic<bool> earlyTraceExperiment{ false };
	std::atomic<bool> lightVisibilityExperiment{ false };
	std::atomic<bool> exactShadowLights{ false }, frameExactShadowLights{ false };
	std::unordered_map<uintptr_t, float3> scheduledOrigins;
	uint32_t scheduledOriginsFrame = UINT32_MAX;
	std::vector<DX12::PreparedLight> lightsAtShadowOrigins;
	std::atomic<uint32_t> movingOriginCount{ 0 };
	mutable std::atomic<uint64_t> coveredCasterChecks{ 0 }, missingCasterChecks{ 0 };
	mutable std::atomic<uint64_t> ownershipGranted{ 0 };
	mutable std::mutex runtimeLightMutex;
	uint32_t runtimeLightFrame = UINT32_MAX;
	std::vector<RuntimeLightSample> runtimeLightSamples;
	// Full-shadow membership is independent of SCM selection. Keep emitter identity alive
	// only while the source belongs to the active world light lists.
	struct FullRuntimeLight
	{
		RE::NiPointer<RE::NiLight> source;
		DX12::PreparedLight value;
		uint32_t placedReference = 0;
		uint64_t seen = 0;
		bool supported = false, sampled = false, active = false, shadowLight = false;
	};
	std::unordered_map<const RE::NiLight*, FullRuntimeLight> fullRuntimeLights;
	uint32_t fullRuntimeScope = 0;
	uint64_t fullLightVisit = 0;
};
