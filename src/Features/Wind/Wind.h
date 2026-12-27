#pragma once

#include "Feature.h"
#include "Features/Wind/Grass/GrassWindState.h"
#include "Features/Wind/Runtime/WindRuntimeState.h"
#include "Features/Wind/Settings/WindSettings.h"
#include "Features/Wind/TransientWindImpulse.h"
#include "Features/Wind/Trees/TreeWindState.h"
#include "Features/Wind/UI/WindUIState.h"
#include "Features/Wind/WindEffects/WindEffect.h"
#include "Features/Wind/WindField.h"
#include "Features/Wind/WindShift.h"
#include "I18n/I18n.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

/** Per-frame contribution Wind makes to State::PermutationCB; see State::UpdatePermutationBuffer. */
struct WindPermutationContribution
{
	float windIntensityOverride;
	uint32_t overrideWindIntensity;
	uint32_t enableGrassWindSpringBend;
	float treeTransientWindInfluenceDefault;
	float treeLeafTransientWindInfluenceDefault;
	float treeLeafTransientFlutterMaximumDefault;
	float treeTransientMaximumBendMultiplierDefault;
	float trunkWindBendSensitivity;
	float treeLeafBaseWindFlutterGain;
	uint32_t enableAmbientGrassWind;
	float grassWindSensitivity;
	float grassWindCompressionToBend;
	float grassWindFlutterStrength;
	float grassWindFlutterFrequency;
};

/** Per-frame contribution Wind makes to State::SharedDataCB; see State::UpdateSharedData. */
struct WindSharedData
{
	WindField::WindTuning tuning;
	float4 ambient;
	float4 previousAmbient;
	WindField::Field current;
	WindField::Field previous;
	WindField::Field transition;
	WindField::Field previousTransition;
	float4 transitionData;
	float4 springDebug;
	std::array<uint32_t, 4> activeCounts;
	std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> transientImpulses;
	std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> previousTransientImpulses;
};

struct Wind : Feature
{
	/** @brief Wind components sampled from an immutable published simulation state. */
	struct PublishedWindSample
	{
		float3 baseVelocity{};
		float3 gustVelocity{};
		float3 transientVelocity{};
		float3 finalVelocity{};
		float3 windExcludingHavokImpulses{};
		float ambientGust{};
		float transientIntensity{};
		uint64_t frameId{};
	};

	/** @brief What the snow and rain emitter offsets follow: the unsmoothed storm shift and the gust at the camera. */
	struct PrecipitationWind
	{
		bool shifts{};              // storm wind shifts are on
		bool gustPush{};            // Precipitation Gust is above 0
		float precipitationGust{};  // Precipitation Gust setting, 0-4
		float shiftAngle{};         // radians from the weather's direction
		float shiftSpeedScale{ 1.0f };
		float2 shiftDirection{ 1.0f, 0.0f };  // unit weather direction turned by shiftAngle
		float weatherSpeed{};                 // 0-1, the weather's wind speed
		float cameraGust{};                   // 0-1 gust at the camera now
	};

	Wind();

	virtual std::string GetName() override { return "Wind"; }
	virtual std::string GetDisplayName() override { return T("feature.wind.name", "Wind"); }
	virtual std::string GetShortName() override { return "Wind"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kFoliage; }
	virtual bool SupportsVR() override { return true; }
	virtual bool IsCore() const override { return true; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.wind.description", "Shared ambient, tree, grass, and transient wind controls."),
			{ T("feature.wind.key_feature_1", "Procedural ambient gust field"),
				T("feature.wind.key_feature_2", "Tree and grass response tuning"),
				T("feature.wind.key_feature_3", "Transient wind impulses") } };
	}

	using Settings = WindSettings;
	using SettingsPage = WindSettingsPage;
	using PerFrameData = WindPerFrameData;
	using GrassWindSpringFieldData = ::GrassWindSpringFieldData;
	using GrassWindSpringData = ::GrassWindSpringData;
	using WindFieldDebugView = ::WindFieldDebugView;
	using RuntimeWindTest = ::RuntimeWindTest;

	enum class TransientWindSourceOwner : uint8_t
	{
		Generic,
		FusRoDah,
		Dragon,
		SpellShout,
		StormCall,
		ProjectileMagic,
		WeaponThrowVR,
		Explosion,
		HeavyImpact,
		ProjectileFlight
	};

	/** @brief Marks whether a transient's triggering event already applies native Havok force. */
	enum class TransientWindPhysics : uint8_t
	{
		Wind,
		Native
	};

	/** Controls which sources survive when the shared pool reaches capacity. */
	enum class TransientWindSourcePriority : uint8_t
	{
		Wingbeat = 10,
		Flight = 20,
		Impact = 40,
		Breath = 50,
		FusRoDah = 60
	};

	struct TransientWindSourceSubmission
	{
		WindField::TransientWindSource source;
		TransientWindSourcePriority priority;
		TransientWindPhysics physics = TransientWindPhysics::Wind;
	};

	using TransientWindSourceObserver = void (*)(const WindField::TransientWindSource&, TransientWindSourceOwner);

	Settings settings;
	WindUIState uiState;
	WindRuntimeState runtimeState;
	GrassWindState grassState;
	TreeWindState treeState;

	// Wind effects live until process exit because their Bethesda event sinks remain registered for that lifetime.
	// ProjectileHookDispatcher observers are removed explicitly by their effect routers.
	std::vector<std::unique_ptr<WindEffect>> windEffects;

	float windFieldFrameTime = 0.0f;
	float windFieldAmbientSpeed = 0.0f;
	float windFieldAdvectionSpeed = 0.0f;
	float windFieldGustTravelDistance = 0.0f;
	float previousWindFieldGustTravelDistance = 0.0f;
	float windFieldTravelDelta = 0.0f;
	float3 ambientWindVelocity = {};
	float3 windFieldSelectedVelocity = {};
	float3 previousWindFieldSelectedVelocity = {};
	WindField::Field windFieldCurrent{};
	WindField::Field previousWindFieldCurrent{};
	WindField::Field windFieldTransition{};
	WindField::Field previousWindFieldTransition{};
	float windFieldTransitionElapsed = 0.0f;
	float windFieldTransitionBlend = 1.0f;
	float previousWindFieldTransitionBlend = 1.0f;
	bool windFieldTransitionActive = false;
	float windFieldSelectedSpeed = 0.0f;
	/** Blended weather storminess, 0-1, before the storm strength setting. */
	float windStorminess = 0.0f;
	bool snapWindStorminess = true;
	/** Blended weather rain and snow, 0-1, and the weather wind speed, 0-1: inputs of the storm wind shifts. */
	float windRain = 0.0f;
	float windSnow = 0.0f;
	float windWeatherSpeed = 0.0f;
	/** Storm wind shift now: raw for snow and rain, smoothed for grass and trees. */
	WindShift::Shift windShiftRaw{};
	WindShift::SmoothedShift windShiftSmoothed{};
	float windCameraGust = 0.0f;
	bool windShiftActive = false;
	bool windFieldHasPreviousSample = false;
	WindField::WindTuning windFieldTuning{};

	/** @copydoc Feature::DrawSettings */
	virtual void DrawSettings() override;
	virtual json GetDiagnostics() override;
	virtual json GetRuntimeFlags() override;
	virtual bool SetRuntimeFlag(std::string_view a_name, bool a_value) override;
	virtual void RegisterUxActions() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual bool HasScopedDefaultSettings() const override { return true; }
	virtual void RestoreCurrentPageDefaultSettings() override;
	virtual bool HasScopedOverrideSettings() const override { return true; }
	virtual bool ReapplyCurrentPageOverrideSettings() override;
	virtual std::vector<std::string> GetCurrentPageSettingKeys() const override;
	virtual bool RestoreCurrentPageSavedSettings() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void PostPostLoad() override;
	/** @brief Opts into shared grass geometry setup. */
	virtual bool WantsGrassMeshHooks() const override { return true; }
	/** @brief Updates and binds the grass spring after engine geometry setup. */
	virtual void OnGrassGeometrySetup(RE::BSGeometry*) override { UpdateGrassWindSpring(); }
	virtual void DataLoaded() override;
	virtual void OnSceneTransitionReset(bool a_opening) override;
	virtual bool WantsRenderPassHook() const override { return true; }
	virtual std::function<void()> OnRenderPassBegin(const RE::BSRenderPass* a_pass) override;
	/** @brief Advances the shared wind field and transient impulses for the current frame. */
	virtual void Reset() override;

	[[nodiscard]] PerFrameData GetCommonBufferData() const;
	[[nodiscard]] WindPermutationContribution GetPermutationContribution() const;
	[[nodiscard]] WindSharedData GetSharedWindData();
	[[nodiscard]] WindField::WindSample SampleWind(const float3& a_worldPosition) const noexcept;
	[[nodiscard]] WindField::WindSample SampleWind(const float3& a_worldPosition,
		const float3& a_windDirection, float a_windSpeed) const noexcept;
	/** @brief Samples a position batch from one published render-thread state. */
	[[nodiscard]] bool SamplePublishedWind(std::span<const float3> a_worldPositions,
		std::span<PublishedWindSample> a_samples) const noexcept;
	/**
	 * @brief Reads the published ambient wind: planar unit direction and speed, before gusts and impulses.
	 * @return false until the first wind state has been published.
	 */
	[[nodiscard]] bool GetPublishedAmbientWind(float2& o_direction, float& o_speed) const noexcept;
	void QueueTransientWindImpulse(const WindField::TransientWindSource& a_impulse);
	/** @brief Sets the observer notified after a transient source is queued; nullptr clears it. */
	void SetTransientWindSourceObserver(TransientWindSourceObserver a_observer) noexcept;
	void QueueTransientWindSource(const WindField::TransientWindSource& a_source,
		TransientWindSourceOwner a_owner, TransientWindSourcePriority a_priority,
		TransientWindPhysics a_physics = TransientWindPhysics::Wind);
	void SetAttachedTransientWindSources(TransientWindSourceOwner a_owner,
		std::span<const TransientWindSourceSubmission> a_sources);
	/** @brief Removes active, pending, and attached sources owned by one producer. */
	void ClearTransientWindSources(TransientWindSourceOwner a_owner);
	/** @brief Unlike ClearTransientWindSources, clears every owner's sources, not just one. */
	void ClearTransientWindImpulses();
	void UpdateWindEffects(float a_frameTime);
	void SetTreeWindTestEnabled(bool a_enabled);
	[[nodiscard]] bool ShouldUseRealWindSpeed() const { return !runtimeState.treeWindTest.enabled && runtimeState.windFieldUseRealSpeed; }
	[[nodiscard]] float GetEffectiveWindOverrideSpeed() const { return runtimeState.treeWindTest.enabled ? runtimeState.treeWindTest.speed : runtimeState.windFieldOverrideSpeed; }
	[[nodiscard]] float GetEffectiveWindGustScale() const { return runtimeState.treeWindTest.enabled ? runtimeState.treeWindTest.gustScale : settings.windFieldGustScale; }
	[[nodiscard]] float GetEffectiveWindGustAmplitude() const { return runtimeState.treeWindTest.enabled ? runtimeState.treeWindTest.gustAmplitude : settings.windFieldGustAmplitude; }
	[[nodiscard]] float GetEffectiveWindGustAdvectionMultiplier() const { return runtimeState.treeWindTest.enabled ? runtimeState.treeWindTest.gustAdvectionMultiplier : settings.windFieldGustAdvectionMultiplier; }
	void UpdateGrassWindSpring(bool a_compute = false);
	/** @brief Advances the grass storm wave time by the vanilla grass wave's own time step; Grass Optimizations calls it once per cull. */
	void AdvanceGrassStormTime(float a_step);
	/** @brief Grass storm wave time now (x) and last frame (y) for a bucket, wrapped for the shader; both 0 until a wave applies. */
	[[nodiscard]] float2 GetGrassStormTimers(float a_timeBase, float a_prevTimeBase, float a_wavePeriod) const;
	/** @brief Shared phase before multiplying by an individual mesh's wave period. */
	[[nodiscard]] float GrassStormPhase(float time) const { return float(time + grassState.vanillaStormTime); }
	/** @brief The published storm shift and camera gust, for the precipitation hooks. */
	[[nodiscard]] PrecipitationWind GetPrecipitationWind() const noexcept;
	/** @brief True for tree meshes handled by the trunk and canopy bend pass. */
	[[nodiscard]] static bool IsTreeBendGeometry(const RE::BSGeometry* geometry);
	/** @brief Advance once and bind the current field to the requested shader stage. */
	void UpdateTreeWindSpring(bool a_compute = false);
	void RecreateGrassWindSpringTextures(uint32_t a_qualityIndex, uint32_t a_textureSize);
	[[nodiscard]] ID3D11ShaderResourceView* GetGrassWindSpringDebugSRV() const;

private:
	bool IsTreeBendRenderPass(const RE::BSRenderPass* a_pass) const;
	/** @brief Offsets the snow or rain emitter this particle pass draws by the storm shift and gust push; the returned callable restores it. */
	std::function<void()> BeginPrecipitationPass(const RE::BSRenderPass* a_pass);
	void UpdateWind();
	void AdvanceWindHistory(float a_frameTime);
	void UpdateWeatherWind();
	void UpdateStormShift();
	void ApplyStormShift(WindField::Field& a_field) const;
	void AdvanceGrassStormPhase();
	void UpdateStorminess(float a_frameTime);
	void UpdateWindField(const float3& a_direction, float a_speed, float a_frameTime);
	void UpdateTransientWindImpulses(float a_frameTime);
	struct ManagedTransientWindSource
	{
		WindField::TransientWindSource source;
		TransientWindSourceOwner owner;
		TransientWindSourcePriority priority;
		uint64_t sequence;
		TransientWindPhysics physics;
	};
	std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> transientWindImpulses{};
	std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> previousTransientWindImpulses{};
	std::array<TransientWindSourceOwner, WindField::kTransientImpulseCapacity> transientWindImpulseOwners{};
	std::array<TransientWindSourceOwner, WindField::kTransientImpulseCapacity> previousTransientWindImpulseOwners{};
	std::array<TransientWindPhysics, WindField::kTransientImpulseCapacity> transientWindImpulsePhysics{};
	std::array<TransientWindPhysics, WindField::kTransientImpulseCapacity> previousTransientWindImpulsePhysics{};
	uint32_t activeTransientWindImpulseCount = 0;
	uint32_t previousActiveTransientWindImpulseCount = 0;
	std::vector<ManagedTransientWindSource> activeTransientWindSources;
	std::vector<ManagedTransientWindSource> pendingTransientWindSources;
	std::vector<ManagedTransientWindSource> attachedTransientWindSources;
	uint64_t transientWindSourceSequence = 0;
	std::mutex transientWindImpulseMutex;
	std::atomic<TransientWindSourceObserver> transientWindSourceObserver{ nullptr };
	struct PublishedWindState
	{
		WindField::WindTuning tuning{};
		PrecipitationWind precipitation{};
		WindField::Field current{};
		WindField::Field transition{};
		float transitionBlend{ 1.0f };
		std::array<WindField::TransientWindSource, WindField::kTransientImpulseCapacity> transients{};
		std::array<TransientWindPhysics, WindField::kTransientImpulseCapacity> transientPhysics{};
		uint32_t transientCount{};
		uint64_t frameId{};
		bool valid{};
	};
	mutable std::shared_mutex publishedWindMutex;
	PublishedWindState publishedWindState{};
	void PublishWindState() noexcept;
	static void SanitizeSettings(Settings& a_settings);
	static void SanitizeGrassWindSettings(Settings& a_settings);
	static uint32_t SanitizeGrassWindSpringTextureSize(uint32_t a_textureSize);
	[[nodiscard]] uint32_t GetTransientFieldMask() const;
	void DrawWindFieldSettings();
	void DrawWindEffectsSettings();
	void SpawnDebugWindEffects();
	void DrawTreeSettings();
	void DrawTreeWindTestSettings();
	void DrawTreeMeshSettings();
	void DrawTreeMeshConflictWarning();
	void DrawTreeGlobalOverrideSettings();
	void DrawTreeMeshRuleControls();
	void DrawTreeMeshRulesTable();
	void ResetGrassWindSettings();
	void DrawGrassTransientSettings();
	void DrawGrassWindSettings();
	void SetupGrassWindResources();
	void SetupTreeWindResources();
	void RecreateTreeWindSpringTextures(uint32_t a_qualityIndex);
};
