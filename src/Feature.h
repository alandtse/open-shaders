#pragma once

#include "FeatureCategories.h"
#include "FeatureConstraints.h"
#include "FeatureVersions.h"
#include "I18n/I18n.h"
#include "Utils/RestartSettings.h"

#include <cstring>
#include <filesystem>
#include <map>
#include <span>
#include <string_view>
#include <vector>
#ifdef TRACY_ENABLE
#	include <Tracy/Tracy.hpp>
#	include <Tracy/TracyD3D11.hpp>
#endif

struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;
struct ID3D11UnorderedAccessView;
struct ImVec4;
class PresetProvider;

namespace globals
{
	struct FrameBuffer;
	struct FrameBufferVR;
}

struct Feature
{
	/** @brief A setting the Go To palette lists for a feature, for controls the settings catalog cannot see. */
	struct SettingSearchEntry
	{
		std::string id;                       ///< Stable per feature; keys the recent picks
		std::string label;                    ///< Shown as the result title
		std::string description;              ///< Extra searchable text
		std::function<void()> focusCallback;  ///< Runs when the palette queues the feature page, before it draws; set state for the next draw rather than assume the page is open
	};
	/** @brief Override to list settings the Go To palette should find; none by default. */
	virtual std::vector<SettingSearchEntry> GetSettingsSearchEntries() { return {}; }

	// Restart-required settings introspection. Default: none.
	// Features with restart-gated fields override these to expose them to UI
	// helpers and MCP/RemoteControl without per-feature glue.
	virtual std::span<const Util::Settings::RestartFieldInfo> GetRestartRequiredFields() const { return {}; }
	/**
 * Retrieves the boot configuration value for a given JSON key.
 * @param jsonKey The JSON key identifying which boot value to retrieve.
 * @returns A pointer to the boot configuration value, or nullptr if not defined.
 */
	virtual const void* GetBootValue(std::string_view /*jsonKey*/) const { return nullptr; }
	/**
 * Retrieves the raw settings data blob.
 * @return Pointer to the settings blob data, or nullptr if unavailable.
 */
	virtual const void* GetSettingsBlob() const { return nullptr; }
	virtual size_t GetSettingsBlobSize() const { return 0; }

	// True if any restart-gated setting's live value differs from the
	// boot-latched value. Drives the green "RestartNeeded" tint in the
	// feature list and the `pending` flag in MCP's `list` response.
	// Virtual so a feature with a non-settings restart trigger (e.g.
	// Upscaling's live HMD-size drift) can OR in its own condition.
	virtual bool HasAnyPendingRestart() const
	{
		const auto fields = GetRestartRequiredFields();
		if (fields.empty())
			return false;
		const auto* live = reinterpret_cast<const unsigned char*>(GetSettingsBlob());
		const size_t liveSize = GetSettingsBlobSize();
		if (!live || liveSize == 0)
			return false;
		for (const auto& field : fields) {
			if (!field.jsonKey || field.size == 0)
				continue;
			if (field.offset + field.size > liveSize)
				continue;
			const void* boot = GetBootValue(field.jsonKey);
			if (boot && std::memcmp(boot, live + field.offset, field.size) != 0)
				return true;
		}
		return false;
	}
	// Nexus Mods base URL for Skyrim Special Edition
	static constexpr std::string_view NEXUS_BASE_URL = "https://www.nexusmods.com/skyrimspecialedition/mods/";
	bool loaded = false;
	// Whether the feature .ini is present on disk. Unlike `loaded` this stays true for
	// features disabled at boot, so they remain reachable in the UI.
	bool installed = false;
	std::string version;
	std::string failedLoadedMessage;
	/// Why a conflicting mod keeps this feature off, empty when none does; see DisableForConflict().
	std::string conflictMessage;

	virtual std::string GetName() = 0;
	virtual std::string GetShortName() = 0;
	virtual std::string GetDisplayName() { return GetName(); }
	/** @brief Returns the localized feature category for presentation. */
	std::string GetDisplayCategory() const;

	/** @brief Names a renamed feature was saved under before, so a user's settings and boot toggle carry over. */
	struct LegacyNames
	{
		std::string name;       ///< Former GetName(): the key of its settings in the user config
		std::string shortName;  ///< Former GetShortName(): the key of its Disable at Boot toggle
	};
	/** @brief The feature's names before a rename; empty when it was never renamed. */
	virtual LegacyNames GetLegacyNames() const { return {}; }
	virtual std::string GetFeatureModLink() { return ""; }
	virtual std::string_view GetShaderDefineName() { return ""; }

	/** @brief Gets additional shader define key-value pairs for this feature. */
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() { return {}; }
	/** @brief Declares defines restricted to pixel shaders by default, independent of load state. */
	virtual std::vector<std::string_view> GetPixelOnlyShaderDefines() { return {}; }
	/** @brief Returns the cache suffix for a variant declared by GetPixelOnlyShaderDefines, or empty. */
	virtual std::string_view GetPixelShaderCacheSuffix(RE::BSShader::Type) { return {}; }
	/** @brief A pixel define retained for a specific vertex permutation and its separate disk entry. */
	struct VertexShaderVariant
	{
		std::string_view define;
		std::string_view cacheSuffix;
	};
	/** @brief Selects a vertex permutation that also consumes one of the feature's pixel defines. */
	virtual VertexShaderVariant GetVertexShaderVariant(RE::BSShader::Type, uint32_t) const { return {}; }

	/**
	 * @brief Descriptor bit that selects this feature's compiled Lighting variant, or 0 when it has none.
	 *
	 * The bit is masked out of the descriptor before the engine builds its define set, so it must not
	 * collide with an engine, upstream or technique bit (see src/LightingBudget.h).
	 */
	virtual uint32_t GetLightingVariantFlag() const { return 0; }

	/** @brief Preprocessor define compiled into the Lighting variant selected by GetLightingVariantFlag(). */
	virtual std::string_view GetLightingVariantDefine() const { return {}; }

protected:
	/** @brief Builds a full Nexus Mods URL from a numeric mod ID. */
	static std::string MakeNexusModURL(std::string_view modId) noexcept
	{
		std::string url;
		url.reserve(NEXUS_BASE_URL.size() + modId.size());
		url.append(NEXUS_BASE_URL);
		url.append(modId);
		return url;
	}

public:
	virtual bool HasShaderDefine(RE::BSShader::Type) { return false; }
	/**
	 * Whether the feature supports VR.
	 *
	 * \return true if VR supported; else false
	 */
	virtual bool SupportsVR() { return false; }

	/**
	 * @brief Whether the feature is a CORE feature.
	 *
	 * Core features appear under "Core Features" in the UI. If a "CORE" file
	 * is present in the feature folder root, the feature is bundled into the
	 * main CS zip and automatically considered core.
	 */
	virtual bool IsCore() const
	{
		return FeatureVersions::FEATURE_CORE_NAMES.contains(const_cast<Feature*>(this)->GetShortName());
	}

	/**
	 * @brief Gets the category for UI grouping (e.g., "Terrain", "Lighting", "Characters").
	 *
	 * Core features are distributed to their respective categories.
	 */
	virtual std::string_view GetCategory() const { return FeatureCategories::kOther; }

	/**
	 * Release maturity stage, declared via the feature .ini (Alpha/Beta flags) and
	 * baked into FeatureVersions.h at build time. Alpha takes precedence over Beta.
	 */
	enum class ReleaseStage
	{
		Release,
		Beta,
		Alpha
	};

	virtual ReleaseStage GetReleaseStage() const
	{
		const auto name = const_cast<Feature*>(this)->GetShortName();
		if (FeatureVersions::FEATURE_ALPHA_NAMES.contains(name))
			return ReleaseStage::Alpha;
		if (FeatureVersions::FEATURE_BETA_NAMES.contains(name))
			return ReleaseStage::Beta;
		return ReleaseStage::Release;
	}

	bool IsAlpha() const { return GetReleaseStage() == ReleaseStage::Alpha; }
	bool IsBeta() const { return GetReleaseStage() == ReleaseStage::Beta; }

	/**
	 * Whether the feature has yet to ship, declared via `Unreleased = True` in the
	 * feature .ini and baked into FeatureVersions.h at build time. Orthogonal to
	 * ReleaseStage: it gates UI visibility only, and carries no marker of its own.
	 */
	bool IsUnreleased() const { return FeatureVersions::FEATURE_UNRELEASED_NAMES.contains(const_cast<Feature*>(this)->GetShortName()); }

	/**
	 * Whether an unreleased feature must stay out of the UI entirely. Unreleased
	 * features only surface once their .ini is installed, so a shipped build never
	 * advertises work in progress; once installed they render like any other feature.
	 */
	bool IsHiddenUnreleased() const { return !installed && IsUnreleased(); }

	/**
	 * Localized stage marker shown after the feature name ("[ALPHA]", "[BETA]"),
	 * empty for release features. Takes the stage so callers that already resolved
	 * it (see GetReleaseStage) avoid a redundant lookup.
	 */
	static std::string GetReleaseStageTag(ReleaseStage stage);
	/** @brief Returns the active theme's color for a pre-release stage. */
	static ImVec4 GetReleaseStageColor(ReleaseStage stage);

	/**
	 * Whether the feature is disabled at boot by default (before any user override).
	 * Alpha and Beta features without EnableAtBoot start disabled on first install; users can still enable
	 * them via the "Disable at Boot" menu.
	 */
	virtual bool IsDisabledByDefault() const { return FeatureVersions::FEATURE_DEFAULT_DISABLED_NAMES.contains(const_cast<Feature*>(this)->GetShortName()); }
	virtual bool IsAlwaysEnabled() const { return false; }
	/** @brief Whether preset packs may supply this feature's boot preference. */
	virtual bool AllowsPresetBootPreference() const { return true; }
	/** @brief The feature presents its own restart-gated boot control. */
	virtual bool HasCustomBootUI() const { return false; }
	/** @brief Keep boot preferences accessible even when the feature itself is disabled. */
	virtual void SaveBootPreferences(json&) const {}
	virtual void LoadBootPreferences(const json&) {}
	virtual bool UsesMainSettings() const { return true; }
	/** @brief Whether personal settings are persisted independently of portable settings eligibility. */
	virtual bool HasPersonalSettings() const { return UsesMainSettings(); }
	/** @brief Returns this feature's optional preset payload integration. */
	virtual PresetProvider* GetPresetProvider() { return nullptr; }
	virtual bool HasRestoreDefaults() const { return true; }

	/**
	 * Whether the feature will show up in the GUI menu
	 */
	virtual bool IsInMenu() const { return true; }
	/** @brief Returns a localized runtime availability reason, or null when available. */
	virtual const char* GetUnavailableMessage() const { return nullptr; }
	struct FeatureReplacement
	{
		std::string_view shortName;
		const char* (*settingsLockReason)();
	};
	enum class ReplacementState
	{
		Effective,
		Requested
	};
	/** @brief Boot-time ownership declarations. Register providers before their targets in load order. */
	virtual std::span<const FeatureReplacement> GetFeatureReplacements(ReplacementState = ReplacementState::Effective) const { return {}; }
	/** @brief Ownership for this session, including a latched runtime failure. */
	virtual bool HasActiveFeatureReplacements() const { return false; }
	/** @brief Expected ownership after restart, independent of current initialization. */
	virtual bool HasRequestedFeatureReplacements() const { return false; }
	const FeatureReplacement* FindDeclaredReplacement(std::string_view featureShortName, ReplacementState state = ReplacementState::Effective) const;
	static bool IsFeatureReplaced(std::string_view featureShortName, ReplacementState state);
	/** @brief Explains which part of another loaded feature this one currently does instead, or returns nullptr. */
	virtual const char* GetPartialReplacementNote([[maybe_unused]] std::string_view featureShortName) const { return nullptr; }
	/** @brief Finds the first partial replacement note for a loaded feature. */
	static const char* FindPartialReplacementNote(std::string_view featureShortName);
	/** @brief Returns a localized reason while this feature owns another feature's settings. */
	virtual const char* GetSettingsLockReason(std::string_view featureShortName) const;
	/** @brief A loaded feature's hold on another feature's settings; empty when nothing owns them. */
	struct SettingsLock
	{
		Feature* owner = nullptr;
		const char* reason = nullptr;
		explicit operator bool() const { return reason != nullptr; }
	};
	/** @brief Finds the active provider that owns the target feature's settings, with its reason. */
	static SettingsLock FindSettingsLock(std::string_view featureShortName);
	/** @brief The reason from FindSettingsLock, or null. */
	static const char* FindSettingsLockReason(std::string_view featureShortName) { return FindSettingsLock(featureShortName).reason; }

	/**
	 * @brief Whether the feature gets its own entry in the menu's feature list.
	 *
	 * False for a feature drawn inside a built-in page instead (the Performance Overlay lives on the
	 * Profiling page). Such a feature stays in the menu everywhere else: scene settings, presets, search tools.
	 */
	virtual bool IsInFeatureList() const { return IsInMenu(); }

	/**
	 * Whether to print the INI version missing message when this feature is unloaded
	 */
	virtual bool DrawFailLoadMessage() const { return true; }

	/**
	 * @brief Gets the feature summary and key features for hover tooltip and unloaded UI.
	 * @return Pair of {description, key feature bullet points}.
	 */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() { return {}; }

	/** @brief Applies feature-owned render-target configuration before engine allocation. */
	virtual void PreCreateRenderTargets() {}

	/** @brief Allocates GPU resources (textures, buffers) needed by this feature. */
	virtual void SetupResources() {}
	/** @brief Finalizes resources after all features and the shared renderer are initialized. */
	virtual void PostSetupResources() {}

	/**
	 * @brief Adjusts the engine's newly created render targets in place.
	 *
	 * Runs before any feature's SetupResources, so a feature that replaces an engine target's
	 * views here never leaves another feature holding a released view.
	 */
	virtual void OnRenderTargetsCreated() {}

	/** @brief Releases and recreates transient state (e.g. on resolution change). */
	virtual void Reset() {}

	/** @brief Releases runtime overrides on the render thread before loaded changes from true to false; default no-op. */
	virtual void OnRuntimeDisabled() {}

	/**
	 * @brief Render-thread scene-transition reset (driven by LoadingMenu open/close).
	 *
	 * Dispatched by State::DispatchSceneTransitions() on the render thread, so a feature can clear caches
	 * its menu or Prepass iterates without racing the main-thread LoadingMenu event. Prefer this
	 * over a direct MenuOpenCloseEvent sink whenever the reset touches render-thread-iterated state.
	 * @param opening true when the LoadingMenu is opening (old cell teardown), false when closing.
	 */
	virtual void OnSceneTransitionReset(bool /*opening*/) {}
	// Main-thread loading notification; publish immutable data only.
	virtual void OnLoadingMenuEvent(bool /*opening*/) {}
	virtual bool WantsLoadingMenuEvent() const { return false; }
	virtual void DrawSettings() {}

	/**
	 * @brief Renders this feature's VR performance-relevant controls into the central
	 * Performance panel. Default empty: features without VR perf knobs contribute
	 * nothing (fail-safe: no registry to keep in sync). Overrides should render the
	 * SAME controls (bound to the same settings) they show in their own panel, so the
	 * hub and the feature panel are two views of one state. The hub draws the section
	 * header (with a jump link to the feature's panel); overrides render controls only.
	 */
	virtual void DrawPerformanceSettings() {}

	/** @brief Feature-specific preset controls (e.g. LightLimitFix's own
	 *  Quality/Balanced/Performance shadow-impact-cull buttons) drawn directly
	 *  under the hub's section header, outside the collapsed Advanced tree.
	 *  Default empty: most features rely solely on the hub's global 3-profile
	 *  buttons and have nothing to add here. Raw sliders/knobs belong in
	 *  DrawPerformanceSettings instead, where they're collapsed by default. */
	virtual void DrawPerformancePresets() {}

	/** @brief True when DrawPerformanceSettings() draws ONLY VR-specific controls;
	 *         the hub then skips this feature's whole section outside VR. Default
	 *         false -- mixed-content features should self-gate the VR-only parts
	 *         internally instead (see Upscaling::DrawFoveationControls). */
	virtual bool PerformanceSectionRequiresVR() const { return false; }

	/** @brief Section label the Performance hub draws (as a jump link to this
	 *         feature's panel) above this feature's controls. Override alongside
	 *         DrawPerformanceSettings; empty (default) draws no header. */
	virtual std::string GetPerformanceSectionLabel() { return ""; }

	/** @brief Sort key for the Performance hub (lower draws first); default puts
	 *         unranked features last so the order reflects perf impact, not registration. */
	virtual int GetPerformanceOrder() const { return 1000; }

	/** @brief Named VR performance profiles broadcast from the Performance hub. */
	enum class PerfProfile
	{
		Performance,  ///< Maximum framerate: lowest render res, all perf features on.
		Balanced,     ///< Middle ground.
		Quality       ///< Maximum fidelity: higher render res, perf shortcuts off.
	};

	/** @brief Shared profile convention: every VR reprojection feature enables reproject
	 *         except on Quality (max fidelity). One source so apply/match can't drift. */
	static constexpr bool ProfileEnablesReproject(PerfProfile profile) { return profile != PerfProfile::Quality; }

	/**
	 * @brief Applies a VR performance profile to this feature's settings. Default empty:
	 * each feature maps the profile to its own settings (decoupled: the hub broadcasts
	 * one profile to every feature, none needs to know about the others). Restart-gated
	 * fields changed here surface their pending-restart banners as usual.
	 *
	 * Implement alongside MatchesPerformanceProfile by deriving both from the same pure
	 * profile -> value(s) function (see ProfileEnablesReproject above for a single-value
	 * example, LightLimitFix::GetImpactCullPreset for a multi-value one) so the two can't
	 * drift apart -- never hardcode the mapping separately in each override.
	 */
	virtual void ApplyPerformanceProfile(PerfProfile /*profile*/) {}

	/** @brief True when this feature's settings already equal what ApplyPerformanceProfile
	 *         would set for @p profile. The hub uses it to show the active profile (or Custom).
	 *         Default true so features without perf profiles don't veto the match. */
	virtual bool MatchesPerformanceProfile(PerfProfile /*profile*/) const { return true; }

	/** @brief One-line preview of what ApplyPerformanceProfile(profile) would change, shown
	 *         in the per-section profile button's tooltip. Default empty falls back to the
	 *         hub's generic "Apply this section's X-tier settings only." text. Override when
	 *         a profile drives more than one interacting lever, so a click isn't a silent
	 *         multi-setting mutation the user can't see coming. */
	virtual std::string GetProfilePreviewText(PerfProfile /*profile*/) const { return ""; }

	/** @brief Broadcasts a profile to every loaded feature. The hub button and the devbench
	 *         handler share this so the loaded-guard rule lives in exactly one place. */
	static void ApplyPerformanceProfileToAll(PerfProfile profile);

	/** @brief Opt-in: whether the feature page shows a Debug section (see Util::DebugSection). */
	virtual bool HasDebugSection() const { return false; }

	/** @brief Draws the Debug section body; only called when HasDebugSection() is true. Use Util::DebugSection. */
	virtual void DrawDebugSection() {}

	/** @brief Draws the UI shown when this feature failed to load. */
	virtual void DrawUnloadedUI();

	/** @brief Per-frame work executed before the reflections pass. */
	virtual void ReflectionsPrepass() {};

	/** @brief Per-frame work executed before the main rendering pass. */
	virtual void Prepass() {}

	/** @brief Per-frame work after every feature's Prepass, so it sees the depth they wrote. */
	virtual void PostPrepass() {}

	/** @brief Per-frame work after shadow rendering and before Prepass. */
	virtual void EarlyPrepass() {}

	/** @brief Runs immediately before the engine polls physical input devices. */
	virtual void OnBeforeInputPoll() {}

	/** @brief Called after world-rendering state is set, before the engine renders the scene. */
	virtual void OnWorldRenderBegin() {}

	/** @brief Called after the world scene is complete, including first-person rendering on SE/AE. */
	virtual void OnWorldRenderEnd(RE::RENDER_TARGET /*a_renderTarget*/) {}

	/** @brief Called before a post-processing implementation consumes the scene target. */
	virtual void OnBeforePostProcessing(RE::RENDER_TARGET /*a_renderTarget*/) {}

	/** @brief Called in the main world pass just before the engine renders blended decals, after terrain blending's deferred passes. */
	virtual void OnBeforeBlendedDecals() {}

	/** @brief Context passed to features that apply dynamic surface height offsets over captured orthographic height fields. */
	struct HeightFieldOverlayContext
	{
		ID3D11DeviceContext* context = nullptr;
		ID3D11ShaderResourceView* baseHeightSRV = nullptr;
		ID3D11ShaderResourceView* terrainHeightSRV = nullptr;
		ID3D11UnorderedAccessView* heightUAV = nullptr;
		uint32_t dimension = 0;
		float centerX = 0.0f;
		float centerY = 0.0f;
		float halfExtent = 0.0f;
		float texelSize = 0.0f;
		float missingHeight = -100000.0f;
	};
	/** @brief True when this feature applies a dynamic height offset over captured orthographic height fields. */
	virtual bool HasHeightFieldOverlay() const noexcept { return false; }
	/** @brief Applies dynamic height displacement (such as snow drifts) over a captured orthographic height field. */
	virtual void ApplyHeightFieldOverlay(const HeightFieldOverlayContext&) {}

	/** @brief Replacement scene in engine color encoding, with borrowed resources valid during the post-processing pass. */
	struct PostProcessingInput
	{
		uint32_t width = 0;
		uint32_t height = 0;
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
	};

	/** @brief Publishes the size until resource recreation; zero dimensions opt out and resources are null outside the active pass. */
	virtual PostProcessingInput GetPostProcessingInput() const { return {}; }

	/** @brief Borrowed scene SRV produced for the current tonemap pass, or null when inactive. */
	virtual ID3D11ShaderResourceView* GetPostProcessingOutput() const { return nullptr; }

	/**
	 * @brief Global exposure a feature applies to pre-tonemap scene-linear color this frame.
	 * @note Members are only meaningful once a feature fills them; consumers use exposure 1 otherwise.
	 */
	struct SceneExposure
	{
		ID3D11ShaderResourceView* adaptedLuminance = nullptr;  ///< StructuredBuffer<float>, element 0
		float2 luminanceRange{ 1.0f, 1.0f };                   ///< clamp applied to adaptedLuminance
		float compensationScale = 1.0f;                        ///< linear, exp2(compensation EV)

		static constexpr float kMiddleGrey = 0.18f;

		/** @brief CPU twin of SceneExposure::Evaluate in SceneExposure.hlsli; keep numerically identical. */
		static float Evaluate(float a_adapted, float2 a_range, float a_scale)
		{
			return kMiddleGrey * a_scale / std::min(std::max(a_adapted, a_range.x), a_range.y);
		}
	};

	/**
	 * @brief Fills @p a_out when this feature applies a scene exposure this frame.
	 *        Excludes color grading, which applies after composite.
	 * @param a_out Receives the scene exposure; untouched when false is returned.
	 * @return true when this feature applies a scene exposure this frame.
	 */
	virtual bool GetSceneExposure(SceneExposure& /*a_out*/) const { return false; }

	/**
	 * @brief First loaded feature's scene exposure; false means consumers use exposure 1.
	 * @param a_out Receives the scene exposure; untouched when false is returned.
	 * @return true when a loaded feature applies a scene exposure.
	 */
	static bool FindSceneExposure(SceneExposure& a_out);

	/** @brief Called after reflection prepasses; returned cleanup runs after cubemap rendering. */
	virtual std::function<void()> OnReflectionsRenderBegin() { return nullptr; }

	/** @brief Called after engine weather colors and weather extensions have finished updating. */
	virtual void OnWeatherColorsUpdated(RE::Sky* /*a_sky*/) {}

	/** @brief Called after the sky's weather colors update and before Effects11 grades them; for features that rewrite colors the grading reads. */
	virtual void OnBeforeWeatherColorGrading(RE::Sky* /*a_sky*/) {}

	/** @brief Adjusts the six directional ambient colors of the current sky or interior before the engine publishes them. */
	virtual void OnSkyAmbientColors(std::span<RE::NiColor> /*a_colors*/) {}

	/** @brief Opts into point-light color processing before opacity and brightness scaling. */
	virtual bool WantsPointLightColorOverride() const { return false; }
	/** @brief Adjusts an unscaled point-light color on the render thread. */
	virtual void OverridePointLightColor(float3& /*a_color*/) {}
	/** @brief Applies loaded color overrides using the cached opt-in feature list. */
	static void ApplyPointLightColorOverrides(float3& a_color);

	/**
	 * @brief Opt-in flag checked once, when the render-pass hook's feature list is built: return
	 * true to have OnRenderPassBegin() visited for qualifying render passes. Default false keeps
	 * the common case (a feature with no render-pass-scoped state) off that hot path entirely.
	 */
	virtual bool WantsRenderPassHook() const { return false; }

	/**
	 * @brief Opt-in flag checked once, when the draw hook's feature list is built: return true to
	 * have OnDraw() visited for every draw the shader cache sets up.
	 */
	virtual bool WantsDrawHook() const { return false; }

	/**
	 * @brief Called on the render thread for every draw the shader cache sets up, for every loaded
	 * feature that opted in via WantsDrawHook(). Runs thousands of times a frame.
	 * @note Never called for compute dispatches.
	 */
	virtual void OnDraw() {}

	/**
	 * @brief Opt-in flag checked once, when the hook's feature list is built: return true to have
	 * PreShadowMaps() called once per frame, before the engine renders its shadow maps.
	 */
	virtual bool WantsPreShadowMapsHook() const { return false; }

	/** @brief Prepare shadow rendering while custom shaders are enabled. */
	virtual void PreShadowMaps() {}

	/** @brief Boot-time opt-in to OnDepthPrepassReady(); subscriber lists stay fixed for this boot. */
	virtual bool WantsDepthPrepassReadyHook() const { return false; }
	/** @brief Called once per frame after the main depth prepass, before forward light evaluation. */
	virtual void OnDepthPrepassReady() {}
	/** @brief Boot-time opt-in to OnOpaqueRasterReady(). */
	virtual bool WantsOpaqueRasterReadyHook() const { return false; }
	/** @brief Called once opaque raster rendering is complete. */
	virtual void OnOpaqueRasterReady() {}
	/** @brief Boot-time opt-in to OnPreShadowMapsComplete(). */
	virtual bool WantsPreShadowMapsCompleteHook() const { return false; }
	/** @brief Called once per frame after every PreShadowMaps() hook has run. */
	virtual void OnPreShadowMapsComplete() {}
	/** @brief Boot-time opt-in to the world camera build and publication events. */
	virtual bool WantsWorldCameraHooks() const { return false; }
	/** @brief Called when the world camera's state entry is built. */
	virtual void OnWorldCameraBuilt([[maybe_unused]] RE::BSGraphics::CameraStateData& a_entry, [[maybe_unused]] bool a_jitter) {}
	/** @brief Called when the world camera's projection is published. */
	virtual void OnWorldCameraPublished() {}
	/** @brief Boot-time opt-in to OnFrameJitterReady(). */
	virtual bool WantsFrameJitterReadyHook() const { return false; }
	/** @brief Called once the frame's upscaler jitter is configured. */
	virtual void OnFrameJitterReady() {}

	/** @brief Opts into finalizing native shadow maps before any lighting pass samples or copies them. */
	virtual bool WantsPostShadowMapsHook() const { return false; }

	/** @brief Finish shadow rendering while custom shaders are enabled, before lighting samples the maps. */
	virtual void PostShadowMaps() {}

	/**
	 * @brief True while the feature reads the Masks2 material-category lane, so forward eye draws write it.
	 * Default false keeps the extra render-target bind off the eye draws for everyone else.
	 */
	virtual bool WantsForwardMaterialCategory() const { return false; }

	/**
	 * @brief Called once per qualifying BSRenderPass, before the engine draws it, for every
	 * loaded feature that opted in via WantsRenderPassHook(). Lets a feature apply render-pass
	 * -scoped state (e.g. permutation data) without editing the shared render-pass hooks
	 * directly -- filter to the passes you care about inside this override.
	 * @param a_pass The render pass about to be drawn.
	 * @return An optional cleanup invoked after the pass draws, in reverse registration order
	 *         (e.g. to restore state this call temporarily overrode). Return nullptr if nothing
	 *         needs to run afterward.
	 */
	virtual std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* /*a_pass*/) { return nullptr; }

	/**
	 * @brief Opt-in flag checked once, when the skip hook's feature list is built: return true to
	 * have ShouldSkipRenderPass() consulted before every batched render pass draws. Default false
	 * keeps the per-pass hot path free of the call for features that never drop passes.
	 * @note AE alpha groups require the optional persistent pass list hook.
	 */
	virtual bool WantsRenderPassSkipHook() const { return false; }
	/** @brief Run pass filters before particle observation when geometry may be stale. */
	virtual bool RequiresEarlyRenderPassValidation() const { return false; }

	/**
	 * @brief Called before the engine draws each BSRenderPass, for every loaded feature that opted
	 * in via WantsRenderPassSkipHook(). Runs on the render thread for every pass, so keep it cheap.
	 * @param a_pass The render pass about to be drawn.
	 * @return True to drop this pass instead of drawing it.
	 */
	virtual bool ShouldSkipRenderPass(const RE::BSRenderPass* /*a_pass*/) { return false; }

	/** @brief Called at the start of the deferred passes, after the G-buffer is filled and before it is composited. */
	virtual void BeforeDeferredComposite() {}

	/** @brief Called after the deferred composite produces forward scene color. */
	virtual void PostComposite() {}

	/** @brief Called after world geometry and water, before first-person rendering. */
	virtual void PostWorld() {}

	/**
	 * @brief Called during disk-cache shader loading to generate additional shader permutations.
	 *
	 * Invoked once per BSShader load when the shader cache is in disk-cache mode.
	 * Features can override this to inject custom permutation descriptors into the
	 * shader cache so that feature-specific technique variants are compiled and stored.
	 * This is a cold path (disk I/O, not per-frame); performance is not critical here.
	 *
	 * @param shader The BSShader being loaded.
	 */
	virtual void GenerateShaderPermutations(RE::BSShader*) {}

	/** @brief Called during SKSE Load -- earliest hook point, only for critical hooks like D3D. */
	virtual void Load() {}

	/** @brief Called after all game data files have been loaded. */
	virtual void DataLoaded() {}

	/** @brief Invalidates session state before loading a save or on starting a new game. */
	virtual void GameReset() {}

	/** @brief Called after loading an existing save. */
	virtual void GameLoaded() {}

	/** @brief Called after all SKSE plugins have finished PostLoad. */
	virtual void PostPostLoad() {}
	/** @brief Called when the game window is closing so the feature can stop owned workers. */
	virtual void OnGameWindowClose() {}

	/** @brief Opts into the shared grass lifecycle and geometry setup hooks. */
	virtual bool WantsGrassMeshHooks() const { return false; }
	/** @brief Called after a grass type loads with its source NIF path. */
	virtual void OnGrassMeshLoaded(RE::BSMultiStreamInstanceTriShape*, const RE::GrassParam*, const char*) {}
	/** @brief Called before a grass shape is destroyed, including after runtime disablement. */
	virtual void OnGrassMeshDestroyed(RE::BSMultiStreamInstanceTriShape*) {}
	/** @brief Called after the engine sets up a grass geometry draw. */
	virtual void OnGrassGeometrySetup(RE::BSGeometry*) {}

	/**
	 * @brief Loads the feature from its INI file and JSON settings.
	 *
	 * Validates the INI version against FeatureVersions, sets the loaded flag,
	 * and delegates to LoadSettings on success.
	 * @param o_json Root JSON object containing per-feature settings sections.
	 */
	void Load(json& o_json);

	void Save(json& o_json);
	virtual void SaveSettings(json&) {}
	virtual void LoadSettings(json&) {}
	/** @brief Returns the serialized value type for each settings map keyed by user-supplied names. */
	virtual json GetSettingMapEntrySchemas() const { return nullptr; }
	/** @brief Migrates legacy sections before configuration defaults and user settings are layered. */
	virtual void MigrateLegacySettings(json&) const {}
	/** @brief Runs each registered feature's configuration migration. */
	static void MigrateConfigSettings(json& settings);
	/**
	 * @brief Adds the files an exported preset must ship for these settings to work.
	 * @param a_settings Shaped like SaveSettings output, but may hold only some of the settings.
	 * @param a_files Filled with path inside the preset -> file to copy there.
	 */
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const
	{
		(void)a_settings;
		(void)a_files;
	}
	virtual void RestoreDefaultSettings() {}

	/** @brief Whether Restore Defaults targets the current settings page instead of the entire feature. */
	virtual bool HasScopedDefaultSettings() const { return false; }
	/** @brief Whether the visible settings scope is labeled as a tab rather than a page. */
	virtual bool IsSettingsScopeTab() const { return true; }

	/** @brief Top-level serialized keys owned by the current settings page. */
	virtual std::vector<std::string> GetCurrentPageSettingKeys() const { return {}; }

	/** @brief Selects the current page from a feature settings document. */
	json SelectCurrentPageSettings(const json& settings) const;

	/** @brief Restores saved settings for the visible page, including external page data. */
	virtual bool RestoreCurrentPageSavedSettings();

	/** @brief Restores defaults for the currently visible settings page or subfeature. */
	virtual void RestoreCurrentPageDefaultSettings() { RestoreDefaultSettings(); }

	/**
	 * @brief Live runtime diagnostics (counters, gauges), distinct from persisted
	 * settings. Exposed generically via devbench's openshaders.feature
	 * action=diagnostics; override to add stats without touching DevBenchBridge.
	 * @return An empty object by default; override to report feature-specific state.
	 */
	virtual json GetDiagnostics() { return json::object(); }

	/**
	 * @brief Live runtime-only debug flags (e.g. an instrumentation toggle
	 * deliberately excluded from SaveSettings so a shipped SettingsUser.json
	 * never silently pays for the extra cost). Exposed generically via
	 * devbench's openshaders.feature action=runtimeGet/runtimeSet; override
	 * both to add a flag without adding new DevBenchBridge dispatch code.
	 * @return An empty object by default; override to report {name: bool}.
	 */
	virtual json GetRuntimeFlags() { return json::object(); }

	/**
	 * @brief Sets a named runtime-only debug flag from GetRuntimeFlags.
	 * Never touches SaveSettings/SettingsUser.json.
	 * @return false if this feature has no runtime flag by that name.
	 */
	virtual bool SetRuntimeFlag(std::string_view /*name*/, bool /*value*/) { return false; }

	/**
	 * @brief Registers this feature's one-shot ImGui commands (buttons that call a method,
	 * not a settings write) and derived read-only queries with Util::DevBenchUx::Registry,
	 * via the FEATURE_COMMAND/FEATURE_QUERY macros -- see Utils/DevBenchUx.h, and binds any
	 * menu hotkey actions it owns. Called once per feature at kPostPostLoad, so devbench exposure follows
	 * automatically with no DevBenchBridge changes, the same way a new Settings field is
	 * automatically get/set-able. Default empty: most features have nothing beyond settings.
	 */
	virtual void RegisterUxActions() {}

	/**
	 * @brief Turns the feature off because a_conflict cannot coexist with it, and lists it in the feature issues.
	 * Leaves failedLoadedMessage unset: an expected conflict is not a load failure, and a failure would hold the disk cache.
	 */
	void DisableForConflict(std::string_view a_conflict);
	/** @brief Rewrites defaults that depend on the current settings, so a middle-click reset restores the right value.
	 *  @param a_defaults The feature's default settings, in the shape SaveSettings writes. */
	virtual void ApplyContextualDefaults(json& a_defaults) const { (void)a_defaults; }
	/** @brief Returns detected defaults for edit tracking; null values identify runtime bookkeeping. */
	virtual json GetDetectedDefaults() const { return nullptr; }

	/**
	 * @brief Toggles the "disabled at boot" state for this feature.
	 * @return The new disabled state (true = disabled at boot).
	 */
	virtual bool ToggleAtBootSetting();

	/** @brief Reapplies Base Settings values, discarding personal edits at the preset's keys. */
	virtual bool ReapplyOverrideSettings();

	/** @brief Whether Reapply Base Settings targets the current page instead of the entire feature. */
	virtual bool HasScopedOverrideSettings() const { return false; }

	/** @brief Reapplies Base Settings for the current page or the entire feature. */
	virtual bool ReapplyCurrentPageOverrideSettings();

	/**
	 * Weather analysis configuration for features that want to provide weather analysis.
	 * If sectionName is empty, the feature will not appear in weather analysis UI.
	 * Features should populate this struct to opt-in to weather analysis display.
	 */
	struct WeatherAnalysisConfig
	{
		std::string sectionName;             // Display name for the collapsible section (empty = no weather analysis)
		std::function<void()> drawFunction;  // Custom draw function for weather analysis content

		// Constructor for easy initialization
		WeatherAnalysisConfig() = default;
		WeatherAnalysisConfig(const std::string& name, std::function<void()> drawFunc) :
			sectionName(name), drawFunction(std::move(drawFunc)) {}
	};

	/**
	 * Get weather analysis configuration for this feature.
	 * Returns empty sectionName by default (no weather analysis).
	 * Features should override this to provide their weather analysis section name and draw function.
	 */
	virtual WeatherAnalysisConfig GetWeatherAnalysisConfig() const { return {}; }

	/**
	 * @brief Returns constraints this feature imposes on other features' settings
	 *
	 * Features override this to declare runtime incompatibilities with other features.
	 * The constraint system will automatically:
	 * - Force the target setting to the specified value
	 * - Disable the UI control for the constrained setting
	 * - Show a tooltip explaining which features caused the constraint
	 *
	 * @return Vector of constraints this feature currently imposes (empty if none)
	 */
	virtual std::vector<FeatureConstraints::Constraint> GetActiveConstraints() const { return {}; }

	/**
	 * @brief Validates this feature's disk-cache entry against current install state.
	 * @param a_ini The cache INI to read from.
	 * @return True if the cache entry matches the current feature version and load state.
	 */
	virtual bool ValidateCache(CSimpleIniA& a_ini);

	/**
	 * @brief Writes this feature's version and enabled state into the disk-cache INI.
	 * @param a_ini The cache INI to write to.
	 */
	virtual void WriteDiskCacheInfo(CSimpleIniA& a_ini);

	/** @brief Invalidates any cached compiled shaders owned by this feature. */
	virtual void ClearShaderCache() {}

	/** @brief Receives watched source edits on the watcher thread. Queue graphics work for the render thread. */
	virtual void OnShaderSourceChanged(const std::filesystem::path&) {}

	/** @brief Invalidates this feature's shader cache during a scene-scoped ("smart")
	 *  clear. Defaults to the same eager ClearShaderCache() used by a full clear;
	 *  override this only if the feature can do something cheaper/smarter (e.g. a
	 *  lazy release without an immediate synchronous recompile). */
	virtual void ClearShaderCacheScoped() { ClearShaderCache(); }

	static const std::vector<Feature*>& GetFeatureList();
	/** @brief Pixel-only feature variants select a matching runtime resource layout. */
	static bool IsPixelOnlyShaderDefine(std::string_view name);

	/**
	 * @brief The loaded features that opted into OnRenderPassBegin() via WantsRenderPassHook(),
	 * cached once. Callers on a hot render-pass path should hold this reference across a frame
	 * rather than calling GetFeatureList() and filtering it themselves each time.
	 */
	static const std::vector<Feature*>& GetRenderPassHookFeatures();

	/** @brief Visits OnDraw() on every loaded feature that opted in via WantsDrawHook(); the list is cached once. */
	static void ApplyDrawHooks();

	/** @brief Visits PreShadowMaps() on every loaded feature that opted in via WantsPreShadowMapsHook(); the list is cached once. */
	static void ApplyPreShadowMapsHooks();
	static const std::vector<Feature*>& GetPreShadowMapsHookFeatures();
	static const std::vector<Feature*>& GetDepthPrepassReadyHookFeatures();
	static const std::vector<Feature*>& GetOpaqueRasterReadyHookFeatures();
	static void ApplyDepthPrepassReadyHooks();
	static void ApplyOpaqueRasterReadyHooks();
	static void ApplyPreShadowMapsCompleteHooks();
	static void ApplyWorldCameraBuiltHooks(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter);
	static void ApplyWorldCameraPublishedHooks();
	static void ApplyFrameJitterReadyHooks();
	/** @brief Runs registered post-shadow-map work before the early prepasses. */
	static void ApplyPostShadowMapsHooks();

	/** @brief The features that opted into ShouldSkipRenderPass() via WantsRenderPassSkipHook(), cached once; ForEachLoadedFeature skips unloaded ones. */
	static const std::vector<Feature*>& GetRenderPassSkipFeatures();

	/** @brief Cached features that opted into the shared grass hooks. */
	static const std::vector<Feature*>& GetGrassMeshHookFeatures();

	/**
	 * @brief Opt-in flag checked once, when the constant-buffer fixup feature list is built:
	 * return true to have the engine's per-frame camera constant buffer visited by
	 * FixupMappedFrameBuffer() on every upload. Default false keeps the per-frame Map/Unmap
	 * path free of the call for features that never rewrite camera matrices.
	 */
	virtual bool WantsFrameBufferFixup() const { return false; }

	/**
	 * @brief Called on the CPU-writable mapping of the engine's per-frame camera constant
	 * buffer (b12) before the data reaches the GPU, for every loaded feature that opted in via
	 * WantsFrameBufferFixup(). Rewrite the matrices in place; a feature that also needs the
	 * per-eye VR layout overrides FixupMappedFrameBufferVR() as well.
	 * @param a_frameBuffer The mapped flat camera buffer.
	 */
	virtual void FixupMappedFrameBuffer(globals::FrameBuffer& /*a_frameBuffer*/) {}

	/**
	 * @brief VR counterpart of FixupMappedFrameBuffer(), taking the per-eye layout (one entry
	 * per eye). Only ever called on VR, so a non-VR feature can leave it unimplemented.
	 * @param a_frameBuffer The mapped per-eye camera buffer.
	 */
	virtual void FixupMappedFrameBufferVR(globals::FrameBufferVR& /*a_frameBuffer*/) {}

	/**
	 * @brief The loaded features that opted into WantsFrameBufferFixup(), cached once. Callers
	 * are the per-frame Map/Unmap path, so hold this reference rather than filtering the full
	 * list per upload.
	 */
	static const std::vector<Feature*>& GetFrameBufferFixupFeatures();

	/** @brief Calls OnLoadingMenuEvent() on every loaded feature that opted in via WantsLoadingMenuEvent(); runs on the thread that raised the event. */
	static void NotifyLoadingMenuEvent(bool opening);

	/**
	 * @brief Finds a loaded feature by its short name.
	 *
	 * @param shortName The short name to search for.
	 * @return Pointer to the feature if found and loaded, nullptr otherwise.
	 */
	static Feature* FindFeatureByShortName(const std::string& shortName);

	/**
	 * @brief Finds the first loaded feature satisfying @p a_pred, or nullptr if none does.
	 */
	template <class Pred>
	static Feature* FindLoadedFeature(Pred&& a_pred)
	{
		for (auto* feature : GetFeatureList()) {
			if (feature->loaded && a_pred(feature))
				return feature;
		}
		return nullptr;
	}

	/**
	 * @brief Finds any registered feature by short name, ignoring VR filtering and loaded state.
	 *
	 * @param shortName The short name to search for.
	 * @return Pointer to the feature if registered, nullptr otherwise.
	 */
	static Feature* FindRegisteredFeatureByShortName(const std::string& shortName);

	/**
	 * @brief Maps a renamed feature's former short name to its current one, so files written before the rename (packs,
	 * Baseline files, saved favourites and boot toggles) still reach it.
	 *
	 * @param shortName A short name as stored.
	 * @return The current short name, or shortName unchanged when no feature was renamed from it.
	 */
	static std::string CurrentShortName(const std::string& shortName);

	/**
	 * @brief Gets sorted short names of all loaded features.
	 *
	 * @return Sorted vector of short name strings.
	 */
	static std::vector<std::string> GetLoadedFeatureNames();

	// Feature utility functions
	/**
	 * @brief Gets the minimum required version for a feature as a formatted string.
	 * @param shortName The short name of the feature.
	 * @return Formatted version string, or "unknown" if the feature is not in FEATURE_MINIMAL_VERSIONS.
	 */
	static std::string GetFeatureRequiredVersion(const std::string& shortName);

	/**
	 * @brief Checks if a feature has a minimum required version defined.
	 * @param shortName The short name of the feature.
	 * @param outVersion If non-null, receives the minimum version when found.
	 * @return True if the feature exists in FEATURE_MINIMAL_VERSIONS.
	 */
	static bool IsFeatureKnown(const std::string& shortName, REL::Version* outVersion = nullptr);

	// Injected once from State after TracyD3D11Context is created so ForEachLoadedFeature
	// can emit GPU timer zones without pulling in State headers here.
#ifdef TRACY_ENABLE
	inline static TracyD3D11Ctx s_tracyCtx = nullptr;

	/** @brief Sets the Tracy GPU context used by ForEachLoadedFeature for GPU profiling zones. */
	static void SetTracyCtx(TracyD3D11Ctx ctx) noexcept { s_tracyCtx = ctx; }
#endif

#ifdef TRACY_ENABLE
	/** @brief Writes "<a_shortName>::<a_method>" into a_buffer without allocating, truncating to fit; returns a_buffer. */
	static const char* FormatZoneName(std::span<char> a_buffer, std::string_view a_shortName, std::string_view a_method) noexcept
	{
		if (a_buffer.empty())
			return a_buffer.data();

		std::size_t length = 0;
		for (const auto part : { a_shortName, std::string_view("::"), a_method }) {
			const auto count = std::min(part.size(), a_buffer.size() - 1 - length);
			std::memcpy(a_buffer.data() + length, part.data(), count);
			length += count;
		}
		a_buffer[length] = '\0';
		return a_buffer.data();
	}
#endif

	/**
	 * @brief Invokes a callback on every loaded feature with optional Tracy profiling.
	 * @param methodName Label for the Tracy zone (e.g. "Reset", "Prepass").
	 * @param callback Callable receiving a Feature* for each loaded feature.
	 * @param emitGpuZone When true and Tracy is enabled, also emits a GPU timer zone.
	 */
	template <typename Func>
	static inline void ForEachLoadedFeature(std::string_view methodName, Func&& callback, bool emitGpuZone = false)
	{
		ForEachLoadedFeature(GetFeatureList(), methodName, std::forward<Func>(callback), emitGpuZone);
	}

	/**
	 * @brief Invokes a callback on every loaded feature in a caller-supplied list (e.g. a cached,
	 * pre-filtered subset), with the same Tracy profiling as the full-list overload above.
	 * @param features The features to visit.
	 * @param methodName Label for the Tracy zone (e.g. "OnRenderPassBegin").
	 * @param callback Callable receiving a Feature* for each loaded feature.
	 * @param emitGpuZone When true and Tracy is enabled, also emits a GPU timer zone.
	 * @param emitCpuZone When false, skips the per-feature Tracy zones (CPU and GPU); use on per-pass hot paths.
	 */
	template <typename Func>
	static inline void ForEachLoadedFeature(const std::vector<Feature*>& features, std::string_view methodName, Func&& callback, bool emitGpuZone = false, bool emitCpuZone = true)
	{
		for (auto* feature : features) {
			if (feature->loaded) {
#ifdef TRACY_ENABLE
				if (!emitCpuZone || !TracyIsConnected) {
					callback(feature);
					continue;
				}
				{
					char zoneNameBuffer[128];
					const auto* zoneName = FormatZoneName(zoneNameBuffer, feature->GetShortName(), methodName);
					ZoneTransientN(___tracy_feature_zone, zoneName, true);
					if (emitGpuZone) {
						TracyD3D11ZoneTransientS(s_tracyCtx, ___tracy_d3d11_feature_zone, zoneName, 0, s_tracyCtx != nullptr);
						callback(feature);
					} else {
						callback(feature);
					}
				}
#else
				callback(feature);
#endif
			}
		}
	}

	/** @brief Applies feature render callbacks and runs their cleanup in reverse order on scope exit. */
	class RenderScope
	{
	public:
		template <typename Func>
		RenderScope(const std::vector<Feature*>& a_features, std::string_view a_methodName, Func&& a_callback, bool a_emitCpuZone = true)
		{
			ForEachLoadedFeature(a_features, a_methodName, [&](Feature* feature) {
				if (auto cleanup = a_callback(feature))
					cleanups.push_back(std::move(cleanup)); }, false, a_emitCpuZone);
		}

		RenderScope(const RenderScope&) = delete;
		RenderScope& operator=(const RenderScope&) = delete;

		~RenderScope()
		{
			for (auto it = cleanups.rbegin(); it != cleanups.rend(); ++it)
				(*it)();
		}

	private:
		std::vector<std::function<void()>> cleanups;
	};

protected:
	/** Reapplies Base Settings values for the selected top-level setting keys. */
	bool ReapplyOverrideSettingsForKeys(std::span<const std::string_view> a_settingKeys);
};
