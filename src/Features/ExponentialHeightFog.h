#pragma once

#include "Buffer.h"
#include "Utils/LazyShader.h"

struct ExponentialHeightFog : Feature
{
private:
	/** @brief Returns whether another pipeline or the flat map owns fog. */
	bool IsSuppressed() const;

	static constexpr std::string_view MOD_ID = "180146";

public:
	static constexpr float kMaxMistDriftSpeed = 2000.0f;
	/** @brief Initial pattern angle (radians), the heading of the manual drift direction (0.8, 0.6). */
	static constexpr double kMistInitialShapeAngle = 0.6435011088;

	virtual bool SupportsVR() override { return true; };
	virtual inline std::string GetName() override { return "Exponential Height Fog"; }
	virtual std::string GetDisplayName() override { return T("feature.exponential_height_fog.name", "Exponential Height Fog"); }
	virtual inline std::string GetShortName() override { return "ExponentialHeightFog"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }

	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.exponential_height_fog.description", "Exponential Height Fog adds a realistic fog effect that thins with height, enhancing atmospheric depth and immersion in the game environment."),
			{ T("feature.exponential_height_fog.key_feature_1", "Added exponential height fog effect"),
				T("feature.exponential_height_fog.key_feature_2", "Adapted to vanilla fog settings"),
				T("feature.exponential_height_fog.key_feature_3", "Creates atmospheric depth") } };
	};

	virtual inline std::string_view GetShaderDefineName() override { return "EXP_HEIGHT_FOG"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Draws the ImGui settings UI for fog parameters and volumetric fog options. */
	virtual void DrawSettings() override;
	/** @brief Creates samplers and the volumetric fog constant buffer. */
	virtual void SetupResources() override;
	/** @brief Releases all cached volumetric fog compute shaders so they can be recompiled. */
	virtual void ClearShaderCache() override;
	/**
	 * @brief Runs the volumetric fog pipeline: material setup, conservative depth,
	 * light scattering, and front-to-back integration.
	 */
	virtual void Prepass() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	struct alignas(16) Settings
	{
		uint enabled = 0;
		uint useDynamicCubemaps = 1;
		float startDistance = 0.0f;
		float fogHeight = 0.0f;
		float fogHeightFalloff = 0.2f;
		float fogDensity = 0.005f;
		float fogHeight2 = 0.0f;
		float fogHeightFalloff2 = 0.2f;
		float fogDensity2 = 0.0f;
		float directionalInscatteringMultiplier = 1.0f;
		float directionalInscatteringAnisotropy = 0.2f;
		uint useSkyIBL = 1;
		float4 inscatteringTint = { 1.0f, 1.0f, 1.0f, 1.0f };
		float cubemapMipLevel = 8.0f;
		float sunlightAttenuationAmount = 1.0f;
		uint respectVanillaFogFade = 1;
		uint disableVanillaFog = 1;
		float4 fogInscatteringColor = { 0.0f, 0.0f, 0.0f, 1.0f };
		float originalFogColorAmount = 0.0f;
		uint volumetricFogEnabled = 0;
		float volumetricFogStartDistance = 0.0f;
		float volumetricFogNearFadeInDistance = 1000.0f;
		float4 volumetricFogAlbedo = { 1.0f, 1.0f, 1.0f, 1.0f };
		float4 volumetricFogEmissive = { 0.0f, 0.0f, 0.0f, 0.0f };
		float volumetricDirectionalScatteringIntensity = 1.0f;
		float volumetricSkyLightingIntensity = 1.0f;
		float volumetricFogScatteringDistribution = 0.2f;
		float volumetricFogExtinctionScale = 1.0f;
		float volumetricLocalLightScatteringIntensity = 1.0f;
		uint useVanillaFogSettings = 0;
		float vanillaFogMaxOpacity = 1.0f;
		float vanillaFogDensity = 0.0f;
		float vanillaFogNear = 0.0f;
		float vanillaFogFar = 40960.0f;
		float vanillaFogPower = 1.0f;
		float vanillaFogStrength = 1.25f;
		float4 volumetricFogGridZ = {};  // xy = depth scale and offset of the near fog grid, zw = of the far grid
		float4 vanillaFogNearColor = {};
		float4 vanillaFogFarColor = {};
		float fogLightingInfluence = 0.35f;
		float distanceHazeMaxOpacity = 0.0f;
		float distanceHazeStartDistance = 15000.0f;
		float distanceHazeFadeDistance = 60000.0f;
		float volumetricFogNoiseScale = 0.0f;  // noise frequency per unit; 0 = disabled
		float volumetricFogNoiseThreshold = 0.5f;
		float2 pad3 = {};
		float3 volumetricFogNoiseVelocity = { 0.0f, 0.0f, 0.0f };
		uint volumetricFogNoiseType = 0;  // 0 = hash value noise, 1 = PCG value noise with a quintic fade
		uint mistsEnabled = 0;
		float mistStrength = 0.1f;
		float mistRange = 8192.0f;
		float mistSize = 4096.0f;
		float mistDriftSpeed = 1000.0f;
		uint mistFollowWind = 1;
		float mistWindMultiplier = 1.0f;
		float pad5 = 0.0f;
		float4 originalFogColorOverride = { 1.0f, 1.0f, 1.0f, 0.0f };  // rgb = replaces the weather fog colour, a = blend amount
	} settings;
	STATIC_ASSERT_ALIGNAS_16(Settings);
	static_assert(offsetof(Settings, vanillaFogNearColor) == 208);
	static_assert(offsetof(Settings, fogLightingInfluence) == 240);
	static_assert(offsetof(Settings, distanceHazeMaxOpacity) == 244);
	static_assert(offsetof(Settings, volumetricFogNoiseVelocity) == 272);
	static_assert(offsetof(Settings, mistsEnabled) == 288);
	static_assert(offsetof(Settings, mistDriftSpeed) == 304);
	static_assert(offsetof(Settings, originalFogColorOverride) == 320);
	static_assert(sizeof(Settings) == 336);

	/** @brief Supplies weather colors and derives density and start distance when following vanilla fog. */
	Settings GetCommonBufferData() const;
	/** @brief Reports whether height fog contributes in the current scene. */
	bool IsActive() const { return loaded && settings.enabled && !IsSuppressed() && !IsHiddenInWorldMap(); }
	/** @brief Binds the integrated light scattering textures at t19/t22, or null unless this frame's prepass completed them. */
	void BindIntegratedLightScattering();

private:
	void DrawGeneralSettings();
	void DrawMistSettings();
	void DrawVolumetricSettings();

	Settings previousFogSettings = {};
	std::array<float, 3> previousDepthRange = {};
	double previousMistTime = 0.0;
	double mistDriftDistance = 0.0;
	std::array<double, 2> mistDriftOffset = {};
	std::array<double, 2> mistDriftVelocity = {};
	std::array<double, 2> mistShapeAnimation = { kMistInitialShapeAngle, 0.0 };
	uint32_t lastMistAnimationFrame = UINT32_MAX;
	/** @brief Skips drawing height fog while the world map is open; CPU-side, not part of Settings. */
	static constexpr bool kDefaultDisableInWorldMap = true;  // Weather fog over map-camera distances hides the map.
	bool disableInWorldMap = kDefaultDisableInWorldMap;

	struct VolumetricFogCB
	{
		DirectX::XMUINT4 gridSizeAndFlags = {};
		float4 invGridSizeAndNearFade = {};
		float4 gridZParams = {};
		float4x4 clipToWorld[2] = {};
		float4 frameJitterOffsets[16] = {};
		float4 historyParameters = {};  // x = near weight, y = miss sample count, z = far weight, w = unused
		float4 jitterParameters = {};   // x = LightScatteringSampleJitterMultiplier, y = StateFrameIndexMod8, zw = mist world-space drift
		// The far grid continues from the near grid to the shared local range.
		DirectX::XMUINT4 farGridSizeAndFlags = {};
		float4 farInvGridSizeAndNearFade = {};
		float4 farGridZParams = {};
		float4 farRange = {};  // x = far start depth, y = far end depth, zw = unused
		float4 mistShapeParameters = {};
	};
	STATIC_ASSERT_ALIGNAS_16(VolumetricFogCB);
	static_assert(offsetof(VolumetricFogCB, mistShapeParameters) == 528);
	static_assert(sizeof(VolumetricFogCB) == 544);

	/** @brief Mist drift velocity the animation eases toward: outdoor wind when followed, else the manual direction. */
	std::array<double, 2> GetMistTargetVelocity(const Settings& frameSettings) const;
	/** @brief Turns the pattern toward the drift direction around the player and advances its slow evolution. */
	void AdvanceMistShape(double elapsed);
	void UpdateMistAnimation(const Settings& frameSettings);

	/** @brief The world map is open and the user chose not to draw height fog there. Accumulation is unaffected. */
	bool IsHiddenInWorldMap() const;
	void EnsureVolumetricResources();
	void ReleaseVolumetricResources();
	ID3D11ComputeShader* GetMaterialSetupCS();
	ID3D11ComputeShader* GetFarMaterialSetupCS();
	ID3D11ComputeShader* GetConservativeDepthCS(bool a_groupReduce);
	ID3D11ComputeShader* GetFarConservativeDepthCS(bool a_groupReduce);
	ID3D11ComputeShader* GetLightScatteringCS();
	ID3D11ComputeShader* GetFarLightScatteringCS();
	ID3D11ComputeShader* GetIntegrationCS();
	ID3D11ComputeShader* GetFarIntegrationCS();

	std::unique_ptr<Texture3D> vBufferA;
	std::unique_ptr<Texture3D> vBufferAFar;
	std::unique_ptr<Texture2D> conservativeDepth;
	std::unique_ptr<Texture2D> conservativeDepthHistory;
	std::unique_ptr<Texture2D> conservativeDepthFar;
	std::unique_ptr<Texture2D> conservativeDepthFarHistory;
	std::unique_ptr<Texture3D> lightScattering;
	std::unique_ptr<Texture3D> lightScatteringHistory;
	std::unique_ptr<Texture3D> lightScatteringFar;
	std::unique_ptr<Texture3D> lightScatteringFarHistory;
	std::unique_ptr<Texture3D> integratedLightScattering;
	std::unique_ptr<Texture3D> integratedLightScatteringFar;
	std::unique_ptr<ConstantBuffer> volumetricFogCB;
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11SamplerState> shadowSampler;
	Util::LazyShader<ID3D11ComputeShader> materialSetupCS;
	Util::LazyShader<ID3D11ComputeShader> farMaterialSetupCS;
	Util::LazyShader<ID3D11ComputeShader> conservativeDepthCS;
	Util::LazyShader<ID3D11ComputeShader> farConservativeDepthCS;
	Util::LazyShader<ID3D11ComputeShader> conservativeDepthGroupCS;
	Util::LazyShader<ID3D11ComputeShader> farConservativeDepthGroupCS;
	Util::LazyShader<ID3D11ComputeShader> lightScatteringCS;
	Util::LazyShader<ID3D11ComputeShader> farLightScatteringCS;
	Util::LazyShader<ID3D11ComputeShader> integrationCS;
	Util::LazyShader<ID3D11ComputeShader> farIntegrationCS;
	DirectX::XMUINT4 currentGridSize = {};
	DirectX::XMUINT4 currentFarGridSize = {};
	bool hasLightScatteringHistory = false;
	std::array<uint, 2> historyColorSpace{};
	bool hasConservativeDepthHistory = false;
	bool hasLightScatteringFarHistory = false;
	bool hasConservativeDepthFarHistory = false;
	uint32_t lastPrepassFrame = UINT32_MAX;
	uint32_t scatteringReadyFrame = UINT32_MAX;
};
