#pragma once

#include "../OverlayFeature.h"
#include "AdaptiveWorkloadBudget.h"

#include <atomic>
#include <memory>

struct DX12Resources;
struct DX12NativeScene;
namespace NativeLLF
{
	class LightingFeature;
}
namespace globals::features
{
	/** @brief Returns the feature's live native resources. */
	DX12Resources& dx12Resources();
	/** @brief Returns the feature's live native scene. */
	DX12NativeScene& dx12NativeScene();
}

// Session-wide native DX12 opt-in.
struct DX12Control final : OverlayFeature
{
	DX12Control();
	~DX12Control();
	DX12Resources& Resources();
	DX12NativeScene& Scene();
	struct Settings
	{
		DX12::AdaptiveBudgetSettings Budget;
	};

	std::string GetName() override { return "DX12"; }
	std::string GetShortName() override { return "DX12"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool AllowsPresetBootPreference() const override { return false; }
	bool HasCustomBootUI() const override { return true; }
	bool HasAnyPendingRestart() const override;
	std::span<const FeatureReplacement> GetFeatureReplacements() const override;
	bool HasActiveFeatureReplacements() const override { return UsesNativeLLF(); }
	bool HasRequestedFeatureReplacements() const override;
	bool SupportsVR() override { return false; }
	std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
	/** @brief Restricts the native define to pixel shaders. */
	std::vector<std::string_view> GetPixelOnlyShaderDefines() override;
	/** @brief Keeps native pixel permutations in separate cache entries. */
	std::string_view GetPixelShaderCacheSuffix(RE::BSShader::Type type) override;
	bool HasShaderDefine(RE::BSShader::Type type) override
	{
		using enum RE::BSShader::Type;
		return type == Lighting || type == Grass || type == Particle || type == Effect || type == Water;
	}
	// Whether native work may be submitted this frame.
	bool IsActive() const { return loaded && session.load(std::memory_order_acquire) == SessionState::Active; }
	// Light producer ownership is latched at boot, including after a DX12 device failure.
	bool UsesNativeLLF() const { return session.load(std::memory_order_acquire) != SessionState::Inactive; }
	void DrawSettings() override;
	void DrawUnloadedUI() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;
	/** @brief Stops the native task scheduler when the game closes. */
	void OnGameWindowClose() override;
	void RegisterUxActions() override;
	void PostPostLoad() override;
	void DataLoaded() override;
	void SetupResources() override;
	void Prepass() override;
	void Reset() override;
	bool WantsPreShadowMapsHook() const override { return UsesNativeLLF(); }
	void PreShadowMaps() override;
	bool WantsRenderPassHook() const override { return IsActive(); }
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass) override;
	bool WantsRenderPassSkipHook() const override { return UsesNativeLLF(); }
	/** @brief Skips a shadow-map draw whose geometry or shader property was freed after the pass was queued. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* pass) override;
	bool WantsOpaqueRasterReadyHook() const override { return IsActive(); }
	void OnOpaqueRasterReady() override;
	bool WantsPreShadowMapsCompleteHook() const override { return UsesNativeLLF(); }
	void OnPreShadowMapsComplete() override;
	bool WantsWorldCameraHooks() const override { return UsesNativeLLF(); }
	void OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter) override;
	void OnWorldCameraPublished() override;
	bool WantsFrameJitterReadyHook() const override { return UsesNativeLLF(); }
	void OnFrameJitterReady() override;
	bool WantsLoadingMenuEvent() const override { return IsActive(); }
	void OnLoadingMenuEvent(bool opening) override;
	void OnSceneTransitionReset(bool opening) override;
	void DrawOverlay() override;
	bool IsOverlayVisible() const override;

private:
	enum class SessionState : uint8_t
	{
		Inactive,
		Active,
		Stopped
	};
	std::atomic<SessionState> session{ SessionState::Inactive };
	LUID probedAdapter{};
	NativeLLF::LightingFeature& Lighting();
	void DrawSimpleSettings();
	Settings settings;
	struct Services;
	std::unique_ptr<Services> services;
};
