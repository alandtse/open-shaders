#pragma once

#include "../OverlayFeature.h"
#include "AdaptiveWorkloadBudget.h"
#include "DX12ControlMode.h"
#include "IlluminationSettings.h"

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

/** @brief Controls session-wide native DX12 opt-in and feature replacements. */
struct DX12Control final : OverlayFeature
{
	/** @brief Creates the DX12 controller. */
	DX12Control();
	/** @brief Destroys the DX12 controller. */
	~DX12Control();
	/** @brief Returns the scene resources interface. */
	DX12Resources& Resources();
	/** @brief Returns the native scene interface. */
	DX12NativeScene& Scene();
	/** @brief Persisted adaptive workload budget settings. */
	struct Settings
	{
		DX12::AdaptiveBudgetSettings Budget;
	};

	/** @brief Returns the feature's full display name. */
	std::string GetName() override { return "DX12"; }
	/** @brief Returns the feature's short name. */
	std::string GetShortName() override { return "DX12"; }
	/** @brief Returns the feature's display category. */
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	/** @brief Reports that preset boot preferences are not supported. */
	bool AllowsPresetBootPreference() const override { return false; }
	/** @brief Reports that the feature draws a custom boot UI. */
	bool HasCustomBootUI() const override { return true; }
	void SaveBootPreferences(json& general) const override;
	void LoadBootPreferences(const json& general) override;
	/** @brief Reports whether any setting change needs a restart. */
	bool HasAnyPendingRestart() const override;
	/** @brief Returns the features this controller replaces while active. */
	std::span<const FeatureReplacement> GetFeatureReplacements(ReplacementState state = ReplacementState::Effective) const override;
	/** @brief Reports whether replacement features are active. */
	bool HasActiveFeatureReplacements() const override { return UsesNativeLLF(); }
	/** @brief Reports whether replacement features were requested at boot. */
	bool HasRequestedFeatureReplacements() const override;
	/** @brief Reports that native DX12 is unsupported in VR. */
	bool SupportsVR() override { return false; }
	/** @brief Returns the shader define name for the replaced lighting feature. */
	std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	/** @brief Returns the selectable shader define options. */
	std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
	/** @brief Keeps native defines out of shared vertex permutations. */
	std::vector<std::string_view> GetPixelOnlyShaderDefines() override;
	/** @brief Explains which settings of another feature have no effect while interiors are traced. */
	const char* GetPartialReplacementNote(std::string_view feature) const override;
	/** @copydoc Feature::OnSkyAmbientColors */
	void OnSkyAmbientColors(std::span<RE::NiColor> a_colors) override;
	/** @brief Keeps native pixel permutations in separate cache entries. */
	std::string_view GetPixelShaderCacheSuffix(RE::BSShader::Type type) override;
	/** @brief Reports whether a shader type uses the replaced feature define. */
	bool HasShaderDefine(RE::BSShader::Type type) override
	{
		using enum RE::BSShader::Type;
		return type == Lighting || type == Grass || type == Particle || type == Effect || type == Water;
	}
	/** @brief Reports whether native work may be submitted this frame. */
	bool IsActive() const { return loaded && session.load(std::memory_order_acquire) == SessionState::Active; }
	/** @brief Reports whether native LLF owns light production for this session. */
	bool UsesNativeLLF() const { return session.load(std::memory_order_acquire) != SessionState::Inactive; }
	/** @brief Renderer requested at the next boot. Disabled DX12 retains the last choice. */
	DX12Native::RendererMode GetPreferredMode() const { return modeSettings.mode; }
	void SetPreferredMode(DX12Native::RendererMode mode) { modeSettings.mode = mode; }
	DX12Native::RendererMode GetSelectedMode() const;
	/** @brief Session mode latched before any replacement features load. */
	DX12Native::RendererMode GetActiveMode() const;
	bool ExecutesRaytracedIllumination() const { return IsActive() && GetActiveMode() == DX12Native::RendererMode::RaytracedIllumination; }
	DX12::IlluminationSettings GetIlluminationSettings() const { return illumination.load(std::memory_order_relaxed); }
	/** @brief Whether interiors should trace direct light now. Outdoor cells still use shadow maps. */
	bool WantsDirectLighting() const;
	/** @brief Whether traced visibility stands in for every shadow map this frame. */
	bool ReplacesShadowMaps() const;
	/** @brief Share of the game's ambient and unshadowed directional light that remains while traced light replaces it. */
	float AuthoredFill() const;
	/** @brief Draws the feature settings. */
	void DrawSettings() override;
	/** @brief Draws the custom boot UI when the feature is unloaded. */
	void DrawUnloadedUI() override;
	/** @brief Loads feature settings and initializes services. */
	void LoadSettings(json& input) override;
	/** @brief Saves feature settings. */
	void SaveSettings(json& output) override;
	/** @brief Restores default settings. */
	void RestoreDefaultSettings() override;
	/** @brief Stops native DX12 after a runtime failure. */
	void OnRuntimeDisabled() override;
	/** @brief Stops the native task scheduler when the game closes. */
	void OnGameWindowClose() override;
	/** @brief Registers developer actions and status queries. */
	void RegisterUxActions() override;
	/** @brief Installs engine hooks after loading. */
	void PostPostLoad() override;
	/** @brief Initializes data after the game loads. */
	void DataLoaded() override;
	/** @brief Rebuild native pipelines on a full shader clear and reuse them across cells. */
	void ClearShaderCache() override;
	/** @brief Refresh standalone world shaders without rebuilding the native pipeline. */
	void ClearShaderCacheScoped() override;
	/** @brief Queue watched native bytecode updates for the render thread. */
	void OnShaderSourceChanged(const std::filesystem::path& path) override;
	/** @brief Sets up shared resources and feature lighting. */
	void SetupResources() override;
	/** @brief Publish shoreline placements and collect world-space flame emitters. */
	void OnWorldRenderBegin() override;
	/** @brief Composite the visible flame volumes against world depth. */
	void PostWorld() override;
	/** @brief Select replacements for the current illumination draw. */
	void UpdateIlluminationMaterial(const RE::BSRenderPass* pass);
	/** @brief Bind water tessellation after shader cache setup. */
	bool WantsDrawHook() const override { return ExecutesRaytracedIllumination(); }
	void OnDraw() override;
	/** @brief Restore engine state following a water geometry draw. */
	void EndWater();
	/** @brief Expose shoreline placements to the reflection receiver pass. */
	ID3D11Buffer* ShorePlacements() const;
	/** @brief Runs the native lighting prepass. */
	void Prepass() override;
	/** @brief Resets native lighting and scene resources. */
	void Reset() override;
	/** @brief Reports whether the pre-shadow-maps hook is needed. */
	bool WantsPreShadowMapsHook() const override { return UsesNativeLLF(); }
	/** @brief Runs resources and native scene preparation before shadow maps. */
	void PreShadowMaps() override;
	/** @brief Reports whether render-pass observation is needed. */
	bool WantsRenderPassHook() const override { return IsActive(); }
	/** @brief Returns the render-pass observer for the current state. */
	std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* pass) override;
	/** @brief Reports whether shadow pass skipping is needed. */
	bool WantsRenderPassSkipHook() const override { return UsesNativeLLF(); }
	/** @brief Reject stale shadow passes before particle collection reads their geometry. */
	bool RequiresEarlyRenderPassValidation() const override { return UsesNativeLLF(); }
	/** @brief Rejects invalid shadow draws and the original spray on replaced shoreline waves. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* pass) override;
	/** @brief Reports whether the opaque raster ready hook is needed. */
	bool WantsOpaqueRasterReadyHook() const override { return IsActive(); }
	/** @brief Dispatches native visibility after opaque rendering. */
	void OnOpaqueRasterReady() override;
	/** @brief Reports whether the pre-shadow-maps complete hook is needed. */
	bool WantsPreShadowMapsCompleteHook() const override { return UsesNativeLLF(); }
	/** @brief Dispatches native visibility after native producers run. */
	void OnPreShadowMapsComplete() override;
	/** @brief Reports whether world camera hooks are needed. */
	bool WantsWorldCameraHooks() const override { return UsesNativeLLF(); }
	/** @brief Records a built world camera entry. */
	void OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter) override;
	/** @brief Publishes the world camera for native scene work. */
	void OnWorldCameraPublished() override;
	/** @brief Reports whether the frame jitter ready hook is needed. */
	bool WantsFrameJitterReadyHook() const override { return UsesNativeLLF(); }
	/** @brief Prepares native frame resources when jitter is ready. */
	void OnFrameJitterReady() override;
	/** @brief Reports whether loading menu events are needed. */
	bool WantsLoadingMenuEvent() const override { return IsActive(); }
	/** @brief Forwards loading menu transitions. */
	void OnLoadingMenuEvent(bool opening) override;
	/** @brief Forwards scene transition resets. */
	void OnSceneTransitionReset(bool opening) override;
	/** @brief Draws the DX12 overlay. */
	void DrawOverlay() override;
	/** @brief Reports whether the DX12 overlay is visible. */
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
	void DrawIlluminationSettings();
	std::atomic<DX12::IlluminationSettings> illumination{ DX12::IlluminationSettings{} };
	DX12Native::RendererModeSettings modeSettings;
	Util::Settings::BootSnapshot<DX12Native::RendererModeSettings> modeBootSnapshot{ DX12Native::kRendererRestartFields };
	Settings settings;
	bool shoreDraw{};
	struct Services;
	std::unique_ptr<Services> services;
};
