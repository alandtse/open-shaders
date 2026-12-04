#pragma once

#include "../OverlayFeature.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12NativeFogVisibility.h"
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

/** @brief Native scene residency and camera-driven deterministic per-light shadows. */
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
	bool ForcePortalStrict() const { return forcePortalStrict.load(std::memory_order_relaxed); }
	uint32_t ParticleLightMode() const { return particleLightMode.load(std::memory_order_relaxed); }
	DX12Native::NativeLightSettings NativeLLFSpatialSettings() const { return { runtimeUnificationRadius.load(), preparedExclusionRadius.load() }; }
	uint32_t NativeLLFObservationInterval() const { return lightObservationFrames.load(std::memory_order_relaxed); }
	void RegisterUxActions() override;
	json GetStatus() const;
	bool CasterInTlas(RE::BSGeometry& geometry) const;
	void AuditCasterCoverage(RE::BSGeometry& geometry) const;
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
		return true;
	}
	void LoadSettings(json& a_input) override;
	void SaveSettings(json& a_output) override;
	void RestoreDefaultSettings() override;
	bool WantsOpaqueRasterReadyHook() const override;
	void OnOpaqueRasterReady() override;
	/** @brief Observe CPU-backed opaque rigid geometry from SCM or normal render passes. */
	void ObserveRigidCaster(RE::BSGeometry& geometry);
	/** @brief Frame-wide policy established before SCM scheduling. */
	bool IsNativeFrameReady() const;
	void OnLoadingMenuEvent(bool opening) override;
	void OnSceneTransitionReset(bool a_opening) override;
	void OnRuntimeDisabled() override;
	/** @brief Offer independently observed receiver grids to the native producer. */
	void PrepareFogVisibility();
	/** @brief Observe a receiver description and acquire only a completed fog publication. */
	ID3D11ShaderResourceView* BeginFogVisibility(const DX12Native::FogReceiverGrid& grid);
	/** @brief Mark the last volume shading dispatch that used the visibility texture. */
	void EndFogVisibility() { for (auto& stream : fogVisibility) stream.End(); }

	void RequestNativeShadows(uint32_t frame, bool firstPerson = false);
	void BindNativeVisibility(uint32_t frame, bool firstPerson = false);
	uint32_t NativeShadowSlot(uint32_t frame, uint32_t index) const;
	uint32_t NativeShadowSlotForSource(uint32_t frame, const RE::NiLight* source) const;

private:
	/** @brief Gates native scene work; never disables DX11 baseline shadows. */
	bool CanOffloadShadowsInCurrentCell() const;
	bool nativeSessionStarted = false;  // Render/main-thread lifecycle.
	std::atomic<bool> loadingResetPending{ false };
	void ApplyPendingLoadingReset();
	std::optional<GraphicsBackend> backend;
	std::array<DX12Native::FogVisibility, 2> fogVisibility;
	std::array<std::optional<DX12Native::FogReceiverGrid>, 2> fogGrids;
	std::optional<DX12Native::FogInputs> CaptureFogInputs(uint32_t frame) const;
	void RequestFogVisibility(size_t stream, const DX12Native::FogInputs& inputs);
	DX12Native::RuntimeGeometryCapture geometryCapture;
	DX12Native::AccelerationWorker acceleration;
	std::array<DX12Native::ShadowMaskTrace, 2> shadows;
	std::shared_ptr<DX12Native::NativeCharacterCasters> characterCasters;
	SharedFence nativeVisibilityConsumed;
	std::shared_ptr<const DX12Native::ShadowMaskFrame> boundCurrent;
	std::array<uint32_t, 2> requestedShadowFrame{ UINT32_MAX, UINT32_MAX };
	uint32_t latchedShadowFrame = UINT32_MAX;
	std::array<uint32_t, 2> missedShadowFrame{ UINT32_MAX, UINT32_MAX };
	std::array<std::atomic<uint64_t>, 2> submittedShadowFrames{}, boundShadowFrames{};
	std::array<std::shared_ptr<const DX12Native::ShadowMaskFrame>, 2> latchedShadows;
	std::array<bool, 2> waitedShadowViews{}, attemptedShadowConsumers{};
	std::array<std::atomic<uint64_t>, 2> missedShadowSubmissions{};
	std::atomic<uint32_t> shadowTraceStride{ 1u };
	std::atomic<bool> spatialShadowReconstruction{ false };
	std::atomic<bool> dynamicShadowBudget{ true };
	std::atomic<uint32_t> minimumShadowDensity{ 4u };
	std::atomic<float> shadowBudgetUtilization{ 0.7f };
	void ClearShadowLatch();
	void RetireNativeVisibility();
	std::atomic<bool> forcePortalStrict{ false };
	std::atomic<uint32_t> particleLightMode{ 0u };  // 0 original, 1 point, 2 spot
	// One immutable, ordered light selection shared by SCM and the RayQuery dispatch.
	std::atomic<uint32_t> shadowLightScope{ 0 };
	std::atomic<uint32_t> nativeReadyFrame{ UINT32_MAX };
	std::atomic<bool> debugRTLights{ false };
	bool WantsLightPreview() const;
	std::atomic<uint32_t> runtimeUnificationRadius{ DX12Native::kDefaultRuntimeUnificationRadius };
	std::atomic<uint32_t> preparedExclusionRadius{ DX12Native::kDefaultPreparedExclusionRadius };
	std::atomic<uint32_t> lightObservationFrames{ DX12Native::kDefaultLightObservationFrames };
	std::atomic<bool> coverageAudit{ false };
	mutable std::atomic<uint64_t> coveredCasterChecks{ 0 }, missingCasterChecks{ 0 };
};
