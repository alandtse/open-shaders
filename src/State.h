#pragma once

#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>
#include <Tracy/TracyD3D11.hpp>

#include <Buffer.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <d3d11_1.h>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string_view>

using json = nlohmann::json;

#include "GpuPass.h"
#include <FeatureBuffer.h>

#include "Features/Wind/TransientWindImpulse.h"
#include "Features/Wind/WindField.h"
#include <Hooks.h>
#include <mutex>

class State
{
public:
	/** @brief Scopes access to persistent settings beneath transient runtime layers. */
	class SettingsLayerGuard
	{
	public:
		SettingsLayerGuard();
		~SettingsLayerGuard();
		SettingsLayerGuard(const SettingsLayerGuard&) = delete;
		SettingsLayerGuard& operator=(const SettingsLayerGuard&) = delete;

	private:
		struct Impl;
		std::unique_ptr<Impl> impl;
	};

	State()
	{
		std::lock_guard<std::mutex> lock(statsMutex);
		for (auto& v : smoothDrawCalls) v = 0.0;
		for (auto& v : drawCalls) v = 0;
		for (auto& v : frameTimePerType) v = 0.0f;
		for (auto& v : smoothFrameTimePerType) v = 0.0f;
		for (auto& v : enabledClasses) v = true;

		// Initialize QueryPerformanceCounter frequency
		frameTimingFrequency.QuadPart = 0;
		frameStartTime.QuadPart = 0;
	}
	/** @brief Acquires the stats mutex and returns a scoped lock guard. */
	std::lock_guard<std::mutex> Lock() { return std::lock_guard<std::mutex>(statsMutex); }

	static State* GetSingleton()
	{
		static State singleton;
		return &singleton;
	}

	bool enabledClasses[RE::BSShader::Type::Total - 1];
	bool enablePShaders = true;
	bool enableVShaders = true;
	bool enableCShaders = true;

	bool updateShader = true;
	bool settingCustomShader = false;
	RE::BSGraphics::VertexShader* customVertexShader = nullptr;
	RE::BSGraphics::PixelShader* customPixelShader = nullptr;
	RE::BSShader* currentShader = nullptr;
	std::string adapterDescription = "";

	uint32_t currentVertexDescriptor = 0;
	uint32_t currentPixelDescriptor = 0;
	spdlog::level::level_enum logLevel = spdlog::level::info;
	bool enableDeveloperMode = false;  ///< Explicit developer mode toggle; also enabled when log level is debug/trace.
	// Guarded by shaderDefinesMutex; read it through GetDefinesString().
	std::string shaderDefinesString = "";
	std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> shaderDefines = std::make_shared<const std::vector<std::pair<std::string, std::string>>>();  // data structure to parse string into; needed to avoid dangling pointers
	std::mutex shaderDefinesMutex;
	std::atomic<uint32_t> shaderDefinesVersion{ 0 };

	float timer = 0;
	double smoothDrawCalls[RE::BSShader::Type::Total + 1];
	int drawCalls[RE::BSShader::Type::Total + 1];

	// Frame time tracking per shader type (in milliseconds)
	float frameTimePerType[RE::BSShader::Type::Total + 1];        ///< Per-type frame time in milliseconds.
	float smoothFrameTimePerType[RE::BSShader::Type::Total + 1];  ///< EMA-smoothed per-type frame time in milliseconds.
	float smoothPresentTimeMs = 0.0f;                             ///< EMA-smoothed CPU time blocked in Present, in milliseconds.

	// Timing state for per-type frame time tracking using QueryPerformanceCounter
	LARGE_INTEGER frameTimingFrequency;
	LARGE_INTEGER frameStartTime;
	bool frameTimingActive = false;
	// Member-variable lifetime: must open with GpuPassSpan::Spanning, not Scoped.
	std::optional<ScopedGpuPass> grassGpuPass;

	enum ConfigMode
	{
		DEFAULT,
		USER,
		TEST,
		THEME
	};

	/**
	 * @brief Per-draw-call hook: updates feature state, constant buffers, and overlay.
	 * @param a_isCompute True when the engine is setting up a compute dispatch rather than a draw.
	 */
	void Draw(bool a_isCompute);
	/** @brief Keeps one GPU timer open across each contiguous batch of Grass draw calls. */
	void UpdateGrassGpuPass();
	/** @brief Accumulates per-shader-type draw call counts and frame timing for the performance overlay. */
	void Debug();
	/** @brief Queue loading menu edges without touching render resources. */
	static void RegisterSceneTransitions();
	/** @brief Drain transitions before the frame's first rendering pass. */
	void DispatchSceneTransitions();
	/** @brief Per-frame reset: advances timer, caches menu state, resets descriptors and frame counters. */
	void Reset();

	/** @brief Selects sphere-normal lighting and TruePBR for the next grass draw. */
	void SetGrassFlags(bool sphereNormal, bool pbr);
	/** @brief One-time post-D3D setup: creates resources, probes GPU caps, initializes features. */
	void Setup();

	/** Identifies the feature that owns the HDR tonemap pass for the current frame. */
	enum class TonemapOwner
	{
		kVanilla = 0,                ///< Vanilla ISHDR tonemap runs unmodified.
		kPostProcessing = 1,         ///< Post Processing pipeline drives tonemapping.
		kEffects11 = 2,              ///< Effects11 (ENB-compatible) replaces the pass entirely.
		kPostProcessingFallback = 3  ///< ISHDR receives raw scene color after a failed Post Processing pass.
	};

	/** Resolves and caches the tonemap owner for the current frame. */
	TonemapOwner GetTonemapOwner();
	/** Whether a feature replaces the vanilla tonemap that writes a_output this frame. */
	bool ReplacesTonemap(RE::RENDER_TARGET a_output);

	/// Publishes the tone pass result to ISHDR and HDR Display without changing frame ownership.
	void SetPostProcessingFallback(bool fallback);
	bool IsPostProcessingFallback() const { return postProcessingFallback; }
	/** @brief Tells shaders the first-person pass is drawing, so they take absolute positions from the world eye. */
	void SetFirstPersonView(bool firstPersonView);
	/// True during the scene's post-processing; false for the engine's 3D menu pass.
	bool inScenePostProcessing = false;
	/** Dispatches the HDR tonemap pass when a feature replaces vanilla rendering. */
	bool HandlePostProcessing(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output);
	/** Binds a_output as the sole render target (no depth-stencil) and syncs shadowState's
	    cached bookkeeping to match, so the engine's lazy DIRTY_RENDERTARGET rebind agrees. */
	void SetOutputRenderTarget(RE::RENDER_TARGET a_output);

	/**
	 * @brief Loads settings from disk (default, then user, then overrides).
	 * @param a_configMode Which config file to load.
	 * @param a_allowReload If true, retries once after a parse error.
	 */
	void Load(ConfigMode a_configMode = ConfigMode::USER, bool a_allowReload = true);
	/** @brief Reloads personal settings with the upstream retry control. */
	void Load(bool allowReload) { Load(ConfigMode::USER, allowReload); }
	/**
	 * @brief Persists current settings to the config file for the given mode.
	 * @param a_configMode Which config file to write.
	 * @param a_isExplicitUserSave False for Load()'s own internal migration/recovery
	 *  re-saves, which must not also persist Effects11's separate ENB-side state.
	 */
	void Save(ConfigMode a_configMode = ConfigMode::USER, bool a_isExplicitUserSave = true);
	/** @brief Writes the running build's immutable feature defaults and returns the output path. */
	std::filesystem::path DumpFeatureDefaults() const;
	/** @brief Compares working settings after accepting only the supplied independently persisted fields. */
	void CheckSettingsChanged(const json& persistedFields = json::object());
	/** @brief Marks the personal configuration changed after a non-widget action. */
	void MarkSettingsChanged()
	{
		settingsChanged = true;
		userEditsCache = nullptr;
	}
	/** @brief Checks changed feature values after a settings interaction. */
	void CheckFeatureSettingsChanged(Feature*) { CheckSettingsChanged(); }
	/** @brief Checks core settings after an interaction. */
	void CheckCoreSettingsChanged() { CheckSettingsChanged(); }
	/** @brief Returns whether the user configuration has unsaved changes. */
	bool HasUnsavedChanges() const { return settingsChanged; }
	/** @brief Returns the current differences from the saved personal-settings snapshot for diagnostics. */
	json GetUnsavedSettingsChanges();

	/** @brief Saves a feature's boot preference immediately; returns false on failure. */
	bool SetFeatureBootEnabled(const std::string& featureName, bool enabled, json preferences = json::object());
	/** @brief Saves a loaded feature's favorite status immediately; returns false on failure. */
	bool SetFeatureFavorite(const std::string& featureName, bool favorite);
	/** @brief Saves category or alphabetical feature sorting immediately; returns false on failure. */
	bool SetFeatureListSort(bool alphabetical);
	/** @brief Saves setting-message visibility immediately without saving working feature edits. */
	bool SetSettingInformationVisible(bool visible);
	/** @brief Refreshes personal edits once after a settings change. */
	void PrimeUserEdits();
	/** @brief Personal edits for one feature, including pending file overrides. */
	json GetUserEdits(Feature* feature);
	/** @brief Whether a feature differs from its preset and default layers. */
	bool HasUserEdits(Feature* feature);
	/** @brief Returns the saved favorite status, including for unloaded features. */
	bool IsFeatureFavorite(const std::string& featureName) const;

	/**
	 * @brief Serializes all settings to a JSON object (in-memory, no disk I/O).
	 * @param o_json Output JSON object to populate.
	 */
	void SaveToJson(nlohmann::json& o_json);
	/** @brief Returns a feature's generated startup defaults without exposing mutable baseline state. */
	const json* GetFeatureDefaults(std::string_view featureName) const;
	/** @brief Returns the merged code defaults and enabled preset Baselines for a settings root. */
	const json* GetFeatureBase(std::string_view featureName) const;
	/** @brief Rebuilds preset Baselines while retaining live personal edits and installed overwrites. */
	bool ReapplyPresetLayers();
	/** @brief Deletes invalidated Base Settings customizations from a saved document. */
	void PreparePresetSettingsSave(json& settings) const;
	/** @brief Acknowledges saved cleanup without saving unrelated live edits. */
	void MarkPresetSettingsSaved(const json& settings);
	/** @brief Reapplies the enabled preset layers through the existing transaction. */
	void ReapplySettingsLayers();
	/** @brief Invalidates cached personal edits beneath enabled Baseline packs. */
	void InvalidateEditsUnderBaselines(Feature* feature = nullptr);
	/** @brief Restores one feature's code defaults as personal values above enabled Base Settings. */
	void RestoreFeatureLayers(Feature* feature, bool currentPage = false);
	/** @brief Saved feature values and their underlying personal-edit layers. */
	struct SavedFeatureSettings
	{
		json values;
		json underlying;
		json personalEdits;
	};
	/** @brief Reads effective saved values without modifying the live feature; throws for invalid files. */
	SavedFeatureSettings ReadSavedFeatureSettings(Feature& feature) const;
	/** @brief Reloads one feature's saved personal settings over its current Base Settings and overwrite layers. */
	bool RestoreSavedFeatureSettings(Feature* feature, bool currentPage = false);
	/** @brief Whether saved user values exist for the whole configuration or a feature's requested scope. */
	bool HasSavedSettings(Feature* feature = nullptr, bool currentPage = false) const;
	struct SettingsStatus
	{
		bool user = false;
		bool preset = false;
		bool restoreDefaults = false;
		bool applyPreset = false;
		bool restoreSaved = false;
	};
	/** @brief Effective edit sources and available actions for a tab, feature or the entire menu. */
	SettingsStatus GetSettingsStatus(Feature* feature = nullptr, bool currentPage = false);
	/** @brief Uses all enabled Base Settings values without saving unrelated personal edits. */
	bool ReapplyBaseSettings();
	/** @brief Copies selected Base Settings into saved personal settings without saving unrelated edits. */
	bool CopyFeatureSettingsToUser(Feature* feature, const json& settings);
	/** @brief Returns loaded features whose personal edits overlap one pack, or all enabled Baselines. */
	std::vector<Feature*> FindEditsUnderPack(const std::string& packId);
	/** @brief Returns the cached overlap status for a feature, refreshed after settings interactions. */
	bool HasEditsUnderBaselines(Feature* feature);
	/** @brief Drops only personal edits masked by this pack, retaining installed overwrite layers. */
	bool ClearEditsUnderPack(const std::string& packId);
	/** @brief Drops only this feature's personal edits masked by enabled Baselines. */
	bool ClearFeatureEditsUnderBaselines(Feature* feature, std::span<const std::string_view> keys = {});
	/**
	 * @brief Restores settings from a JSON object (in-memory, no disk I/O).
	 * @param i_json Input JSON object to read from.
	 */
	void LoadFromJson(nlohmann::json& i_json);

	/** @brief Core settings, as JSON pointers into the user config, that save themselves when the menu closes and
	 *  never count as unsaved. */
	static constexpr std::array<std::string_view, 6> SELF_SAVING_SETTINGS = {
		"/Menu/RecentFeatures", "/Menu/LastSettingsSection", "/Menu/FeatureListSort", "/Menu/SkipConstraintWarning",
		"/Menu/SkipClearCacheConfirmation", "/Menu/ShowPerformanceOverlay"
	};

	/**
	 * @brief Saves the named core settings that differ from the last save in one write, without a full Save.
	 * @param paths JSON pointers into the user config naming core settings, e.g. "/Menu/RecentFeatures".
	 * @param force Write every named setting, even one equal to the last save (it may be absent from disk).
	 * @return True when nothing differed or the write succeeded.
	 */
	bool SaveCoreSettings(std::span<const std::string_view> paths, bool force = false);

	/** @brief Revision of cached personal edits for menu result counts. */
	std::uint64_t GetUserEditsRevision() const { return userEditsRevision; }

	/** @brief Loads the active theme preset from the menu settings. */
	void LoadTheme();

	/**
	 * @brief Validates the disk shader cache against all loaded features.
	 * @param a_ini The cache INI to validate against.
	 * @return True if all feature cache entries are still valid.
	 */
	bool ValidateCache(CSimpleIniA& a_ini);
	/**
	 * @brief Writes each feature's cache metadata into the disk cache INI.
	 * @param a_ini The cache INI to write into.
	 */
	void WriteDiskCacheInfo(CSimpleIniA& a_ini);

	/** @brief Applies the "Log Level" stored under "Advanced", if there is a valid one. */
	void ApplySavedLogLevel(const json& a_settings);

	/**
	 * @brief Sets the global log level and flushes on that level.
	 * @param a_level The spdlog severity level to apply.
	 */
	void SetLogLevel(spdlog::level::level_enum a_level = spdlog::level::info);
	spdlog::level::level_enum GetLogLevel();

	/**
	 * @brief Parses a semicolon-delimited "NAME=VALUE" string into shader defines.
	 * @param defines Semicolon-separated define string (e.g. "FOO=1;BAR=2").
	 */
	void SetDefines(std::string defines);
	std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> GetDefines();
	/** @brief Returns a copy of the normalized define string; safe from any thread. */
	std::string GetDefinesString();
	/** @brief Changes whenever SetDefines publishes new defines; lets hot paths skip re-reading the string. */
	uint32_t GetDefinesVersion() const noexcept { return shaderDefinesVersion.load(std::memory_order_acquire); }

	/**
	 * @brief Checks whether the given shader type is enabled.
	 * @param a_type The type of shader to check.
	 * @return True if the shader type is enabled.
	 */
	bool ShaderEnabled(const RE::BSShader::Type a_type);

	/**
	 * @brief Checks whether the given shader is enabled.
	 * @param a_shader The shader to check.
	 * @return True if the shader is enabled.
	 */
	bool IsShaderEnabled(const RE::BSShader& a_shader);

	/**
	 * @brief Checks whether developer mode is active.
	 *
	 * Active when Enable Developer Mode is on, or when log level is debug/trace.
	 * Developer mode enables advanced options. Use at your own risk.
	 * @return True if in developer mode.
	 */
	bool IsDeveloperMode();

	/**
	 * @brief Adds UAV access support to a render target.
	 * @param a_targetIndex The render target to modify.
	 * @param a_properties The target's properties (modified in place).
	 */
	void ModifyRenderTarget(RE::RENDER_TARGETS::RENDER_TARGET a_targetIndex, RE::BSGraphics::RenderTargetProperties& a_properties);

	/** @brief Allocates constant buffers, Tracy context, and profiler resources. */
	void SetupResources();

	/**
	 * @brief Logs per-format support for D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD.
	 *
	 * We perform typed UAV loads on a number of non-guaranteed formats; on GPUs
	 * that lack TypedUAVLoadAdditionalFormats those reads return undefined data.
	 * Called once at startup; emits one info line per supported format and one
	 * warn line per unsupported format with the feature that needs it.
	 */
	void CheckTypedUAVLoadSupport();
	/// @brief Returns true if the current device supports typed UAV loads (RWTexture<T>
	///        subscript reads) for @p a_format. Use to gate features that need it.
	static bool SupportsTypedUAVLoad(DXGI_FORMAT a_format);

	/**
	 * @brief Strips and rewrites shader descriptor bits for Community Shaders' pipeline.
	 * @param a_shader The shader being compiled.
	 * @param a_vertexDescriptor Vertex descriptor flags (modified in place).
	 * @param a_pixelDescriptor Pixel descriptor flags (modified in place).
	 * @param a_forceDeferred If true, forces the Deferred flag regardless of current pass.
	 */
	void ModifyShaderLookup(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_forceDeferred = false);

	/**
	 * @brief Pixel descriptor bits a shader type reads at runtime although they also take part in the lookup.
	 * @param a_shader Shader whose descriptor is being uploaded.
	 */
	[[nodiscard]] static uint32_t GetRuntimePixelBits(const RE::BSShader& a_shader);

	/** @brief Whether perf events reach a consumer: an attached capture tool, a connected Tracy client, or an Nsight Perf pass. */
	[[nodiscard]] bool PerfEventsConsumed() const;
	/** @brief Whether optional frame event names reach an active consumer. */
	[[nodiscard]] bool AnnotateDraws() const { return frameAnnotations && PerfEventsConsumed(); }
	/** @brief Opens a named GPU performance event (D3D annotation + Tracy zone). */
	void BeginPerfEvent(std::string_view title);
	/** @brief Formats the title into a reused buffer (no per-call heap allocation)
	 *  and opens the event. Prefer over BeginPerfEvent(std::format(...)) so annotation
	 *  string-building does not contend the heap lock with shader-compile workers. */
	template <class... Args>
	void BeginPerfEvent(std::format_string<Args...> fmt, Args&&... args)
	{
		thread_local std::string s_perfTitle;
		s_perfTitle.clear();
		std::format_to(std::back_inserter(s_perfTitle), fmt, std::forward<Args>(args)...);
		BeginPerfEvent(std::string_view{ s_perfTitle });
	}
	/** @brief Closes the most recent GPU performance event. */
	void EndPerfEvent();
	/** @brief Per-draw GPU-capture marker only (RenderDoc/PIX), no Tracy zone --
	 *  safe at the thousands-per-frame volume that would OOM Tracy. */
	void BeginDrawEvent(std::string_view title);
	/** @brief Formats the title into a reused buffer (no per-call heap allocation)
	 *  and opens a per-draw GPU-capture marker (no Tracy zone). */
	template <class... Args>
	void BeginDrawEvent(std::format_string<Args...> fmt, Args&&... args)
	{
		thread_local std::string s_drawTitle;
		s_drawTitle.clear();
		std::format_to(std::back_inserter(s_drawTitle), fmt, std::forward<Args>(args)...);
		BeginDrawEvent(std::string_view{ s_drawTitle });
	}
	/** @brief Closes a BeginDrawEvent marker (RenderDoc/PIX only). */
	void EndDrawEvent();
	/** @brief Inserts a single-point GPU performance marker. */
	void SetPerfMarker(std::string_view title);
	/** @brief Formats the marker text into a reused buffer (no per-call heap
	 *  allocation) before inserting it. */
	template <class... Args>
	void SetPerfMarker(std::format_string<Args...> fmt, Args&&... args)
	{
		thread_local std::string s_markerText;
		s_markerText.clear();
		std::format_to(std::back_inserter(s_markerText), fmt, std::forward<Args>(args)...);
		SetPerfMarker(std::string_view{ s_markerText });
	}

	/// RenderDoc/PIX annotation and Nsight Perf range - no Tracy CPU zone.
	/// Used by ScopedGpuPass which manages its own Tracy CPU zone unconditionally.
	void BeginAnnotation(std::string_view title);
	void EndAnnotation();

	/** @brief Converts and stores the GPU adapter description from wide string. */
	void SetAdapterDescription(const std::wstring& description);

	bool frameAnnotations = false;

	/// frameAnnotations while a capture tool is attached; refreshed once per frame
	/// so per-draw Begin/End events stay paired.
	bool drawAnnotationsActive = false;
	void RefreshDrawAnnotations();

	// Multiplies ISRefraction.hlsl's heat-shimmer strength. 1.0 preserves current/vanilla
	// behavior; lower values reduce warping, 0 disables it.
	float refractionScale = 1.0f;

	// Pass D3DCOMPILE_PARTIAL_PRECISION to fxc. With explicit min16float types this is
	// mostly belt-and-braces in SM5, but it lets the compiler downgrade unmarked float
	// ops to FP16 where it can prove safety. On by default; toggle off when reversing
	// shaders or chasing a precision bug.
	// Atomic: written from the UI thread, read from compilation pool workers.
	std::atomic_bool enablePartialPrecision{ false };
	std::atomic_bool enableContentStore{ true };
	/// Size limit of the persistent shader store in MB; least recently used shaders beyond it are evicted.
	std::atomic<uint32_t> contentStoreMaxMB{ 1024 };
	static constexpr uint32_t kContentStoreMinMB = 512;
	static constexpr uint32_t kContentStoreMaxMB = 32768;

	// Pass D3DCOMPILE_AVOID_FLOW_CONTROL to fxc. Forces the compiler to flatten branches
	// into predicated ops instead of using dynamic flow control. Can win on uniform-branch
	// or short-body branches; can lose on long divergent branches that vanilla flow
	// control would skip. Transient (session-only); not saved to config because the
	// right setting depends on the current scene/work, not the user.
	// Atomic: written from the UI thread, read from compilation pool workers.
	std::atomic_bool enableAvoidFlowControl{ false };

	uint lastVertexDescriptor = 0;
	uint lastPixelDescriptor = 0;
	uint modifiedVertexDescriptor = 0;
	uint modifiedPixelDescriptor = 0;
	uint lastModifiedVertexDescriptor = 0;
	uint lastModifiedPixelDescriptor = 0;
	uint lastExtraDescriptor = 0;
	uint lastExtraFeatureDescriptor = 0;

	/**
	 * Updates Lighting shader permutation state from the current render pass.
	 * @param a_pass The Lighting render pass whose blend state should be inspected.
	 */
	void UpdateLightingShaderPermutation(RE::BSRenderPass* a_pass);

	/**
	 * @brief Bitflags describing extra shader-specific properties.
	 * Upstream sequentially claims low bits for its own flags; keep every
	 * upstream-derived flag at upstream's own bit position so future syncs
	 * land without a collision. Fork-only flags go in the reserved high end
	 * (top bit down) instead, so they never compete with upstream's next one.
	 */
	enum class ExtraShaderDescriptors : uint32_t
	{
		InWorld = 1 << 0,
		IsReflections = 1 << 1,
		IsBeastRace = 1 << 2,
		GrassSphereNormal = 1 << 3,
		IsSun = 1 << 4,
		SuppressExternalEmittance = 1 << 5,
		AdditiveLighting = 1 << 6,
		SourceAlphaBlend = 1 << 8,
		IsAurora = 1 << 10,
		IsMoon = 1 << 11,
		ProjectedTextureIsSRGB = 1 << 12,
		GrassPBR = 1 << 13,
		NoSkyScattering = 1 << 9,  ///< Cloud layer drawn without Effects11 cloud scattering
		IsSecunda = 1 << 14,
		WaterFlowmapAtlas = 1 << 15,  ///< Water draw whose ObjectUV and CellTexCoordOffset hold Unified Water flowmap atlas values
		HairNormalFlow = 1 << 16,     ///< Hair normal map holds the normal xy in RG and the flow xy in BA (HairSpecular)
		// --- Open Shaders fork-only flags below: reserved high end, not upstream's sequence. ---
		IsEye = 1u << 31,
		IsCharacterRainSurface = 1u << 30,
		IsHeldWeapon = 1u << 29,
		TreeBend = 1u << 28,
		GammaRenderTarget = 1u << 27,
		CaptureReflectionRadiance = 1u << 26,
		NoSnow = 1u << 25,
		NoFoliageTint = 1u << 24,
		SnowRooftop = 1u << 23,
		SnowLODTree = 1u << 22,
		SnowInactive = 1u << 21,
		MenuItem = 1u << 20,
		CarriedShadowLight = 1u << 19
	};

	/** @brief Bitflags describing extra feature-specific properties related to terrain displacement and material models. */
	enum class ExtraFeatureDescriptors : uint32_t
	{
		THLand0HasDisplacement = 1 << 0,
		THLand1HasDisplacement = 1 << 1,
		THLand2HasDisplacement = 1 << 2,
		THLand3HasDisplacement = 1 << 3,
		THLand4HasDisplacement = 1 << 4,
		THLand5HasDisplacement = 1 << 5,
		ETMaterialModel = 0b111 << 6,
		THLandHasDisplacement = 1 << 9,
		TVMeshVariation = 1 << 10,
		TerrainNoBlend = 1 << 11
	};

	bool inWorld = false;
	bool activeReflections = false;

	// Latched by Main_RenderWorld through frame end, so Post-time code can tell
	// a real scene rendered this frame even under a menu (e.g. VR Playroom).
	bool worldRenderedThisFrame = false;
	// Set after all DataLoaded work that can block startup rendering completes.
	std::atomic_bool startupMenuInitializationComplete{ false };
	// Set after the first complete Present following startup initialization.
	bool startupMenuBlurSourceReady = false;

	// Cached menu open states, updated once per frame in Reset().
	// Avoids repeated IsMenuOpen calls (each constructs a BSFixedString).
	bool isMainMenuOpen = false;
	bool isLoadingMenuOpen = false;
	bool isMapMenuOpen = false;
	bool isStatsMenuOpen = false;
	bool flatWorldMapLoaded = false;
	/** @brief The map menu is open with a flat map mod using FlatMapMarkersSSE. */
	bool IsFlatWorldMapOpen() const { return isMapMenuOpen && flatWorldMapLoaded; }
	/** @brief Returns true if the cached main-menu or loading-menu state is open. */
	bool IsMainOrLoadingMenuOpen() const { return isMainMenuOpen || isLoadingMenuOpen; }
	/** @brief Returns true if main/loading menu is open, with a live fallback query via the UI pointer. */
	bool IsMainOrLoadingMenuOpen(RE::UI* ui) const
	{
		return IsMainOrLoadingMenuOpen() ||
		       (ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)));
	}
	/** @brief Full-screen menus replacing the gameplay view with a separate scene or artwork. */
	bool IsFullScreenMenuOpen() const { return IsMainOrLoadingMenuOpen() || isMapMenuOpen || isStatsMenuOpen; }
	/** @brief Menu artwork that should bypass scene post-processing. */
	bool IsMenuArtOpen() const { return IsMainOrLoadingMenuOpen() || isStatsMenuOpen || IsFlatWorldMapOpen(); }
	/** @brief The main menu, a loading screen or the flat world map is open. */
	bool IsMainLoadingOrFlatMapOpen() const { return IsMainOrLoadingMenuOpen() || IsFlatWorldMapOpen(); }
	/** @brief Gameplay is paused or suspended behind a menu. Cached menus are kept explicit in case a mod clears kPausesGame. */
	bool IsPausedOrMenuOpen(RE::UI* ui) const
	{
		return (ui && ui->GameIsPaused()) || IsMainOrLoadingMenuOpen(ui) || isMapMenuOpen;
	}

	/**
	 * @brief Updates the shared constant buffer data based on world state and rendering pass.
	 * @note Every call re-uploads the whole buffer from a zeroed struct, so a field only set when a_inWorld is true
	 * reads as zero after an out-of-world call. WaterData is shared across the frame's depth and color passes.
	 * @param a_inWorld Whether the camera is in world space.
	 * @param a_prepass Whether this is a prepass rendering phase.
	 */
	void UpdateSharedData(bool a_inWorld, bool a_prepass);
	/** @brief Publishes feature constants after render-thread resource or readiness changes. */
	void UpdateFeatureData(bool a_inWorld);
	/**
	 * @brief Updates sky shader permutation based on the current render pass.
	 * @param a_pass The render pass to inspect.
	 */
	void UpdateSkyShaderPermutation(RE::BSRenderPass* a_pass);
	/** @brief Classifies engine sky effects for shared shader permutations. */
	void UpdateEffectShaderPermutation(RE::BSRenderPass* a_pass);
	void UpdatePermutationBuffer();
	/**
	 * @brief Binds permutationCB/sharedDataCB/featureDataCB at the vertex stage, since vertex
	 * shaders (grass/tree bend) now read permutation fields in addition to pixel shaders.
	 * @param a_shader Defaults to the current shader. Effect variants must request the binding explicitly.
	 */
	void BindVertexPermutationData(const RE::BSShader* a_shader = nullptr);
	/** @brief Binds sharedDataCB to the compute stage, plus featureDataCB when a_withFeatureData. */
	void BindSharedDataCS(ID3D11DeviceContext* a_context, bool a_withFeatureData = true) const;
	/**
	 * @brief Checks whether directional shadows are available for the current scene.
	 * @returns true if directional shadows are present, false otherwise.
	 */
	bool HasDirectionalShadows() const;

	/** @brief Per-draw float4 slots features write into PermutationCB: Detail Maps uses 0-1, SSPP actor coatings 2-5. */
	static constexpr std::size_t kPerDrawFeatureDataCount = 6;

	struct PermutationCB
	{
		uint VertexShaderDescriptor;
		uint PixelShaderDescriptor;
		uint ExtraShaderDescriptor;
		uint ExtraFeatureDescriptor;

		float EffectRadius;
		float WindIntensityOverride;
		uint OverrideWindIntensity;
		uint EnableGrassWindSpringBend;

		float TreeWindUpperBendRange;
		float TreeWindMaximumDisplacementPercent;
		float TreeBendModelSensitivity;
		float TreeLeafModelSensitivity;

		float TreeTransientWindInfluence;
		float TrunkWindBendSensitivity;
		float TreeLeafBaseWindFlutterGain;
		uint EnableAmbientGrassWind;

		float MaterialEmissiveMultiplier = 1.0f;  // Interior Sun window glow scale for this lighting draw, 1 otherwise
		float GrassWindFlutterStrength;
		float GrassWindFlutterFrequency;
		float GrassWindSensitivity;

		float TreeWindBoundsBase;
		float TreeWindBoundsHeight;
		float TreeWindTrunkGustInfluence;
		float TreeLeafGustInfluence;

		float TreeTransientMaximumBendMultiplier;
		float TreeLeafTransientWindInfluence;
		float TreeLeafTransientFlutterMaximum;
		float GrassWindCompressionToBend;

		float4 TreeWindProbeBase;
		float4 TreeWindProbeTop;
		float GrassCanopyHeight;
		float ShoreWaveWorldZ = 0.0f;
		float ShoreWaveScale = 1.0f;
		float EffectCenterZ = 0.0f;

		float4 PerDrawFeatureData[kPerDrawFeatureDataCount];

		// Extended Materials height pyramid slices of the draw's height sources, two 16-bit
		// slices per element (ExtendedMaterials::PrepareHeightPyramids).
		uint HeightPyramidSlices[4];

		bool operator==(const PermutationCB& other) const
		{
			return VertexShaderDescriptor == other.VertexShaderDescriptor && PixelShaderDescriptor == other.PixelShaderDescriptor &&
			       ExtraShaderDescriptor == other.ExtraShaderDescriptor &&
			       ExtraFeatureDescriptor == other.ExtraFeatureDescriptor && EffectRadius == other.EffectRadius &&
			       MaterialEmissiveMultiplier == other.MaterialEmissiveMultiplier &&
			       WindIntensityOverride == other.WindIntensityOverride &&
			       OverrideWindIntensity == other.OverrideWindIntensity &&
			       EnableGrassWindSpringBend == other.EnableGrassWindSpringBend &&
			       TreeWindUpperBendRange == other.TreeWindUpperBendRange &&
			       TreeWindMaximumDisplacementPercent == other.TreeWindMaximumDisplacementPercent &&
			       TreeBendModelSensitivity == other.TreeBendModelSensitivity &&
			       TreeLeafModelSensitivity == other.TreeLeafModelSensitivity &&
			       TreeTransientWindInfluence == other.TreeTransientWindInfluence &&
			       TreeLeafTransientWindInfluence == other.TreeLeafTransientWindInfluence &&
			       TreeLeafTransientFlutterMaximum == other.TreeLeafTransientFlutterMaximum &&
			       TreeTransientMaximumBendMultiplier == other.TreeTransientMaximumBendMultiplier &&
			       TrunkWindBendSensitivity == other.TrunkWindBendSensitivity &&
			       TreeLeafBaseWindFlutterGain == other.TreeLeafBaseWindFlutterGain &&
			       EnableAmbientGrassWind == other.EnableAmbientGrassWind &&
			       GrassWindSensitivity == other.GrassWindSensitivity &&
			       GrassWindCompressionToBend == other.GrassWindCompressionToBend &&
			       GrassWindFlutterStrength == other.GrassWindFlutterStrength &&
			       GrassWindFlutterFrequency == other.GrassWindFlutterFrequency &&
			       TreeWindBoundsBase == other.TreeWindBoundsBase &&
			       TreeWindBoundsHeight == other.TreeWindBoundsHeight &&
			       TreeWindTrunkGustInfluence == other.TreeWindTrunkGustInfluence &&
			       TreeLeafGustInfluence == other.TreeLeafGustInfluence &&
			       TreeWindProbeBase.x == other.TreeWindProbeBase.x &&
			       TreeWindProbeBase.y == other.TreeWindProbeBase.y &&
			       TreeWindProbeBase.z == other.TreeWindProbeBase.z &&
			       TreeWindProbeTop.x == other.TreeWindProbeTop.x &&
			       TreeWindProbeTop.y == other.TreeWindProbeTop.y &&
			       TreeWindProbeTop.z == other.TreeWindProbeTop.z &&
			       GrassCanopyHeight == other.GrassCanopyHeight &&
			       ShoreWaveWorldZ == other.ShoreWaveWorldZ &&
			       ShoreWaveScale == other.ShoreWaveScale &&
			       EffectCenterZ == other.EffectCenterZ &&
			       // Features store integers here; as floats some are NaN, which never compares equal.
			       std::memcmp(PerDrawFeatureData, other.PerDrawFeatureData, sizeof(PerDrawFeatureData)) == 0 &&
			       std::ranges::equal(HeightPyramidSlices, other.HeightPyramidSlices);
		}
	};
	static_assert(offsetof(PermutationCB, EnableAmbientGrassWind) == 60);
	static_assert(offsetof(PermutationCB, GrassWindFlutterStrength) == 68);
	static_assert(offsetof(PermutationCB, TreeTransientMaximumBendMultiplier) == 96);
	static_assert(offsetof(PermutationCB, TreeLeafTransientWindInfluence) == 100);
	static_assert(offsetof(PermutationCB, TreeLeafTransientFlutterMaximum) == 104);
	static_assert(offsetof(PermutationCB, TreeWindProbeBase) == 112);
	static_assert(offsetof(PermutationCB, TreeWindProbeTop) == 128);
	static_assert(offsetof(PermutationCB, GrassCanopyHeight) == 144);
	static_assert(offsetof(PermutationCB, ShoreWaveWorldZ) == 148);
	static_assert(offsetof(PermutationCB, ShoreWaveScale) == 152);
	static_assert(offsetof(PermutationCB, EffectCenterZ) == 156);
	static_assert(offsetof(PermutationCB, PerDrawFeatureData) == 160);
	static_assert(offsetof(PermutationCB, HeightPyramidSlices) == 256);
	static_assert(sizeof(PermutationCB) == 272);
	static_assert(sizeof(PermutationCB) % 16 == 0);
	STATIC_ASSERT_ALIGNAS_16(PermutationCB);

	std::unique_ptr<ConstantBuffer> permutationCB;

	struct alignas(16) SharedDataCB
	{
		float4 WaterData[25];
		float4 DirLightDirection;
		float4 DirLightColor;
		float4 SunDirection;
		float4 SunColor;
		float4 MasserDirection;
		float4 MasserColor;
		float4 SecundaDirection;
		float4 SecundaColor;
		float4 CameraData;
		float4 BufferDim;
		float Timer;
		uint FrameCount;
		uint FrameCountAlwaysActive;
		uint InInterior;
		uint HasDirectionalShadows;
		uint InMapMenu;
		uint HideSky;
		float MipBias;
		float WaterSystemHeight;  // TES::GetWaterHeight at eye-0 in camera-relative Z; -NI_INFINITY when no water body found (VR only)
		uint PostWaterComposite;
		uint ResetHistory;
		uint TonemapOwner;
		float4 AmbientSHR;
		float4 AmbientSHG;
		float4 AmbientSHB;
		float4 VRFoveationData0;          // x=center coverage scale, y=feather, z=horizontal scale, w=SSR raymarch mode (0 off, 1 feathered, 2 hard cutoff)
		float4 VRFoveationCenterOffsets;  // xy=left eye center offset, zw=right eye center offset
		float4 HDRData;                   // xyz + menu scene encoding in w — see HDRDisplay::GetSharedDataHDR
		float PreExposure = 1.0f;
		float RcpPreExposure = 1.0f;
		float PreviousPreExposure = 1.0f;
		float PreExposureHistoryRatio = 1.0f;
		float3 WorldEyePosition;  // Eye of the main world view
		uint FirstPersonView;     // The first-person pass is drawing
		float RefractionScale;    // ISRefraction.hlsl heat-shimmer multiplier; 1.0 = unmodified vanilla strength
		float3 pad1;
		WindField::WindTuning WindFieldTuning;
		float4 WindFieldAmbient;  // xyz: selected mean weather velocity, w: accumulated gust travel
		float4 WindFieldPreviousAmbient;
		WindField::Field WindFieldCurrent;
		WindField::Field WindFieldPrevious;
		WindField::Field WindFieldTransition;
		WindField::Field WindFieldPreviousTransition;
		float4 WindFieldTransitionData;  // x/y: current/previous blend, z: gust advection speed in units/s, w: reserved
		float4 WindFieldSpringDebug;     // xy: field minimum, z: field size, w: maximum tilt radians
		std::array<uint32_t, 4> WindFieldActiveCounts;
		std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> WindFieldTransientImpulses;
		std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> WindFieldPreviousTransientImpulses;
	};
	STATIC_ASSERT_ALIGNAS_16(SharedDataCB);
	// Each float4 cbuffer field must start on a 16-byte boundary to match the HLSL SharedData
	// layout — a stray scalar inserted above would silently shift these and corrupt shader reads.
	static_assert(offsetof(SharedDataCB, VRFoveationData0) % 16 == 0);
	static_assert(offsetof(SharedDataCB, VRFoveationCenterOffsets) % 16 == 0);
	static_assert(offsetof(SharedDataCB, HDRData) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WorldEyePosition) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldTuning) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldAmbient) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldPreviousAmbient) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldCurrent) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldPrevious) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldTransition) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldPreviousTransition) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldTransitionData) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldSpringDebug) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldActiveCounts) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldTransientImpulses) % 16 == 0);
	static_assert(offsetof(SharedDataCB, WindFieldPreviousTransientImpulses) % 16 == 0);
	static_assert(sizeof(SharedDataCB) <= D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);

	std::unique_ptr<ConstantBuffer> sharedDataCB;
	std::unique_ptr<ConstantBuffer> featureDataCB;

	PermutationCB permutationData{};
	PermutationCB permutationDataPrevious{};

	Util::FrameChecker frameChecker;
	Util::FrameChecker shaderTrackingFrameChecker;
	uint frameCount = 0;
	uint historyResetFrame = UINT_MAX;
	void RequestHistoryReset() { historyResetFrame = frameCount + 1u; }
	bool ShouldResetHistory() const { return frameCount == historyResetFrame; }
	// Frozen for all views/passes in a frame, including reflection rendering.
	float preExposure = 1.0f;
	float previousPreExposure = 1.0f;
	// Thread-safe mirror of frameCount maintained by the render thread.
	// Off-thread readers (MCP listener, future telemetry) must read this
	// instead of touching frameCount directly to avoid a data race.
	std::atomic<uint32_t> frameCountAtomic{ 0 };

	// Skyrim constants
	float2 screenSize = {};
	D3D_FEATURE_LEVEL featureLevel;

	TracyD3D11Ctx tracyCtx = nullptr;  // Tracy context

	void ClearDisabledFeatures();
	bool SetFeatureDisabled(const std::string& featureName, bool isDisabled);
	/** @brief Clears a saved personal boot choice and uses the resolved preset or default value. */
	bool ResetFeatureBootPreference(const std::string& featureName);
	bool IsFeatureDisabled(const std::string& featureName);
	std::unordered_map<std::string, bool>& GetDisabledFeatures();

	bool useFrameAnnotations = false;

	// --- Utility Methods ---
	/**
	 * @brief Gets the total smoothed draw calls from the global state
	 * @return Total number of draw calls as float
	 */
	float GetTotalSmoothedDrawCalls() const;

	/**
	 * @brief Base helper that iterates through valid shader types (excluding None and Total)
	 * @param callback Function to call for each valid shader type with parameters: (type, typeIndex, classIndex)
	 */
	template <typename Callback>
	static void ForEachValidShaderType(Callback callback)
	{
		for (auto type : magic_enum::enum_values<RE::BSShader::Type>()) {
			if (type == RE::BSShader::Type::None || type == RE::BSShader::Type::Total)
				continue;
			int typeIndex = magic_enum::enum_integer(type);
			int classIndex = typeIndex - 1;
			callback(type, typeIndex, classIndex);
		}
	}

	/**
	 * @brief Iterates through valid shader types with performance metrics
	 * @param callback Function to call for each shader type with parameters: (type, typeIndex, drawCalls, frameTime, percent, costPerCall)
	 */
	template <typename Callback>
	static void ForEachShaderTypeWithMetrics(Callback callback)
	{
		ForEachValidShaderType([&](auto type, int typeIndex, [[maybe_unused]] int classIndex) {
			float drawCalls = static_cast<float>(GetSingleton()->smoothDrawCalls[typeIndex]);
			float frameTime = static_cast<float>(GetSingleton()->smoothFrameTimePerType[typeIndex]);
			float percent = (frameTime > 0.0f && GetSingleton()->smoothFrameTimePerType[magic_enum::enum_integer(RE::BSShader::Type::Total)] > 0.0f) ?
			                    (frameTime / GetSingleton()->smoothFrameTimePerType[magic_enum::enum_integer(RE::BSShader::Type::Total)] * 100.0f) :
			                    0.0f;
			float costPerCall = (drawCalls > 0.0f) ? (frameTime / drawCalls) : 0.0f;
			callback(type, typeIndex, drawCalls, frameTime, percent, costPerCall);
		});
	}

	/**
	 * @brief Iterates through valid shader types with class indices for UI operations
	 * @param callback Function to call for each shader type with parameters: (type, classIndex)
	 */
	template <typename Callback>
	static void ForEachShaderTypeWithIndex(Callback callback)
	{
		ForEachValidShaderType([&](auto type, [[maybe_unused]] int typeIndex, int classIndex) {
			callback(type, classIndex);
		});
	}

	std::unordered_map<std::string, bool> disabledFeatures;
	std::mutex m_mutex;

	inline ~State()
	{
#ifdef TRACY_ENABLE
		if (tracyCtx)
			TracyD3D11Destroy(tracyCtx);
#endif
	}

private:
	Util::FrameChecker sceneTransitionFrame;

	bool DropPresetEdits(const std::string& packId, Feature* onlyFeature, std::span<const std::string_view> keys = {});
	std::unordered_map<std::string, bool> baselineOverlapCache;
	std::uint64_t baselineOverlapCatalogRevision = UINT64_MAX;
	void MarkSettingsSaved(bool captureApplied = false);
	/** @brief Serializes core settings while the caller holds m_mutex. */
	void SaveCoreToJson(json& settings);
	/** @brief Captures core settings without serializing live feature values. */
	json CaptureCoreSettings();
	json BuildSettingsSnapshot(json* live = nullptr);
	std::unordered_map<Feature*, std::unordered_map<std::string, SettingsStatus>> settingsStatus;
	SettingsStatus globalSettingsStatus;
	json savedSettingsSnapshot;
	void CaptureSavedSettingsFields(const json& document);
	std::unordered_map<std::string, std::vector<std::string>> savedFeatureFields;
	bool hasSavedUserSettings = false;
	bool settingsChanged = false;
	std::uint64_t userEditsRevision = 0;
	std::unordered_map<std::string, bool> favoriteFeatures;
	bool SaveFeaturePreference(const json& patch, bool trackInSnapshot = true);
	json defaultSettingsBaseline;
	json featureSettingsBases = json::object();
	json userFeatureEdits = json::object();
	json userEditsCache;
	json userBootPreferences = json::object();
	json baseSettingsInvalidations = json::object();
	json pendingBaseSettingsResets = json::object();
	bool featureResourcesReady = false;
	bool postProcessingFallback = false;
	static SharedDataCB sharedData;
	winrt::com_ptr<ID3DUserDefinedAnnotation> pPerf;
	std::mutex statsMutex;
};
