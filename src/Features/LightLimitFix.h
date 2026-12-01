#pragma once
#include "../../package/Shaders/Common/NativeLightShadowSlot.hlsli"

#include "Buffer.h"
#include "Features/LightLimitFix/ParticleLights.h"
#include "LightLimitFix/ShadowCasterManager.h"
#include "OverlayFeature.h"
#include "Utils/LazyShader.h"
#include "Utils/PointLightFlags.h"

#include <array>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <memory>
#include <span>

namespace NativeLLF { struct Frame; }

struct LightLimitFix : OverlayFeature
{
private:
	void DrawContactShadowSettings();
	void DrawLightAttachSettings();
	void DrawParticleLightSettings();
	void DrawPlacedLightSettings();
	void DrawLightStatistics();
	void DrawLightDebugSettings();

	static constexpr uint32_t MAX_LIGHTS = 1024;
	static_assert(MAX_LIGHTS <= DX12Native::kLightShadowIndexCapacity);
	static_assert(MAX_LIGHTS <= 16 * 16 * 4);
	// Per-cluster visible-light cap; sizes the global lightIndexList pool as
	// clusterCount * CLUSTER_MAX_LIGHTS. MUST match MAX_CLUSTER_LIGHTS in the
	// shader-side Common.hlsli or the cull pass can overrun the pool.
	static constexpr uint32_t CLUSTER_MAX_LIGHTS = 128;
	eastl::hash_map<RE::BSLight*, RE::NiLight*> effectLightValidationCache;

	/** @brief Queues or culls a candidate particle light pass. Kept out of line so other passes skip its vector register saves. */
	[[msvc::noinline]] bool CheckParticleLightPass(RE::BSRenderPass* a_pass);

public:
	static constexpr float kSoftShadowScaleMax = 2.0f;
	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual std::string GetDisplayName() override;
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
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

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS[2];
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMapIndex = 0;
		uint32_t nativeShadow = DX12Native::kNoLightShadow;
		uint32_t nativeSourceIndex = UINT32_MAX;
		float4 nativeSpot{};  // Unit emitter direction; w = cone projection scale squared (-1 forced point).
	};
	STATIC_ASSERT_ALIGNAS_16(LightData);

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

	struct alignas(16) PerFrame
	{
		uint EnableContactShadows;
		uint ContactShadowMaxSteps;
		float ContactShadowMaxDistance;
		float ContactShadowLength;
		float ContactShadowDepthThickness;
		float ContactShadowMinIntensity;
		uint32_t ShadowMapSlots;  // total shadow map texture-array capacity
		// Removing this shifts ClusterSize off its required 16-byte boundary and the GPU reads
		// the cluster config from the wrong offsets. SharedData::LightLimitFixSettings mirrors it.
		uint SunLitHair;  // 1: the forward hair pass reuses the directional shadow the deferred hair pass stored
		// Cluster config (computed)
		uint ClusterSize[4];
		// Debug (last)
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		uint EnableParticleContactShadows;
		uint ClusteredLightCount;
		float SoftShadowScale;
		uint NativeShadowConfig;
		float NativeShadowDepthTolerance, NativeShadowRelativeTolerance;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);
	// Compile-time size lock catches CPU/GPU cbuffer layout drift. STATIC_ASSERT_ALIGNAS_16
	// only enforces the 16-byte alignment / multiple-of-16 contract that HLSL constant
	// buffers require; it doesn't notice if a field is added, removed, or resized in a
	// way that still happens to land on a 16-byte boundary. The shader-side mirror is
	// SharedData::LightLimitFixSettings in package/Shaders/Common/SharedData.hlsli
	// (embedded in the shared FeatureData cbuffer at b6), and must match this layout
	// field-for-field. Update both sides when the layout changes, then bump this constant.
	static_assert(sizeof(PerFrame) == 80,
		"LightLimitFix::PerFrame layout drifted -- update SharedData::LightLimitFixSettings in package/Shaders/Common/SharedData.hlsli to match, then update this assert.");

	/** @brief Populates and returns the per-frame constant buffer data for light visualization settings. */
	PerFrame GetCommonBufferData();

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;  ///< True world-camera eye for FP shadow projection (w unused).
		LightData StrictLights[15];
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);

	StrictLightDataCB strictLightDataTemp;

	struct CachedParticleLight
	{
		float grey;
		RE::NiPoint3 position;
		float radius;
	};

	struct ParticleLightInfo
	{
		bool billboard;
		RE::BSGeometry* node;
		RE::NiColorA color;
		float radiusMult = 1.0f;
	};

	struct ParticleLightReference
	{
		bool valid = false;
		bool billboard = false;
		// keeps billboard effect-material/emittance tint after detection
		bool applyEffectMaterialTint = true;
		ParticleLights::Config config{};
		bool hasGradientConfig = false;
		ParticleLights::GradientConfig gradientConfig{};
		RE::NiColorA baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
		std::uint64_t configVersion = 0;
	};

	// INI-driven particle-light configs (loaded in PostPostLoad). Lives on the feature
	// rather than in globals since only LightLimitFix code consumes it.
	ParticleLights particleLights;

	eastl::hash_map<RE::BSGeometry*, ParticleLightReference> particleLightsReferences;
	eastl::vector<ParticleLightInfo> queuedParticleLights;
	eastl::vector<ParticleLightInfo> currentParticleLights;
	std::mutex particleLightsQueueMutex;

	// Mirrors currentParticleLights.size()/lightCount, read off the render thread by
	// both the menu stat and GetDiagnostics() (see below).
	std::atomic<uint32_t> particleLightCount{ 0 };
	std::atomic<uint32_t> clusteredLightCount{ 0 };
	/** @brief Particle lights accepted after expansion, clustering, and buffer filtering. */
	std::atomic<uint32_t> bufferedParticleLightCount{ 0 };

	std::shared_mutex cachedParticleLightsMutex;
	eastl::vector<CachedParticleLight> cachedParticleLights;

	// JSON-placed light cache (rebuilt per frame); paired with the light runtime metadata.
	eastl::hash_map<RE::NiLight*, bool> jsonPlacedLightCache;
	Util::FrameChecker jsonPlacedLightCacheFrameChecker;

	ConstantBuffer* strictLightDataCB = nullptr;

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

	ConstantBuffer* lightBuildingCB = nullptr;
	ConstantBuffer* lightCullingCB = nullptr;
	ConstantBuffer* shadowDemandCB = nullptr;
	ConstantBuffer* shadowDepthPyramidCB = nullptr;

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
	eastl::unique_ptr<Buffer> shadowDemandStaging[kShadowDemandRingSize]{};
	eastl::unique_ptr<Buffer> shadowDemandMaxStaging[kShadowDemandRingSize]{};
	// Idle = safe to CopyResource into; Pending = a Map attempt is outstanding
	// (DO_NOT_WAIT, never a poll loop) -- don't overwrite until back to Idle.
	enum class ShadowDemandRingState
	{
		Idle,
		Pending
	};
	ShadowDemandRingState shadowDemandRingState[kShadowDemandRingSize]{};
	uint64_t shadowDemandRingWriteFrame[kShadowDemandRingSize]{};
	// Dispatched TapCount for this ring slot, read back at drain time -- a live
	// devbench override change mid-flight can't normalize with the wrong divisor.
	uint32_t shadowDemandRingTapCount[kShadowDemandRingSize]{};
	uint32_t shadowDemandRingCursor = 0;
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
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached[2]{};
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
	 * @brief Calculates the distance from the camera to a light for culling purposes.
	 * @param a_lightPosition World-space position of the light.
	 * @param a_radius The light's effective radius.
	 * @return The effective distance for sorting/culling.
	 */
	float CalculateLightDistance(float3 a_lightPosition, float a_radius);
	void AddCachedParticleLights(eastl::vector<LightData>& lightsData, LightLimitFix::LightData& light);

	/**
	 * @brief Sets the world-space position of a light relative to the cached eye position.
	 * @param a_light The light data struct to update.
	 * @param a_initialPosition The light's world-space position.
	 * @param a_cached Whether to use the cached eye position or recompute it.
	 */
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached = true);
	void RefreshJsonPlacedLightCacheFrame();
	bool IsJsonPlacedLight(RE::BSLight* a_bsLight, RE::NiLight* a_niLight);
	void ApplyJsonPlacedLightIntensityScale(
		LightData& a_light,
		RE::BSLight* a_bsLight,
		RE::NiLight* a_niLight,
		bool a_isPortalStrict,
		bool a_isInterior);

	/** @brief Gathers all active scene lights and uploads them to the GPU light buffer. */
	void UpdateLights();
	/** @brief DX11 transport for the boot-selected NativeLLF producer. */
	std::shared_ptr<const NativeLLF::Frame> PrepareNativeLightFrame(uint32_t frame);
	LightData BuildNativeLightData(RE::BSLight* source, bool portalStrict, bool authoredShadow, uint32_t slot, bool slotValid);
	void UploadLightInventory(std::span<const LightData> inventory);
	/** @brief Rebuilds the light cluster structure and performs GPU light culling. */
	void UpdateStructure();
	virtual void EarlyPrepass() override;

	/** @brief Runs the light update and binds clustered light SRVs for the frame. */
	virtual void Prepass() override;
	void CopyShadowLightData();
	/** @brief Binds this frame's point and spot light shadow data (t102-t104) to the compute stage; false when there is none to sample. */
	bool BindShadowResourcesCS() const;
	/** @brief Unbinds the compute-stage slots bound by BindShadowResourcesCS. */
	void UnbindShadowResourcesCS() const;

	// Shadow rendering helpers (implemented in LightLimitFix/ShadowRenderer.cpp)

	float CalculateLuminance(CachedParticleLight& light, RE::NiPoint3& point);
	void AddParticleLightLuminance(RE::NiPoint3& targetPosition, int& numHits, float& lightLevel);

	ParticleLightReference GetParticleLightConfigs(RE::BSRenderPass* a_pass);
	bool AddParticleLight(RE::BSRenderPass* a_pass, ParticleLightReference a_reference);
	bool CheckParticleLights(RE::BSRenderPass* a_pass, uint32_t a_technique);
	void ProcessQueuedParticleLights(eastl::vector<LightData>& lightsData);

	/** @brief Adjusts the saturation of an RGB color value. */
	static inline float3 Saturation(float3 color, float saturation)
	{
		const float grey = color.Dot(float3(0.3f, 0.59f, 0.11f));
		color.x = std::max(std::lerp(grey, color.x, saturation), 0.0f);
		color.y = std::max(std::lerp(grey, color.y, saturation), 0.0f);
		color.z = std::max(std::lerp(grey, color.z, saturation), 0.0f);
		return color;
	}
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

	struct Settings
	{
		bool EnableContactShadows = false;
		// Max raymarch steps at zero depth; linearly ramps to 0 at MaxDistance.
		uint ContactShadowMaxSteps = 4;
		// View-space depth at which contact shadows fade fully off.
		float ContactShadowMaxDistance = 1024.0f;
		// Ray length toward each light in view-space units; grows with depth so the shadow
		// keeps its screen-space size.
		float ContactShadowLength = 8.0f;
		// Assumed view-space thickness of a surface; a ray passing further behind one goes
		// around it.
		float ContactShadowDepthThickness = 16.0f;
		// Skip contact shadows for CLUSTERED lights whose normalized distance falloff
		// (1 - (lightDist/radius)^2) at the pixel is below this threshold. Strict
		// lights always raymarch. 0 = never skip; 1 = always skip.
		float ContactShadowMinIntensity = 0.25f;

		/// Show the shadow caster overlay (suppression / debug-override table)
		/// independently of the visualization mode and suppression state.
		/// Without this, the overlay only appeared when a light was suppressed
		/// or visualisation was active — making it hard to access the overlay's
		/// debug controls (cycle button, solo, hover-pulse) in the default state.
		bool ShowShadowOverlay = false;

		// Shadow caster scheduling (ShadowCasterManager)
		ShadowCasterManager::Settings ShadowSettings;

		bool EnableParticleContactShadows = false;

		/// Hair takes the directional shadow the deferred pass computed instead of the engine's cheaper forward lookup, so it is lit by the sun like the rest of the scene.
		bool SunLitHair = true;

		/// Widens a point light's shadow edge with the distance between caster and receiver, sized by the light's own size; 0 keeps every edge hard.
		float SoftShadowScale = 0.0f;

		// Particle Lights.
		bool EnableParticleLights = true;
		bool EnableParticleLightsCulling = true;
		bool EnableParticleLightsDetection = true;
		bool EnableParticleLightsOptimization = true;
		float ParticleLightsSaturation = 1.0f;
		float ParticleBrightness = 1.0f;
		float ParticleRadius = 1.0f;
		float BillboardBrightness = 1.0f;
		float BillboardRadius = 1.0f;
		float ParticleClusterThreshold = 32.0f;
		int MaxParticlesPerEmitter = 256;
		float MaxParticleDistance = 6000.0f;

		// JSON-placed light intensity (uses the light runtime metadata).
		float JsonPlacedLightIntensity = 1.0f;
		bool JsonPlacedLightsInteriorsOnly = false;
		bool JsonPlacedLightsPortalStrictOnly = false;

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
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSEffectShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSWaterShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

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

		template <int N>
		struct ValidLight
		{
			static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
			{
				return func(a_property, a_light) && (a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using ValidLight1 = ValidLight<1>;
		using ValidLight2 = ValidLight<2>;
		using ValidLight3 = ValidLight<3>;

		static void Install()
		{
			stl::write_thunk_call<AIProcess_CalculateLightValue_GetLuminance>(
				REL::RelocationID(38900, 39946).address() + REL::Relocate(0x1C9, 0x1D3));
			stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
			stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
			stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);

			stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
			stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A, 0x133));
			stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));

			logger::info("[LLF] Installed hooks");
		}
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

private:
	static void SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh);
};

template <>
struct fmt::formatter<LightLimitFix::LightData>
{
	// Presentation format: 'f' - fixed.
	char presentation = 'f';

	// Parses format specifications of the form ['f'].
	constexpr auto parse(format_parse_context& ctx) -> format_parse_context::iterator
	{
		auto it = ctx.begin(), end = ctx.end();
		if (it != end && (*it == 'f'))
			presentation = *it++;

		// Check if reached the end of the range:
		if (it != end && *it != '}')
			throw format_error("invalid format");

		// Return an iterator past the end of the parsed range:
		return it;
	}

	// Formats the point p using the parsed format specification (presentation)
	// stored in this formatter.
	auto format(const LightLimitFix::LightData& l, format_context& ctx) const -> format_context::iterator
	{
		// ctx.out() is an output iterator to write to.
		return fmt::format_to(ctx.out(), "{{address {:x} color {} radius {} posWS {} {}}}",
			reinterpret_cast<uintptr_t>(&l),
			(Vector3)l.color,
			l.radius,
			(Vector3)l.positionWS[0].data, (Vector3)l.positionWS[1].data);
	}
};
