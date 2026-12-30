#pragma once

#include "Bloom.h"
#include "Buffer.h"
#include "Feature.h"
#include "I18n/I18n.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct CSUtility : Feature
{
	static CSUtility* GetSingleton()
	{
		static CSUtility singleton;
		return &singleton;
	}

	virtual inline std::string GetName() override { return "CS Utility"; }
	virtual std::string GetDisplayName() override { return T("feature.cs_utility.name", "OS Utility"); }
	virtual inline std::string GetShortName() override { return "CSUtility"; }
	virtual inline std::string_view GetShaderDefineName() override { return "CS_UTILITY"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_shaderType) override { return a_shaderType == RE::BSShader::Type::Lighting || a_shaderType == RE::BSShader::Type::Water || a_shaderType == RE::BSShader::Type::ImageSpace; }
	virtual bool SupportsVR() override { return true; }
	virtual bool IsCore() const override { return true; }
	virtual bool IsInMenu() const override { return true; }

	virtual inline std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.cs_utility.description", "Core utility controls for shared renderer tuning."),
			{ T("feature.cs_utility.key_feature_1", "Atmosphere brightness control"),
				T("feature.cs_utility.key_feature_2", "Shared lighting multiplier controls"),
				T("feature.cs_utility.key_feature_3", "Separate controls for linear point lights") } };
	}

	struct DepthOfFieldAutoFocusSettings
	{
		float nearDistance = 0.0f;
		float farDistance = 0.0f;
		float nearRange = 0.0f;
		float farRange = 0.0f;
		float nearBlur = 0.0f;
		float farBlur = 0.0f;
		float blurMultiplier = 1.0f;
	};

	struct DepthOfFieldSettings
	{
		float strength = 0.0f;
		float distance = 0.0f;
		float range = 0.0f;
		uint32_t mode = 2;
		bool excludeSky = false;
		bool autoFocus = false;
		DepthOfFieldAutoFocusSettings autoFocusSettings;
		uint32_t blurRadius = 2;
	};

	struct DepthOfFieldOverride
	{
		bool locked = false;
		DepthOfFieldSettings values;
		DepthOfFieldSettings baseline;
	};

	struct WaterSettings
	{
		float brightness = 1.0f;
		float reflectionAmount = 1.0f;
		float refractionAmount = 1.0f;
		float sunSpecularMultiplier = 1.0f;
		float waveAmplitude = 1.0f;
		float fresnelMin = 0.0f;
		float fresnelMax = 1.0f;
		float muddiness = 1.0f;
		float shallowWaterStrength = 0.0f;
		float causticsStrength = 1.0f;
		float causticsTiling = 1.0f;
		float causticsSpeed = 1.0f;
		float causticsDispersion = 1.0f;
		float parallaxStrength = 1.0f;
		int parallaxQuality = 16;
	};

	/** Saturation and gamma adjustments for one color input. */
	struct ColorAdjustment
	{
		float saturation = 1.0f;
		float gammaOffset = 0.0f;
	};
	static_assert(sizeof(ColorAdjustment) == 8);

	struct Settings
	{
		bool useAmbientEffectLighting = true;
		float skyBrightness = 1.0f;
		float cloudBrightness = 1.0f;
		float skySaturation = 1.0f;
		float cloudSaturation = 1.0f;
		float ambientLightMult = 1.0f;
		float directionalLightMult = 1.0f;
		float pointLightMult = 1.0f;
		float linearPointLightMult = 1.0f;
		float spotlightMult = 1.0f;
		float linearSpotlightMult = 1.0f;
		float omnidirectionalBulbMult = 1.0f;
		float linearOmnidirectionalBulbMult = 1.0f;
		float sceneBrightness = 1.0f;
		float fireEffectMult = 1.0f;
		float fireEffectCurve = 1.0f;
		float fireColorPreservation = 0.0f;
		float fireBrightness = 1.0f;
		float fireSaturation = 1.0f;
		float3 fireTint{ 1.0f, 1.0f, 1.0f };
		float emitColorMult = 1.0f;
		float glowmapMult = 1.0f;
		float effectLightingMult = 1.0f;
		float skyGammaOffset = 0.0f;
		float cloudGammaOffset = 0.0f;
		float effectBrightness = 0.75f;
		float skyStaticBrightness = 0.5f;
		float skyStaticTransparency = 0.0f;
		float fogGammaOffset = 0.0f;
		float fogAlphaGammaOffset = 0.0f;
		float fogIntensity = 1.0f;
		float waterGammaOffset = 0.0f;
		float vlGammaOffset = 0.0f;
		float vlIntensity = 1.0f;
		float sunGlareIntensity = 1.0f;
		ColorAdjustment sceneColor;
		ColorAdjustment ambientLightColor;
		ColorAdjustment directionalLightColor;
		ColorAdjustment pointLightColor;
		ColorAdjustment linearPointLightColor;
		ColorAdjustment spotlightColor;
		ColorAdjustment linearSpotlightColor;
		ColorAdjustment omnidirectionalBulbColor;
		ColorAdjustment linearOmnidirectionalBulbColor;
		ColorAdjustment emitColor;
		ColorAdjustment glowmapColor;
		ColorAdjustment effectLightingColor;
		ColorAdjustment effectColor;
		ColorAdjustment skyStaticColor;
		ColorAdjustment sunGlareColor;
		float fogSaturation = 1.0f;
		float vlSaturation = 1.0f;
		WaterSettings water;
		DepthOfFieldOverride sceneDof;
		DepthOfFieldOverride underwaterDof;
		Bloom::PresetSettings bloomEnhancement;
	} settings;

	/** Identifies the utility tab targeted by scoped default restoration. */
	enum class SettingsPage
	{
		Atmosphere,           ///< Sky atmosphere controls.
		Light,                ///< Lighting color controls.
		Water,                ///< Water rendering controls.
		Materials,            ///< Material color controls.
		VanillaDepthOfField,  ///< Vanilla depth-of-field controls.
		VanillaBloom          ///< Vanilla bloom controls.
	};
	/** The visible utility tab whose settings Restore Defaults changes. */
	SettingsPage activeSettingsPage = SettingsPage::Atmosphere;

	struct alignas(16) PerFrameData
	{
		float skyBrightness;
		float ambientLightMult;
		float directionalLightMult;
		float pointLightMult;
		float linearPointLightMult;
		float spotlightMult;
		float linearSpotlightMult;
		float omnidirectionalBulbMult;
		float linearOmnidirectionalBulbMult;
		float waterBrightness;
		float waterReflectionAmount;
		float waterRefractionAmount;
		float waterSunSpecularMultiplier;
		float waterWaveAmplitude;
		float waterFresnelMin;
		float waterFresnelMax;
		float waterMuddiness;
		float emitColorMult;
		float glowmapMult;
		float effectLightingMult;
		float skyGammaOffset;
		float fogGammaOffset;
		float fogAlphaGammaOffset;
		float waterGammaOffset;
		float vlGammaOffset;
		float waterCausticsStrength;
		float waterCausticsTiling;
		float waterCausticsSpeed;
		float waterCausticsDispersion;
		float waterParallaxStrength;
		float skySaturation;
		uint32_t waterParallaxQuality;
		float cloudBrightness;
		float cloudSaturation;
		float cloudGammaOffset;
		float fogIntensity;
		float vlIntensity;
		float sunGlareIntensity;
		uint32_t useAmbientEffectLighting;
		float skyStaticTransparency;
		float effectBrightness;
		float skyStaticBrightness;
		float fogSaturation;
		float vlSaturation;
		ColorAdjustment ambientLightColor;
		ColorAdjustment directionalLightColor;
		ColorAdjustment pointLightColor;
		ColorAdjustment linearPointLightColor;
		ColorAdjustment spotlightColor;
		ColorAdjustment linearSpotlightColor;
		ColorAdjustment omnidirectionalBulbColor;
		ColorAdjustment linearOmnidirectionalBulbColor;
		ColorAdjustment emitColor;
		ColorAdjustment glowmapColor;
		ColorAdjustment effectLightingColor;
		ColorAdjustment effectColor;
		ColorAdjustment skyStaticColor;
		ColorAdjustment sunGlareColor;
		float waterSaturation;
		float waterShallowStrength;
		ColorAdjustment sceneColor;
		float fireEffectMult;
		float fireEffectCurve;
		float fireColorPreservation;
		float fireBrightness;
		float3 fireTint;
		float fireSaturation;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrameData);
	static_assert(sizeof(PerFrameData) == 336);
	static_assert(offsetof(PerFrameData, ambientLightColor) == 176);
	static_assert(offsetof(PerFrameData, waterSaturation) == 288);
	static_assert(offsetof(PerFrameData, sceneColor) == 296);
	static_assert(offsetof(PerFrameData, fireEffectMult) == 304);
	static_assert(offsetof(PerFrameData, fireTint) == 320);

	struct alignas(16) VanillaPointLightData
	{
		uint32_t pointLightFlags[8];
	};
	STATIC_ASSERT_ALIGNAS_16(VanillaPointLightData);
	static_assert(sizeof(VanillaPointLightData) == 32);

	eastl::unique_ptr<ConstantBuffer> vanillaPointLightCB;

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @return true because OS Utility supports restoring the active tab. */
	virtual bool HasScopedDefaultSettings() const override { return true; }
	/** Restores default settings for the active OS Utility tab. */
	virtual void RestoreCurrentPageDefaultSettings() override;
	/** @return true because OS Utility reapplies overrides for the active tab. */
	virtual bool HasScopedOverrideSettings() const override { return true; }
	/** Reapplies override-controlled settings for the active OS Utility tab. */
	virtual bool ReapplyCurrentPageOverrideSettings() override;
	virtual std::vector<std::string> GetCurrentPageSettingKeys() const override;
	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	/** Scales the current weather's effect and sky static colors. */
	virtual void OnWeatherColorsUpdated(RE::Sky* a_sky) override;

	PerFrameData GetCommonBufferData() const;
	void UpdateVanillaPointLightData(RE::BSRenderPass* a_pass, uint32_t a_lightCount);
	void DrawDepthOfFieldSettings();
	/** Draws water tuning controls. */
	void DrawWaterSettings();
	/** Draws atmosphere color controls. */
	void DrawAtmosphereSettings();
	/** Draws light color controls. */
	void DrawLightSettings();
	/** Draws material color controls. */
	void DrawMaterialSettings();
	void DrawVanillaBloomSettings();
	void InstallDepthOfFieldHooks();

	static void SanitizeDepthOfFieldSettings(DepthOfFieldSettings& a_settings);
	static void SanitizeDepthOfFieldOverride(DepthOfFieldOverride& a_override);
	/** Clamps water controls before serialization or GPU upload. */
	static void SanitizeWaterSettings(WaterSettings& a_settings);

	struct Hooks;
};
