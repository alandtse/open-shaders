#pragma once

#include "Buffer.h"
#include "LightLimitFix/ShadowCasterManager.h"
#include "LightLimitFix/SunShadowSettings.h"
#include "OverlayFeature.h"
#include "Utils/ClusteredLightData.h"
#include "Utils/LazyShader.h"
#include "Utils/ParticleLightPipeline.h"
#include "Utils/PlacedLightIntensity.h"
#include "Utils/StagingReadbackRing.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>

struct LightLimitFix : OverlayFeature
{
private:
	void DrawLightAttachSettings();
	void DrawParticleLightSettings();
	void DrawPlacedLightSettings();
	void DrawLightStatistics();
	void DrawLightDebugSettings();

	static constexpr uint32_t MAX_LIGHTS = ClusteredLighting::kMaxLights;
	static_assert(MAX_LIGHTS <= 16 * 16 * 4);
	// Per-cluster visible-light cap; sizes the global lightIndexList pool as
	// clusterCount * CLUSTER_MAX_LIGHTS. MUST match MAX_CLUSTER_LIGHTS in the
	// shader-side Common.hlsli or the cull pass can overrun the pool.
	static constexpr uint32_t CLUSTER_MAX_LIGHTS = 128;

public:
	static constexpr float kSoftShadowScaleMax = 2.0f;
	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_limit_fix.name", "Light Limit Fix"); }
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.light_limit_fix.description",
				"Light Limit Fix removes the vanilla game's 4-light limit, allowing unlimited dynamic lights in scenes. "
				"It also extends shadow support to all point and spot lights."),
			{ T("feature.light_limit_fix.key_feature_1", "Removes 4-light limit"),
				T("feature.light_limit_fix.key_feature_2", "Unlimited dynamic lights"),
				T("feature.light_limit_fix.key_feature_3", "Shadow support for point and spot lights"),
				T("feature.light_limit_fix.key_feature_4", "Improved lighting quality"),
				T("feature.light_limit_fix.key_feature_5", "Particle lights from configurable INI") }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	using LightFlags = PointLightFlags::Flags;

	using PositionOpt = ClusteredLighting::PositionOpt;
	using LightData = ClusteredLighting::LightData;

	struct ClusterAABB
	{
		float4 minPoint;
		float4 maxPoint;
	};

	struct alignas(16) LightGrid
	{
		uint offset;
		uint lightCount;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LightGrid);

	struct alignas(16) LightBuildingCB
	{
		float LightsNear;
		float LightsFar;
		uint pad0[2];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightBuildingCB);

	struct alignas(16) LightCullingCB
	{
		uint LightCount;
		uint pad[3];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightCullingCB);

	struct alignas(16) ShadowDemandCB
	{
		float LightsNear;
		float LightsFar;
		float InvLogFarOverNear;
		uint FrameIndex;  ///< 0 = jitter disabled (unjittered centre tap)
		uint ClusterSize[4];
		uint TapCount;  ///< Spatial samples per tile per frame; forced to 1 when FrameIndex == 0.
		uint DebugLit;  ///< Nonzero records each light's best lit tap and its tile.
		uint pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(ShadowDemandCB);

	struct alignas(16) ShadowDepthPyramidCB
	{
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(ShadowDepthPyramidCB);
	// Must match MAX_SHADOW_DEMAND_SLOTS in ShadowDemandCS.hlsl.
	static constexpr uint32_t MAX_SHADOW_DEMAND_SLOTS = 128;

	using PerFrame = ClusteredLighting::PerFrame;

	/** @brief Populates and returns the per-frame constant buffer data for light visualization settings. */
	PerFrame GetCommonBufferData();

	using StrictLightDataCB = ClusteredLighting::StrictLightDataCB;

	StrictLightDataCB strictLightDataTemp;

	ParticleLighting::Pipeline particleLighting;
	std::atomic<uint32_t> clusteredLightCount{ 0 };
	std::atomic<uint32_t> bufferedParticleLightCount{ 0 };

	// JSON-placed light cache (rebuilt per frame); paired with the light runtime metadata.
	Util::PlacedLightIntensity placedIntensity;

	eastl::unique_ptr<ConstantBuffer> strictLightDataCB;

	// Keep raw runtime check for ctor-time default before globals::ReInit().
	int eyeCount = !REL::Module::IsVR() ? 1 : 2;

	// Debug-only visualization state. Lives on the instance rather than in
	// Settings so it can't accidentally persist into a user's config: a
	// shipped JSON with `EnableLightsVisualisation = true` would force every
	// load to compile the heavier LLFDEBUG shader permutation. These reset to
	// off on each session.
	bool EnableLightsVisualisation = false;
	uint LightsVisualisationMode = 0;
	bool previousEnableLightsVisualisation = false;
	bool currentEnableLightsVisualisation = false;

	Util::LazyShader<ID3D11ComputeShader> clusterBuildingCS;
	Util::LazyShader<ID3D11ComputeShader> clusterCullingCS;
	Util::LazyShader<ID3D11ComputeShader> shadowDemandCS;
	Util::LazyShader<ID3D11ComputeShader> shadowDepthPyramidCS;

	eastl::unique_ptr<ConstantBuffer> lightBuildingCB;
	eastl::unique_ptr<ConstantBuffer> lightCullingCB;
	eastl::unique_ptr<ConstantBuffer> shadowDemandCB;
	eastl::unique_ptr<ConstantBuffer> shadowDepthPyramidCB;

	eastl::unique_ptr<Buffer> lights = nullptr;
	eastl::unique_ptr<Buffer> clusters = nullptr;
	eastl::unique_ptr<Buffer> lightIndexList = nullptr;
	eastl::unique_ptr<Buffer> lightGrid = nullptr;

	// Depth extremes from ShadowDepthPyramidCS's exhaustive reduction, used
	// by ShadowDemandCS for an occlusion test. Written then read same-frame.
	eastl::unique_ptr<Buffer> tileDepthRange = nullptr;  // RWStructuredBuffer<float2>[clusterSize.x*clusterSize.y*eyes]
	// GPU-measured per-slot occlusion demand, consumed by DemandSkipEligible
	// to exempt an unseen light's shadow from this frame's redraw.
	eastl::unique_ptr<Buffer> shadowDemand = nullptr;          // RWStructuredBuffer<uint>[MAX_SHADOW_DEMAND_SLOTS], DEFAULT+UAV
	eastl::unique_ptr<Buffer> shadowDemandOverflow = nullptr;  // RWStructuredBuffer<uint>[1], DEFAULT+UAV
	// Per-tile maxima plus the trailing cluster-saturation flag; the max is the
	// magnitude signal a hard skip needs, which the sum conflates away.
	// Per-slot lit blocks follow the saturation flag; match LIT_*_BASE in ShadowDemandCS.hlsl.
	static constexpr uint32_t kShadowDemandLitMaxBase = MAX_SHADOW_DEMAND_SLOTS + 1;
	static constexpr uint32_t kShadowDemandLitReasonBase = kShadowDemandLitMaxBase + MAX_SHADOW_DEMAND_SLOTS;
	static constexpr uint32_t kShadowDemandLitSumBase = kShadowDemandLitReasonBase + MAX_SHADOW_DEMAND_SLOTS;
	static constexpr uint32_t kShadowDemandLitTileBits = 11;
	static constexpr uint32_t kShadowDemandMaxElements = kShadowDemandLitSumBase + MAX_SHADOW_DEMAND_SLOTS;
	eastl::unique_ptr<Buffer> shadowDemandMax = nullptr;  // RWStructuredBuffer<uint>[kShadowDemandMaxElements], DEFAULT+UAV
	// Spatial taps per tile per frame. Shipped at 1: more taps made the demand
	// signal more sensitive to a flame's own flicker, worsening false skips --
	// don't raise without new evidence. Must be a power of two in {1,2,4,8}:
	// the jitter hash cycle (ShadowDemandCS.hlsl) advances every 8 taps.
	static constexpr uint32_t kDemandTapCount = 1;
	static constexpr uint32_t kShadowDemandRingSize = 3;
	// Each slot holds the demand and max buffers, read together, and the TapCount dispatched with them --
	// a live devbench override change mid-flight can't normalize with the wrong divisor.
	Util::StagingReadbackRing<ID3D11Buffer, kShadowDemandRingSize, uint32_t, 2> shadowDemandReadback;
	uint64_t shadowDemandFrameCounter = 0;
	// Asymmetric EMA: instant attack, slow decay (a symmetric EMA stacks readback
	// lag into visible lag after a camera turn). A slot with no reading yet must
	// be treated as high demand, not 0.
	std::array<float, MAX_SHADOW_DEMAND_SLOTS> shadowDemandEMA{};
	bool shadowDemandEMAInitialized = false;
	uint64_t shadowDemandLastLogFrame = 0;

	// Unlike the EMA: raw last-drained reading, no temporal filter -- the streak
	// filter needs each sample distinct (hence the serial) and needs to detect stalls.
	std::array<uint32_t, MAX_SHADOW_DEMAND_SLOTS> shadowDemandMaxLatest{};
	std::array<uint32_t, MAX_SHADOW_DEMAND_SLOTS> shadowDemandLitLatest{};
	std::array<uint32_t, MAX_SHADOW_DEMAND_SLOTS> shadowDemandLitTile{};
	std::array<uint32_t, MAX_SHADOW_DEMAND_SLOTS> shadowDemandLitReason{};
	std::array<uint32_t, MAX_SHADOW_DEMAND_SLOTS> shadowDemandLitSum{};
	bool shadowDemandClusterSaturated = false;
	uint32_t shadowDemandSampleSerial = 0;
	uint64_t shadowDemandLastDrainFrame = 0;
	// kDemandStaleFrames is a frame count, so a faster frame rate can push
	// every drain past it and silently report a null result.
	uint32_t shadowDemandDrainLagMin = UINT32_MAX;
	uint32_t shadowDemandDrainLagMax = 0;
	uint64_t shadowDemandDrainLagSum = 0;
	uint64_t shadowDemandDrainCount = 0;

	// Debug-only, mirrors EnableLightsVisualisation: lives on the instance, not
	// Settings, so it never persists into a shipped JSON or taxes every load.
	bool ShadowDemandInstrumentation = false;

	/** @brief Dispatches the Phase-0 shadow-demand instrumentation pass and, on
	 *  a readback-ready frame, updates the CPU-side EMA and logs its distribution. */
	void UpdateShadowDemand();

	std::uint32_t lightCount = 0;
	/// Larger lights fill a room rather than burn in one spot. Pillars and walls would cast their contact shadows, which
	/// come and go as the caster crosses the edge of the screen. A forge has 512.
	static constexpr float CONTACT_MAX_LIGHT_RADIUS = 768.0f;
	struct ContactLight
	{
		float3 position;  ///< Relative to eyePositionCached[0]; the rest position of a flickering light
		float radius;     ///< At rest, without flicker
		float intensity;  ///< At rest, without flicker
	};
	struct AverageFade
	{
		float fade;
		bool seen;  ///< This frame
	};
	eastl::hash_map<const RE::NiLight*, AverageFade> contactLightFades;
	std::vector<ContactLight> contactLights;  ///< This frame's lights flagged LightFlags::ContactShadow.
	/** @brief Factor from a light's current brightness to its average over the last seconds, which evens out flicker. Call once per frame and light. */
	float GetFlickerRestScale(const RE::NiLight* a_niLight, float a_fade);
	/** @brief Flags a light that casts local contact shadows and adds it to contactLights. */
	void AddContactLight(LightData& a_light, RE::BSLight* a_bsLight, RE::NiLight* a_niLight);
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached[2]{};
	float viewPlanes[2][6][4]{};  ///< This frame's for each eye, relative to it.
	/** @brief Whether a sphere reaches into the view of any eye. Its position is relative to eyePositionCached[0]. */
	bool IsInView(const float3& a_position, float a_radius) const;
	bool wasEmpty = false;
	bool wasWorld = false;
	bool wasFirstPerson = false;
	RE::NiPoint3 previousWorldEyePosition{};
	int previousRoomIndex = -1;

	Util::FrameChecker frameChecker;

	// Point/spot shadow resources (t102, t103 -- t100/t101 reserved for Grass Collision)
	// shadowLights is lazily allocated in CopyShadowLightData() since shadowMapSlots
	// is not known until Deferred::SetupResources() runs (after Feature::SetupResources()).
	Buffer* shadowLights = nullptr;
	uint32_t shadowLightsCapacity = 0;

	// Per-frame shadow accounting (displayed in DrawSettings Statistics tree).
	uint32_t shadowLightCount = 0;            // distinct lights processed (including dropped)
	uint32_t shadowUnshadowedLightCount = 0;  // lights that exceeded slot capacity

	/// Generate a text legend mapping each shadow-map slot index to its golden-ratio hue
	/// and light type.  Used for RenderDoc capture comments when mode 8 is active.
	std::string BuildShadowSlotColorLegend() const;

	/** @brief Creates GPU buffers, compute shaders, and constant buffers for clustered lighting. */
	virtual void SetupResources() override;
	/** @brief Compiles (or re-lazily-compiles) the clustering and shadow-demand compute shaders. */
	void CompileComputeShaders();
	virtual void Reset() override;
	virtual void OnSceneTransitionReset(bool opening) override;
	virtual bool WantsRenderPassSkipHook() const override { return true; }
	/** @copydoc Feature::ShouldSkipRenderPass */
	virtual bool ShouldSkipRenderPass(const RE::BSRenderPass* a_pass) override;
	/** @copydoc Feature::RegisterUxActions */
	virtual void RegisterUxActions() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Live particle/clustered light counts, for devbench's openshaders.feature action=diagnostics. */
	virtual json GetDiagnostics() override;

	/** @brief Exposes ShadowDemandInstrumentation for devbench's openshaders.feature action=runtimeGet/runtimeSet. */
	virtual json GetRuntimeFlags() override;
	virtual bool SetRuntimeFlag(std::string_view name, bool value) override;

	/** @brief Draws the ImGui settings UI for light limit fix configuration and debug visualization. */
	virtual void DrawSettings() override;
	/** @brief Hub view: the raw caster-cull sliders only -- presets live in
	 *  DrawPerformancePresets so they stay visible outside Advanced. Empty
	 *  when Shadow Limit Fix is off -- nothing to tune. */
	void DrawPerformanceSettings() override;
	/** @brief Hub view: draws an indented "Shadow Limit Fix" subsection link (the feature
	 *  is otherwise labeled by its real display name, matching every other hub entry)
	 *  and a disabled-state note. The hub's own preset row already applies the profile
	 *  to this feature via ApplyPerformanceProfile, so no buttons are duplicated here. */
	void DrawPerformancePresets() override;
	/** @brief Section header is this feature's real display name (matching every
	 *  other hub entry); the Shadow Limit Fix naming lives in the subsection
	 *  DrawPerformancePresets draws underneath it, not in this top-level label. */
	std::string GetPerformanceSectionLabel() override { return GetDisplayName(); }
	int GetPerformanceOrder() const override { return 25; }
	/** @brief Maps the hub profile onto the same Caster Cull + Light Impact Floor
	 *  presets DrawImpactCullControls' own Quality/Balanced/Performance buttons use. */
	void ApplyPerformanceProfile(PerfProfile profile) override;
	bool MatchesPerformanceProfile(PerfProfile profile) const override;
	/** @brief Draws the debug overlay warning when light visualization is enabled. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the debug overlay should be displayed. */
	virtual bool IsOverlayVisible() const override
	{
		return EnableLightsVisualisation || settings.ShowShadowOverlay ||
		       ShadowCasterManager::HasSuppressedLights() || ShadowCasterManager::HasAnyOverrides();
	}

	/** @brief Installs shader setup geometry hooks and the inverse-square light creation and luminance hooks. */
	virtual void PostPostLoad() override;
	/** @brief Unlocks the vanilla magic light limit on data load. */
	virtual void DataLoaded() override;
	/** @brief Recompiles the cluster building and culling compute shaders. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Sets the world-space position of a light relative to the cached eye position.
	 * @param a_light The light data struct to update.
	 * @param a_initialPosition The light's world-space position.
	 * @param a_cached Whether to use the cached eye position or recompute it.
	 */
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached = true);

	/** @brief Gathers all active scene lights and uploads them to the GPU light buffer. */
	void UpdateLights();
	std::array<ID3D11ShaderResourceView*, 3> GetClusterViews() const;
	/** @brief Rebuilds the light cluster structure and performs GPU light culling. */
	void UpdateStructure();
	/** @brief Sizes the light grid for this frame's render resolution. */
	void UpdateClusterSize();
	virtual void EarlyPrepass() override;

	/** @brief Runs the light update and binds clustered light SRVs for the frame. */
	virtual void Prepass() override;
	void CopyShadowLightData();
	/** @brief Binds this frame's point and spot light shadow data (t102-t104) to the compute stage; false when there is none to sample. */
	bool BindShadowResourcesCS() const;
	/** @brief Unbinds the compute-stage slots bound by BindShadowResourcesCS. */
	void UnbindShadowResourcesCS() const;

	// Shadow rendering helpers (implemented in LightLimitFix/ShadowRenderer.cpp)

	/**
	 * @brief Checks whether a BSLight is valid (non-null and not hidden).
	 */
	static inline bool IsValidLight(RE::BSLight* a_light);
	/**
	 * @brief Checks whether a BSLight is a global (non-portal-strict) light.
	 * @param a_light The light to check.
	 * @return True if the light is global and not restricted to a portal.
	 */
	static inline bool IsGlobalLight(RE::BSLight* a_light);

	/** @brief The fade at or below which the engine detaches a light, lower for inverse-square lights once PatchMinimumFade applied. */
	static float GetMinimumFade(const RE::BSLight* a_light);
	/** @brief The factor a light's rendered brightness is over its raw fade: ISLMath::InverseSquareFadeScale for an inverse-square point light, else 1. */
	static float GetRenderedFadeScale(const RE::BSLight* a_light);

	struct Settings : ParticleLighting::Settings, Util::PlacedLightSettings
	{
		/// Show the shadow caster overlay (suppression / debug-override table)
		/// independently of the visualization mode and suppression state.
		/// Without this, the overlay only appeared when a light was suppressed
		/// or visualisation was active — making it hard to access the overlay's
		/// debug controls (cycle button, solo, hover-pulse) in the default state.
		bool ShowShadowOverlay = false;

		// Shadow caster scheduling (ShadowCasterManager)
		ShadowCasterManager::Settings ShadowSettings;

		/// Hair takes the directional shadow the deferred pass computed instead of the engine's cheaper forward lookup, so it is lit by the sun like the rest of the scene.
		bool SunLitHair = true;

		/// Widens a point light's shadow edge with the distance between caster and receiver, sized by the light's own size; 0 keeps every edge hard.
		float SoftShadowScale = 0.0f;

		LightLimitFixSunShadows::Settings SunShadows;

		// Light attach gate: skips the engine's per-frame attach walk for unchanged dynamic lights.
		bool SkipRedundantLightAttach = true;
		int LightAttachRefreshFrames = 60;
	};

	uint clusterSize[3] = { 16 };

	Settings settings;

	/** @brief Pre-geometry setup: initializes strict light data and determines the room index for the pass. */
	void BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass);

	/** @brief Collects portal-strict point lights from the render pass into the strict light constant buffer. */
	void BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass);

	/** @brief Post-geometry setup: uploads the strict light constant buffer to the GPU if changed. */
	void BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass);

	eastl::hash_map<RE::NiNode*, uint8_t> roomNodes;

	/** @brief Contains vtable hooks for BSLightingShader, BSEffectShader, and BSWaterShader geometry setup. */
	struct Hooks
	{
		struct AIProcess_CalculateLightValue_GetLuminance
		{
			static float thunk(RE::ShadowSceneNode* shadowSceneNode,
				RE::NiPoint3& targetPosition,
				int& numHits,
				float& sunLightLevel,
				float& lightLevel,
				RE::NiLight& refLight,
				int32_t shadowBitMask);
			static inline REL::Relocation<decltype(thunk)> func;
		};
	};

	virtual bool SupportsVR() override { return true; };
	virtual bool IsCore() const override { return true; }

	/**
	 * @brief Calculates the effective radius of an inverse-square light based on its intensity and cutoff.
	 * @param intensity The light's intensity value.
	 * @param shadowCaster Whether the light casts shadows (uses a tighter cutoff).
	 * @param cutoffOverride Per-light cutoff override from the light form data.
	 * @param size The physical size of the light source.
	 * @return The computed light radius in game units.
	 */
	static float CalculateRadius(float intensity, bool shadowCaster, float cutoffOverride, float size);

	/**
	 * @brief Builds the LightData for a light from its runtime data, applying inverse-square parameters when flagged.
	 * @param bsLight The game's BSLight instance.
	 * @param niLight The underlying NiLight with runtime extension data.
	 * @return The populated LightData.
	 */
	LightData ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight) const;

	/**
	 * @brief Computes the inverse-square attenuation at a given distance with smooth fade-out.
	 * @param distance Distance from the light source.
	 * @param radius The effective light radius.
	 * @param size The physical size of the light source.
	 * @return The attenuation factor in [0, 1].
	 */
	static float GetAttenuation(float distance, float radius, float size);

	/** @brief Hook that intercepts point light creation to inject inverse-square light extension data. */
	struct CreatePointLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that overrides BSLight luminance calculation to use inverse-square attenuation. */
	struct BSLight_GetLuminance
	{
		static float thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Makes the engine's minimum fade for attaching a light account for ISLMath::InverseSquareFadeScale. */
	static void PatchMinimumFade();
	static inline bool minimumFadePatched = false;
};
