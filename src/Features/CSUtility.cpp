#include "CSUtility.h"

#include "Bloom.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "InteriorSun.h"
#include "LinearLighting.h"
#include "PostProcessingMode.h"
#include "UnderwaterDepthOfField.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/MathUtils.h"
#include "Utils/PointLightFlags.h"
#include "Utils/UI.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

#define I18N_KEY_PREFIX "feature.cs_utility."

namespace
{
	constexpr float kSkyBrightnessMin = 0.0f;
	constexpr float kSkyBrightnessMax = 2.0f;
	constexpr float kWeatherBrightnessMin = 0.0f;
	constexpr float kWeatherBrightnessMax = 2.0f;
	constexpr float kSaturationMin = 0.0f;
	constexpr float kSaturationMax = 2.0f;
	constexpr float kSkyStaticTransparencyMin = 0.0f;
	constexpr float kSkyStaticTransparencyMax = 1.0f;
	constexpr float kMultiplierMin = 0.0f;
	constexpr float kMultiplierMax = 5.0f;
	constexpr float kLightingMultiplierMax = 10.0f;
	constexpr float kFireCurveMin = 0.1f;
	constexpr float kFireCurveMax = 8.0f;
	constexpr float kFireBrightnessMax = 4.0f;
	constexpr float kSceneBrightnessMin = 0.25f;
	constexpr float kSceneBrightnessMax = 2.0f;
	constexpr float kGammaOffsetMin = -1.0f;
	constexpr float kGammaOffsetMax = 1.0f;
	constexpr float kSceneAmbientWeight = 0.95f;
	constexpr float kSceneDirectionalWeight = 0.70f;
	constexpr float kScenePointWeight = 0.75f;
	constexpr float kSceneEmissiveWeight = 0.35f;
	constexpr float kSceneEffectWeight = 0.55f;
	constexpr float kSceneGammaWeight = 0.35f;
	constexpr float kSceneSkyGammaWeight = 0.90f;
	constexpr float kSceneFogGammaWeight = 0.75f;
	constexpr float kSceneFogAlphaGammaWeight = 0.50f;
	constexpr float kSceneWaterGammaWeight = 0.75f;
	constexpr float kSceneVolumetricGammaWeight = 0.85f;
	constexpr float kWaterBrightnessMin = 0.0f;
	constexpr float kWaterBrightnessMax = 2.0f;
	constexpr float kWaterAmountMin = 0.0f;
	constexpr float kWaterAmountMax = 2.0f;
	constexpr float kWaterSunSpecularMax = 5.0f;
	constexpr float kWaterFresnelMin = 0.0f;
	constexpr float kWaterFresnelMax = 1.0f;
	constexpr float kShallowWaterStrengthMax = 1.0f;
	constexpr float kWaterCausticsTilingMin = 0.25f;
	constexpr float kWaterCausticsTilingMax = 4.0f;
	constexpr float kWaterCausticsSpeedMax = 3.0f;
	constexpr int kWaterParallaxQualityMin = 4;
	constexpr int kWaterParallaxQualityMax = 64;
	constexpr uint32_t kMaxVanillaPointLights = 7;
	constexpr uint32_t kVanillaPointLightCBRegister = 3;
	constexpr uint32_t kFirstPointLightSceneIndex = 1;

	void SanitizeColorAdjustment(CSUtility::ColorAdjustment& a_settings)
	{
		const CSUtility::ColorAdjustment defaults{};
		a_settings.saturation = Util::ClampFiniteOrDefault(a_settings.saturation, kSaturationMin, kSaturationMax, defaults.saturation);
		a_settings.gammaOffset = Util::ClampFiniteOrDefault(a_settings.gammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.gammaOffset);
	}

	void SanitizeSettings(CSUtility::Settings& a_settings)
	{
		const CSUtility::Settings defaults{};
		a_settings.skyBrightness = Util::ClampFiniteOrDefault(a_settings.skyBrightness, kSkyBrightnessMin, kSkyBrightnessMax, defaults.skyBrightness);
		a_settings.cloudBrightness = Util::ClampFiniteOrDefault(a_settings.cloudBrightness, kSkyBrightnessMin, kSkyBrightnessMax, defaults.cloudBrightness);
		a_settings.skySaturation = Util::ClampFiniteOrDefault(a_settings.skySaturation, kSaturationMin, kSaturationMax, defaults.skySaturation);
		a_settings.cloudSaturation = Util::ClampFiniteOrDefault(a_settings.cloudSaturation, kSaturationMin, kSaturationMax, defaults.cloudSaturation);
		a_settings.ambientLightMult = Util::ClampFiniteOrDefault(a_settings.ambientLightMult, kMultiplierMin, kLightingMultiplierMax, defaults.ambientLightMult);
		a_settings.directionalLightMult = Util::ClampFiniteOrDefault(a_settings.directionalLightMult, kMultiplierMin, kLightingMultiplierMax, defaults.directionalLightMult);
		a_settings.pointLightMult = Util::ClampFiniteOrDefault(a_settings.pointLightMult, kMultiplierMin, kLightingMultiplierMax, defaults.pointLightMult);
		a_settings.linearPointLightMult = Util::ClampFiniteOrDefault(a_settings.linearPointLightMult, kMultiplierMin, kLightingMultiplierMax, defaults.linearPointLightMult);
		a_settings.spotlightMult = Util::ClampFiniteOrDefault(a_settings.spotlightMult, kMultiplierMin, kMultiplierMax, defaults.spotlightMult);
		a_settings.linearSpotlightMult = Util::ClampFiniteOrDefault(a_settings.linearSpotlightMult, kMultiplierMin, kMultiplierMax, defaults.linearSpotlightMult);
		a_settings.omnidirectionalBulbMult = Util::ClampFiniteOrDefault(a_settings.omnidirectionalBulbMult, kMultiplierMin, kMultiplierMax, defaults.omnidirectionalBulbMult);
		a_settings.linearOmnidirectionalBulbMult = Util::ClampFiniteOrDefault(a_settings.linearOmnidirectionalBulbMult, kMultiplierMin, kMultiplierMax, defaults.linearOmnidirectionalBulbMult);
		a_settings.sceneBrightness = Util::ClampFiniteOrDefault(a_settings.sceneBrightness, kSceneBrightnessMin, kSceneBrightnessMax, defaults.sceneBrightness);
		a_settings.fireEffectMult = Util::ClampFiniteOrDefault(a_settings.fireEffectMult, kMultiplierMin, kLightingMultiplierMax, defaults.fireEffectMult);
		a_settings.fireEffectCurve = Util::ClampFiniteOrDefault(a_settings.fireEffectCurve, kFireCurveMin, kFireCurveMax, defaults.fireEffectCurve);
		a_settings.fireColorPreservation = Util::ClampFiniteOrDefault(a_settings.fireColorPreservation, 0.0f, 1.0f, defaults.fireColorPreservation);
		a_settings.fireBrightness = Util::ClampFiniteOrDefault(a_settings.fireBrightness, kMultiplierMin, kFireBrightnessMax, defaults.fireBrightness);
		a_settings.fireSaturation = Util::ClampFiniteOrDefault(a_settings.fireSaturation, kSaturationMin, kSaturationMax, defaults.fireSaturation);
		a_settings.fireTint.x = Util::ClampFiniteOrDefault(a_settings.fireTint.x, 0.0f, 1.0f, defaults.fireTint.x);
		a_settings.fireTint.y = Util::ClampFiniteOrDefault(a_settings.fireTint.y, 0.0f, 1.0f, defaults.fireTint.y);
		a_settings.fireTint.z = Util::ClampFiniteOrDefault(a_settings.fireTint.z, 0.0f, 1.0f, defaults.fireTint.z);
		a_settings.emitColorMult = Util::ClampFiniteOrDefault(a_settings.emitColorMult, kMultiplierMin, kMultiplierMax, defaults.emitColorMult);
		a_settings.glowmapMult = Util::ClampFiniteOrDefault(a_settings.glowmapMult, kMultiplierMin, kMultiplierMax, defaults.glowmapMult);
		a_settings.effectLightingMult = Util::ClampFiniteOrDefault(a_settings.effectLightingMult, kMultiplierMin, kMultiplierMax, defaults.effectLightingMult);
		a_settings.skyGammaOffset = Util::ClampFiniteOrDefault(a_settings.skyGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.skyGammaOffset);
		a_settings.cloudGammaOffset = Util::ClampFiniteOrDefault(a_settings.cloudGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.cloudGammaOffset);
		a_settings.effectBrightness = Util::ClampFiniteOrDefault(a_settings.effectBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, defaults.effectBrightness);
		a_settings.skyStaticBrightness = Util::ClampFiniteOrDefault(a_settings.skyStaticBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, defaults.skyStaticBrightness);
		a_settings.skyStaticTransparency = Util::ClampFiniteOrDefault(a_settings.skyStaticTransparency, kSkyStaticTransparencyMin, kSkyStaticTransparencyMax, defaults.skyStaticTransparency);
		a_settings.fogGammaOffset = Util::ClampFiniteOrDefault(a_settings.fogGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.fogGammaOffset);
		a_settings.fogAlphaGammaOffset = Util::ClampFiniteOrDefault(a_settings.fogAlphaGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.fogAlphaGammaOffset);
		a_settings.fogIntensity = Util::ClampFiniteOrDefault(a_settings.fogIntensity, kMultiplierMin, kMultiplierMax, defaults.fogIntensity);
		a_settings.waterGammaOffset = Util::ClampFiniteOrDefault(a_settings.waterGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.waterGammaOffset);
		a_settings.vlGammaOffset = Util::ClampFiniteOrDefault(a_settings.vlGammaOffset, kGammaOffsetMin, kGammaOffsetMax, defaults.vlGammaOffset);
		a_settings.vlIntensity = Util::ClampFiniteOrDefault(a_settings.vlIntensity, kMultiplierMin, kMultiplierMax, defaults.vlIntensity);
		a_settings.sunGlareIntensity = Util::ClampFiniteOrDefault(a_settings.sunGlareIntensity, kMultiplierMin, kMultiplierMax, defaults.sunGlareIntensity);
		SanitizeColorAdjustment(a_settings.sceneColor);
		SanitizeColorAdjustment(a_settings.ambientLightColor);
		SanitizeColorAdjustment(a_settings.directionalLightColor);
		SanitizeColorAdjustment(a_settings.pointLightColor);
		SanitizeColorAdjustment(a_settings.linearPointLightColor);
		SanitizeColorAdjustment(a_settings.spotlightColor);
		SanitizeColorAdjustment(a_settings.linearSpotlightColor);
		SanitizeColorAdjustment(a_settings.omnidirectionalBulbColor);
		SanitizeColorAdjustment(a_settings.linearOmnidirectionalBulbColor);
		SanitizeColorAdjustment(a_settings.emitColor);
		SanitizeColorAdjustment(a_settings.glowmapColor);
		SanitizeColorAdjustment(a_settings.effectLightingColor);
		SanitizeColorAdjustment(a_settings.effectColor);
		SanitizeColorAdjustment(a_settings.skyStaticColor);
		SanitizeColorAdjustment(a_settings.sunGlareColor);
		a_settings.fogSaturation = Util::ClampFiniteOrDefault(a_settings.fogSaturation, kSaturationMin, kSaturationMax, defaults.fogSaturation);
		a_settings.vlSaturation = Util::ClampFiniteOrDefault(a_settings.vlSaturation, kSaturationMin, kSaturationMax, defaults.vlSaturation);
		CSUtility::SanitizeWaterSettings(a_settings.water);
		CSUtility::SanitizeDepthOfFieldOverride(a_settings.sceneDof);
		CSUtility::SanitizeDepthOfFieldOverride(a_settings.underwaterDof);
		Bloom::SanitizeSettings(a_settings.bloomEnhancement);
	}

	void DrawMultiplierSlider(const char* a_label, float& a_value, float a_max = kMultiplierMax)
	{
		ImGui::SliderFloat(a_label, &a_value, kMultiplierMin, a_max, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	}

	const char* ExteriorIntensityTooltip()
	{
		return T(TKEY("exterior_intensity_tooltip"), "Applies outdoors. Use Interior Sun to adjust sunlight intensity indoors.");
	}

	void DrawGammaOffsetSlider(const char* a_label, float& a_value)
	{
		ImGui::SliderFloat(a_label, &a_value, kGammaOffsetMin, kGammaOffsetMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("gamma_offset_tooltip"), "Adjusts the brightness curve. Negative values lift midtones; positive values lower them. Zero preserves the current curve."));
		}
	}

	void DrawColorAdjustmentSliders(const char* a_name, float& a_saturation, float& a_gammaOffset)
	{
		const auto saturationLabel = I18n::GetSingleton()->Format(TKEY("color_saturation"), { { "name", a_name } }, "{name} Saturation");
		ImGui::SliderFloat(saturationLabel.c_str(), &a_saturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		const auto gammaLabel = I18n::GetSingleton()->Format(TKEY("color_gamma_offset"), { { "name", a_name } }, "{name} Gamma Offset");
		DrawGammaOffsetSlider(gammaLabel.c_str(), a_gammaOffset);
	}

	void DrawColorAdjustmentSliders(const char* a_name, CSUtility::ColorAdjustment& a_settings)
	{
		DrawColorAdjustmentSliders(a_name, a_settings.saturation, a_settings.gammaOffset);
	}

	void DrawNamedMultiplier(const char* a_name, float& a_multiplier, const char* a_tooltip, float a_min = kMultiplierMin, float a_max = kMultiplierMax)
	{
		const auto label = I18n::GetSingleton()->Format(TKEY("color_multiplier"), { { "name", a_name } }, "{name} Multiplier");
		ImGui::SliderFloat(label.c_str(), &a_multiplier, a_min, a_max, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (a_tooltip) {
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", a_tooltip);
		}
	}

	void DrawLightGroup(const char* a_name, float& a_multiplier, CSUtility::ColorAdjustment& a_color, ImGuiTreeNodeFlags a_flags = ImGuiTreeNodeFlags_None, float a_min = kMultiplierMin, float a_max = kMultiplierMax, bool a_enabled = true, const char* a_tooltip = nullptr, const char* a_sliderName = nullptr)
	{
		if (ImGui::TreeNodeEx(a_name, a_flags)) {
			const char* sliderName = a_sliderName ? a_sliderName : a_name;
			ImGui::BeginDisabled(!a_enabled);
			DrawNamedMultiplier(sliderName, a_multiplier, a_tooltip, a_min, a_max);
			DrawColorAdjustmentSliders(sliderName, a_color);
			ImGui::EndDisabled();
			if (!a_enabled)
				ImGui::TextDisabled("%s", T(TKEY("linear_slider_disabled_tooltip"), "Enable Linear Lighting to use these controls."));
			ImGui::TreePop();
		}
	}

	void DrawWaterSlider(const char* a_label, float& a_value, float a_min, float a_max, const char* a_tooltip)
	{
		ImGui::SliderFloat(a_label, &a_value, a_min, a_max, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", a_tooltip);
		}
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::DepthOfFieldAutoFocusSettings,
	nearDistance,
	farDistance,
	nearRange,
	farRange,
	nearBlur,
	farBlur,
	blurMultiplier)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::DepthOfFieldSettings,
	strength,
	distance,
	range,
	mode,
	excludeSky,
	autoFocus,
	autoFocusSettings,
	blurRadius)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::DepthOfFieldOverride,
	locked,
	values,
	baseline)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::WaterSettings,
	brightness,
	reflectionAmount,
	refractionAmount,
	sunSpecularMultiplier,
	waveAmplitude,
	fresnelMin,
	fresnelMax,
	muddiness,
	shallowWaterStrength,
	causticsStrength,
	causticsTiling,
	causticsSpeed,
	causticsDispersion,
	parallaxStrength,
	parallaxQuality)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::ColorAdjustment,
	saturation,
	gammaOffset)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CSUtility::Settings,
	useAmbientEffectLighting,
	skyBrightness,
	cloudBrightness,
	skySaturation,
	cloudSaturation,
	ambientLightMult,
	directionalLightMult,
	pointLightMult,
	linearPointLightMult,
	spotlightMult,
	linearSpotlightMult,
	omnidirectionalBulbMult,
	linearOmnidirectionalBulbMult,
	sceneBrightness,
	fireEffectMult,
	fireEffectCurve,
	fireColorPreservation,
	fireBrightness,
	fireSaturation,
	fireTint,
	emitColorMult,
	glowmapMult,
	effectLightingMult,
	skyGammaOffset,
	cloudGammaOffset,
	effectBrightness,
	skyStaticBrightness,
	skyStaticTransparency,
	fogGammaOffset,
	fogAlphaGammaOffset,
	fogIntensity,
	waterGammaOffset,
	vlGammaOffset,
	vlIntensity,
	sunGlareIntensity,
	sceneColor,
	ambientLightColor,
	directionalLightColor,
	pointLightColor,
	linearPointLightColor,
	spotlightColor,
	linearSpotlightColor,
	omnidirectionalBulbColor,
	linearOmnidirectionalBulbColor,
	emitColor,
	glowmapColor,
	effectLightingColor,
	effectColor,
	skyStaticColor,
	sunGlareColor,
	fogSaturation,
	vlSaturation,
	water,
	sceneDof,
	underwaterDof,
	bloomEnhancement)

void CSUtility::DrawAtmosphereSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_atmosphere"), "Atmosphere")))
		return;
	activeSettingsPage = SettingsPage::Atmosphere;
	ImGui::Checkbox(T(TKEY("ambient_effect_lighting"), "Ambient Lighting for Effects and Sky Statics"), &settings.useAmbientEffectLighting);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("ambient_effect_lighting_tooltip"), "Uses ambient lighting, including IBL when enabled, plus shadowed directional light for the color and brightness of effect meshes and sky statics. Separate brightness controls still apply."));
	}
	if (ImGui::TreeNodeEx(T(TKEY("sky"), "Sky"))) {
		ImGui::SliderFloat(T(TKEY("sky_brightness"), "Sky Brightness"), &settings.skyBrightness, kSkyBrightnessMin, kSkyBrightnessMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("sky_saturation"), "Sky Saturation"), &settings.skySaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("sky_saturation_tooltip"), "Zero makes the sky grayscale. One preserves the current colors; higher values increase saturation."));
		}
		DrawGammaOffsetSlider(T(TKEY("sky_gamma_offset"), "Sky Gamma Offset"), settings.skyGammaOffset);
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("clouds"), "Clouds"))) {
		ImGui::SliderFloat(T(TKEY("cloud_brightness"), "Cloud Brightness"), &settings.cloudBrightness, kSkyBrightnessMin, kSkyBrightnessMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("cloud_saturation"), "Cloud Saturation"), &settings.cloudSaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		DrawGammaOffsetSlider(T(TKEY("cloud_gamma_offset"), "Cloud Gamma Offset"), settings.cloudGammaOffset);
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("effects"), "Effects"))) {
		ImGui::SliderFloat(T(TKEY("effect_brightness"), "Effects Brightness"), &settings.effectBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("effect_brightness_tooltip"), "Scales effect lighting from the weather or ambient lighting. One preserves its brightness; lower values darken it and higher values brighten it."));
		}
		DrawNamedMultiplier(T(TKEY("effect_lighting_multiplier"), "Effects"), settings.effectLightingMult,
			T(TKEY("effect_lighting_multiplier_tooltip"), "Adjusts lighting on effect meshes according to their lighting influence."));
		DrawColorAdjustmentSliders(T(TKEY("effect_source_lighting"), "Source Lighting"), settings.effectColor);
		DrawColorAdjustmentSliders(T(TKEY("effect_combined_lighting"), "Combined Lighting"), settings.effectLightingColor);
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("sky_statics"), "Sky Statics"))) {
		ImGui::SliderFloat(T(TKEY("sky_static_brightness"), "Sky Static Brightness"), &settings.skyStaticBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("sky_static_brightness_tooltip"), "Scales sky static lighting from the weather or ambient lighting. One preserves its brightness; lower values darken it and higher values brighten it."));
		}
		ImGui::SliderFloat(T(TKEY("sky_static_transparency"), "Sky Static Transparency"), &settings.skyStaticTransparency, kSkyStaticTransparencyMin, kSkyStaticTransparencyMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("sky_static_transparency_tooltip"), "Fades sky static meshes. Zero preserves their current visibility; one makes them fully transparent."));
		}
		DrawColorAdjustmentSliders(T(TKEY("sky_statics"), "Sky Statics"), settings.skyStaticColor);
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("vanilla_fog"), "Vanilla Fog"))) {
		DrawMultiplierSlider(T(TKEY("fog_intensity"), "Vanilla Fog Intensity"), settings.fogIntensity);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("fog_intensity_tooltip"), "Scales vanilla distance fog opacity. Zero removes it; one preserves its current strength. Has no effect when Exponential Height Fog disables vanilla fog."));
		}
		ImGui::SliderFloat(T(TKEY("fog_saturation"), "Vanilla Fog Saturation"), &settings.fogSaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		DrawGammaOffsetSlider(T(TKEY("fog_gamma_offset"), "Vanilla Fog Gamma Offset"), settings.fogGammaOffset);
		ImGui::SliderFloat(T(TKEY("fog_transparency_gamma_offset"), "Vanilla Fog Transparency Gamma Offset"), &settings.fogAlphaGammaOffset, kGammaOffsetMin, kGammaOffsetMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("fog_transparency_gamma_offset_tooltip"), "Adjusts vanilla distance fog opacity. Negative values make fog denser; positive values make it more transparent."));
		}
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("volumetric_lighting"), "Volumetric Lighting"))) {
		DrawMultiplierSlider(T(TKEY("volumetric_lighting_intensity"), "Volumetric Lighting Intensity"), settings.vlIntensity);
		if (auto tooltip = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", ExteriorIntensityTooltip());
		ImGui::SliderFloat(T(TKEY("volumetric_lighting_saturation"), "Volumetric Lighting Saturation"), &settings.vlSaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		DrawGammaOffsetSlider(T(TKEY("volumetric_lighting_gamma_offset"), "Volumetric Lighting Gamma Offset"), settings.vlGammaOffset);
		ImGui::TreePop();
	}
	if (ImGui::TreeNodeEx(T(TKEY("sun_glare"), "Sun Glare"))) {
		DrawMultiplierSlider(T(TKEY("sun_glare_intensity"), "Sun Glare Intensity"), settings.sunGlareIntensity);
		DrawColorAdjustmentSliders(T(TKEY("sun_glare"), "Sun Glare"), settings.sunGlareColor);
		ImGui::TreePop();
	}
	Util::EndPillTabItem();
}

void CSUtility::DrawLightSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_multipliers"), "Light")))
		return;
	activeSettingsPage = SettingsPage::Light;
	const bool linearLightingEnabled = globals::features::linearLighting.IsSelectedByMode();
	DrawLightGroup(T(TKEY("scene_brightness"), "Scene Brightness"), settings.sceneBrightness, settings.sceneColor, ImGuiTreeNodeFlags_None, kSceneBrightnessMin, kSceneBrightnessMax, true,
		T(TKEY("scene_brightness_tooltip"), "Adjusts lighting and atmosphere together. One preserves the individual controls; lower values darken the scene and higher values brighten it."));
	DrawLightGroup(T(TKEY("ambient_multiplier"), "Ambient Light"), settings.ambientLightMult, settings.ambientLightColor, ImGuiTreeNodeFlags_None, kMultiplierMin, kLightingMultiplierMax);
	DrawLightGroup(T(TKEY("directional_light_multiplier"), "Directional Light"), settings.directionalLightMult, settings.directionalLightColor,
		ImGuiTreeNodeFlags_None, kMultiplierMin, kLightingMultiplierMax, true, ExteriorIntensityTooltip());
	DrawLightGroup(T(TKEY("global_point_lighting"), "Global Point Lighting"), settings.pointLightMult, settings.pointLightColor, ImGuiTreeNodeFlags_None, kMultiplierMin, kLightingMultiplierMax);
	DrawLightGroup(T(TKEY("global_point_lighting_linear"), "Global Point Lighting (Linear Flagged)"), settings.linearPointLightMult, settings.linearPointLightColor, ImGuiTreeNodeFlags_None, kMultiplierMin, kLightingMultiplierMax, linearLightingEnabled, nullptr,
		T(TKEY("global_point_lighting_linear_label"), "Global Point Lighting (Linear)"));
	DrawLightGroup(T(TKEY("spotlights"), "Spotlights"), settings.spotlightMult, settings.spotlightColor);
	DrawLightGroup(T(TKEY("spotlights_linear"), "Spotlights (Linear Flagged)"), settings.linearSpotlightMult, settings.linearSpotlightColor, ImGuiTreeNodeFlags_None, kMultiplierMin, kMultiplierMax, linearLightingEnabled, nullptr,
		T(TKEY("spotlights_linear_label"), "Spotlights (Linear)"));
	DrawLightGroup(T(TKEY("omnidirectional_bulbs"), "Omnidirectional Bulbs"), settings.omnidirectionalBulbMult, settings.omnidirectionalBulbColor);
	DrawLightGroup(T(TKEY("omnidirectional_bulbs_linear"), "Omnidirectional Bulbs (Linear Flagged)"), settings.linearOmnidirectionalBulbMult, settings.linearOmnidirectionalBulbColor, ImGuiTreeNodeFlags_None, kMultiplierMin, kMultiplierMax, linearLightingEnabled, nullptr,
		T(TKEY("omnidirectional_bulbs_linear_label"), "Omnidirectional Bulbs (Linear)"));
	Util::EndPillTabItem();
}

void CSUtility::DrawMaterialSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("materials"), "Materials")))
		return;
	activeSettingsPage = SettingsPage::Materials;
	if (ImGui::TreeNodeEx(T(TKEY("fire"), "Fire"), ImGuiTreeNodeFlags_DefaultOpen)) {
		const bool effects11 = PostProcessingMode::IsEffects11Rendering();
		ImGui::BeginDisabled(effects11);
		DrawMultiplierSlider(T(TKEY("fire_effects_multiplier"), "Fire Multiplier"), settings.fireEffectMult, kLightingMultiplierMax);
		ImGui::EndDisabled();
		DrawMultiplierSlider(T(TKEY("fire_brightness"), "Fire Brightness"), settings.fireBrightness, kFireBrightnessMax);
		ImGui::SliderFloat(T(TKEY("fire_saturation"), "Fire Saturation"), &settings.fireSaturation, kSaturationMin, kSaturationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::BeginDisabled(effects11);
		ImGui::SliderFloat(T(TKEY("fire_effects_curve"), "Fire Curve"), &settings.fireEffectCurve, kFireCurveMin, kFireCurveMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndDisabled();
		Util::ColorEdit3(T(TKEY("fire_tint"), "Fire Tint"), &settings.fireTint.x);
		ImGui::SliderFloat(T(TKEY("fire_color_preservation"), "Fire Color Preservation"), &settings.fireColorPreservation, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("fire_color_preservation_tooltip"), "Restores the original flame color while keeping the adjusted brightness."));
		if (effects11)
			ImGui::TextDisabled("%s", T(TKEY("fire_effects11"), "Effects 11 controls the fire multiplier and curve."));
		ImGui::TreePop();
	}
	DrawLightGroup(T(TKEY("glowmap_multiplier"), "Glowmaps"), settings.glowmapMult, settings.glowmapColor, ImGuiTreeNodeFlags_DefaultOpen);
	DrawLightGroup(T(TKEY("emissive_multiplier"), "Emissive"), settings.emitColorMult, settings.emitColor, ImGuiTreeNodeFlags_DefaultOpen);
	Util::EndPillTabItem();
}

void CSUtility::DrawSettings()
{
	if (Util::BeginPillTabBar("##CSUtilityTabs")) {
		DrawAtmosphereSettings();
		DrawLightSettings();
		DrawWaterSettings();
		DrawMaterialSettings();

		DrawDepthOfFieldSettings();
		DrawVanillaBloomSettings();

		Util::EndPillTabBar();
	}
}

void CSUtility::SanitizeWaterSettings(WaterSettings& a_settings)
{
	const WaterSettings defaults{};
	a_settings.brightness = Util::ClampFiniteOrDefault(a_settings.brightness, kWaterBrightnessMin, kWaterBrightnessMax, defaults.brightness);
	a_settings.reflectionAmount = Util::ClampFiniteOrDefault(a_settings.reflectionAmount, kWaterAmountMin, kWaterAmountMax, defaults.reflectionAmount);
	a_settings.refractionAmount = Util::ClampFiniteOrDefault(a_settings.refractionAmount, kWaterAmountMin, kWaterAmountMax, defaults.refractionAmount);
	a_settings.sunSpecularMultiplier = Util::ClampFiniteOrDefault(a_settings.sunSpecularMultiplier, kWaterAmountMin, kWaterSunSpecularMax, defaults.sunSpecularMultiplier);
	a_settings.waveAmplitude = Util::ClampFiniteOrDefault(a_settings.waveAmplitude, kWaterAmountMin, kWaterAmountMax, defaults.waveAmplitude);
	a_settings.fresnelMin = Util::ClampFiniteOrDefault(a_settings.fresnelMin, kWaterFresnelMin, kWaterFresnelMax, defaults.fresnelMin);
	a_settings.fresnelMax = Util::ClampFiniteOrDefault(a_settings.fresnelMax, kWaterFresnelMin, kWaterFresnelMax, defaults.fresnelMax);
	a_settings.fresnelMin = std::min(a_settings.fresnelMin, a_settings.fresnelMax);
	a_settings.muddiness = Util::ClampFiniteOrDefault(a_settings.muddiness, kWaterAmountMin, kWaterAmountMax, defaults.muddiness);
	a_settings.shallowWaterStrength = Util::ClampFiniteOrDefault(a_settings.shallowWaterStrength, kWaterAmountMin, kShallowWaterStrengthMax, defaults.shallowWaterStrength);
	a_settings.causticsStrength = Util::ClampFiniteOrDefault(a_settings.causticsStrength, kWaterAmountMin, kWaterAmountMax, defaults.causticsStrength);
	a_settings.causticsTiling = Util::ClampFiniteOrDefault(a_settings.causticsTiling, kWaterCausticsTilingMin, kWaterCausticsTilingMax, defaults.causticsTiling);
	a_settings.causticsSpeed = Util::ClampFiniteOrDefault(a_settings.causticsSpeed, kWaterAmountMin, kWaterCausticsSpeedMax, defaults.causticsSpeed);
	a_settings.causticsDispersion = Util::ClampFiniteOrDefault(a_settings.causticsDispersion, kWaterAmountMin, kWaterAmountMax, defaults.causticsDispersion);
	a_settings.parallaxStrength = Util::ClampFiniteOrDefault(a_settings.parallaxStrength, kWaterAmountMin, kWaterAmountMax, defaults.parallaxStrength);
	a_settings.parallaxQuality = std::clamp(a_settings.parallaxQuality, kWaterParallaxQualityMin, kWaterParallaxQualityMax);
}

void CSUtility::DrawWaterSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_water"), "Water")))
		return;

	activeSettingsPage = SettingsPage::Water;
	auto& water = settings.water;
	DrawWaterSlider(T(TKEY("water_brightness"), "Brightness"), water.brightness, kWaterBrightnessMin, kWaterBrightnessMax,
		T(TKEY("water_brightness_tooltip"), "Scales the final water surface brightness."));
	DrawGammaOffsetSlider(T(TKEY("water_gamma_offset"), "Water Gamma Offset"), settings.waterGammaOffset);
	DrawWaterSlider(T(TKEY("water_reflection_amount"), "Reflection Amount"), water.reflectionAmount, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_reflection_amount_tooltip"), "Scales environment, cubemap, and screen-space reflections on water."));
	DrawWaterSlider(T(TKEY("water_refraction_amount"), "Refraction Amount"), water.refractionAmount, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_refraction_amount_tooltip"), "Scales the distortion applied to the scene viewed through water."));
	DrawWaterSlider(T(TKEY("water_sun_specular_multiplier"), "Sun Specular Multiplier"), water.sunSpecularMultiplier, kWaterAmountMin, kWaterSunSpecularMax,
		T(TKEY("water_sun_specular_multiplier_tooltip"), "Scales the direct sun highlight reflected by the water surface."));
	DrawWaterSlider(T(TKEY("water_wave_amplitude"), "Wave Amplitude"), water.waveAmplitude, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_wave_amplitude_tooltip"), "Scales water surface normals, including flowmap and rain ripple detail."));

	DrawWaterSlider(T(TKEY("water_fresnel_min"), "Fresnel Min"), water.fresnelMin, kWaterFresnelMin, water.fresnelMax,
		T(TKEY("water_fresnel_min_tooltip"), "Minimum reflection response when viewing the water surface head-on."));
	DrawWaterSlider(T(TKEY("water_fresnel_max"), "Fresnel Max"), water.fresnelMax, water.fresnelMin, kWaterFresnelMax,
		T(TKEY("water_fresnel_max_tooltip"), "Maximum reflection response at grazing view angles."));
	DrawWaterSlider(T(TKEY("water_muddiness"), "Muddiness"), water.muddiness, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_muddiness_tooltip"), "Scales the water tint mixed over the refracted scene. Lower values make water clearer."));
	DrawWaterSlider(T(TKEY("water_shallow_strength"), "Shallow Water Strength"), water.shallowWaterStrength, kWaterAmountMin, kShallowWaterStrengthMax,
		T(TKEY("water_shallow_strength_tooltip"), "Makes the surface more visible in shallow water. The effect fades at the shoreline and in deeper water. Set to zero to keep the original appearance."));

	DrawWaterSlider(T(TKEY("water_caustics_strength"), "Caustics Strength"), water.causticsStrength, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_caustics_strength_tooltip"), "Scales the underwater light pattern contrast. One preserves the current appearance; zero disables caustics."));
	DrawWaterSlider(T(TKEY("water_caustics_tiling"), "Caustics Tiling"), water.causticsTiling, kWaterCausticsTilingMin, kWaterCausticsTilingMax,
		T(TKEY("water_caustics_tiling_tooltip"), "Scales how often the caustics pattern repeats. Higher values create smaller patterns."));
	DrawWaterSlider(T(TKEY("water_caustics_speed"), "Caustics Speed"), water.causticsSpeed, kWaterAmountMin, kWaterCausticsSpeedMax,
		T(TKEY("water_caustics_speed_tooltip"), "Scales caustics animation speed. Zero freezes the pattern."));
	DrawWaterSlider(T(TKEY("water_caustics_dispersion"), "Caustics Color Dispersion"), water.causticsDispersion, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_caustics_dispersion_tooltip"), "Scales the separation of colors in caustics. Zero removes color separation."));
	DrawWaterSlider(T(TKEY("water_parallax_strength"), "Parallax Strength"), water.parallaxStrength, kWaterAmountMin, kWaterAmountMax,
		T(TKEY("water_parallax_strength_tooltip"), "Scales the apparent depth of water waves, including flowmaps. One preserves the current appearance; zero disables water parallax."));
	ImGui::SliderInt(T(TKEY("water_parallax_quality"), "Parallax Quality"), &water.parallaxQuality, kWaterParallaxQualityMin, kWaterParallaxQualityMax, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("water_parallax_quality_tooltip"), "Sets water parallax sampling quality, including flowmaps. 16 matches current quality. Higher values reduce stepping and increase GPU cost."));
	}

	SanitizeWaterSettings(water);
	Util::EndPillTabItem();
}

void CSUtility::DrawVanillaBloomSettings()
{
	if (Util::BeginPillTabItem(T(TKEY("tab_vanilla_bloom"), "Vanilla Bloom"))) {
		activeSettingsPage = SettingsPage::VanillaBloom;
		Bloom::DrawSettings(settings.bloomEnhancement);
		Util::EndPillTabItem();
	}
}

void CSUtility::LoadSettings(json& o_json)
{
	settings = o_json;
	// The JSON macro reads rejected vectors as zero, which is also a valid black tint.
	if (const auto tint = o_json.find("fireTint"); tint != o_json.end() && (tint->size() != 3 || settings.fireTint == float3::Zero)) {
		settings.fireTint = Settings{}.fireTint;
		if (tint->size() == 3)
			tint->get_to(settings.fireTint);
	}
	SanitizeSettings(settings);
}

void CSUtility::SaveSettings(json& o_json)
{
	SanitizeSettings(settings);
	o_json = settings;
}

void CSUtility::RestoreDefaultSettings()
{
	settings = {};
}

void CSUtility::RestoreCurrentPageDefaultSettings()
{
	const Settings defaults{};
	switch (activeSettingsPage) {
	case SettingsPage::Atmosphere:
		settings.useAmbientEffectLighting = defaults.useAmbientEffectLighting;
		settings.skyBrightness = defaults.skyBrightness;
		settings.cloudBrightness = defaults.cloudBrightness;
		settings.skySaturation = defaults.skySaturation;
		settings.cloudSaturation = defaults.cloudSaturation;
		settings.skyGammaOffset = defaults.skyGammaOffset;
		settings.cloudGammaOffset = defaults.cloudGammaOffset;
		settings.effectBrightness = defaults.effectBrightness;
		settings.skyStaticBrightness = defaults.skyStaticBrightness;
		settings.skyStaticTransparency = defaults.skyStaticTransparency;
		settings.fogGammaOffset = defaults.fogGammaOffset;
		settings.fogAlphaGammaOffset = defaults.fogAlphaGammaOffset;
		settings.fogIntensity = defaults.fogIntensity;
		settings.vlGammaOffset = defaults.vlGammaOffset;
		settings.vlIntensity = defaults.vlIntensity;
		settings.sunGlareIntensity = defaults.sunGlareIntensity;
		settings.effectColor = defaults.effectColor;
		settings.effectLightingColor = defaults.effectLightingColor;
		settings.effectLightingMult = defaults.effectLightingMult;
		settings.skyStaticColor = defaults.skyStaticColor;
		settings.sunGlareColor = defaults.sunGlareColor;
		settings.fogSaturation = defaults.fogSaturation;
		settings.vlSaturation = defaults.vlSaturation;
		break;
	case SettingsPage::Water:
		settings.water = defaults.water;
		settings.waterGammaOffset = defaults.waterGammaOffset;
		break;
	case SettingsPage::Light:
		settings.ambientLightMult = defaults.ambientLightMult;
		settings.directionalLightMult = defaults.directionalLightMult;
		settings.pointLightMult = defaults.pointLightMult;
		settings.linearPointLightMult = defaults.linearPointLightMult;
		settings.spotlightMult = defaults.spotlightMult;
		settings.linearSpotlightMult = defaults.linearSpotlightMult;
		settings.omnidirectionalBulbMult = defaults.omnidirectionalBulbMult;
		settings.linearOmnidirectionalBulbMult = defaults.linearOmnidirectionalBulbMult;
		settings.sceneBrightness = defaults.sceneBrightness;
		settings.sceneColor = defaults.sceneColor;
		settings.ambientLightColor = defaults.ambientLightColor;
		settings.directionalLightColor = defaults.directionalLightColor;
		settings.pointLightColor = defaults.pointLightColor;
		settings.linearPointLightColor = defaults.linearPointLightColor;
		settings.spotlightColor = defaults.spotlightColor;
		settings.linearSpotlightColor = defaults.linearSpotlightColor;
		settings.omnidirectionalBulbColor = defaults.omnidirectionalBulbColor;
		settings.linearOmnidirectionalBulbColor = defaults.linearOmnidirectionalBulbColor;
		break;
	case SettingsPage::Materials:
		settings.fireEffectMult = defaults.fireEffectMult;
		settings.fireBrightness = defaults.fireBrightness;
		settings.fireSaturation = defaults.fireSaturation;
		settings.fireEffectCurve = defaults.fireEffectCurve;
		settings.fireTint = defaults.fireTint;
		settings.fireColorPreservation = defaults.fireColorPreservation;
		settings.emitColor = defaults.emitColor;
		settings.glowmapColor = defaults.glowmapColor;
		settings.emitColorMult = defaults.emitColorMult;
		settings.glowmapMult = defaults.glowmapMult;
		break;
	case SettingsPage::VanillaDepthOfField:
		settings.sceneDof = defaults.sceneDof;
		settings.underwaterDof = defaults.underwaterDof;
		break;
	case SettingsPage::VanillaBloom:
		settings.bloomEnhancement = defaults.bloomEnhancement;
		break;
	}
}

std::vector<std::string> CSUtility::GetCurrentPageSettingKeys() const
{
	static constexpr std::array<std::string_view, 23> atmosphereKeys{ "useAmbientEffectLighting", "skyBrightness", "cloudBrightness", "skySaturation", "cloudSaturation", "skyGammaOffset", "cloudGammaOffset", "effectBrightness", "effectLightingColor", "effectLightingMult", "skyStaticBrightness", "skyStaticTransparency", "fogGammaOffset", "fogAlphaGammaOffset", "fogIntensity", "vlGammaOffset", "vlIntensity", "sunGlareIntensity", "effectColor", "skyStaticColor", "sunGlareColor", "fogSaturation", "vlSaturation" };
	static constexpr std::array<std::string_view, 2> waterKeys{ "water", "waterGammaOffset" };
	static constexpr std::array<std::string_view, 18> lightKeys{ "ambientLightMult", "directionalLightMult", "pointLightMult", "linearPointLightMult", "spotlightMult", "linearSpotlightMult", "omnidirectionalBulbMult", "linearOmnidirectionalBulbMult", "sceneBrightness", "sceneColor", "ambientLightColor", "directionalLightColor", "pointLightColor", "linearPointLightColor", "spotlightColor", "linearSpotlightColor", "omnidirectionalBulbColor", "linearOmnidirectionalBulbColor" };
	static constexpr std::array<std::string_view, 10> materialKeys{ "fireEffectMult", "fireBrightness", "fireSaturation", "fireEffectCurve", "fireTint", "fireColorPreservation", "glowmapMult", "glowmapColor", "emitColorMult", "emitColor" };
	static constexpr std::array<std::string_view, 2> depthOfFieldKeys{ "sceneDof", "underwaterDof" };
	static constexpr std::array<std::string_view, 1> bloomKeys{ "bloomEnhancement" };

	switch (activeSettingsPage) {
	case SettingsPage::Atmosphere:
		return { atmosphereKeys.begin(), atmosphereKeys.end() };
	case SettingsPage::Water:
		return { waterKeys.begin(), waterKeys.end() };
	case SettingsPage::Light:
		return { lightKeys.begin(), lightKeys.end() };
	case SettingsPage::Materials:
		return { materialKeys.begin(), materialKeys.end() };
	case SettingsPage::VanillaDepthOfField:
		return { depthOfFieldKeys.begin(), depthOfFieldKeys.end() };
	case SettingsPage::VanillaBloom:
		return { bloomKeys.begin(), bloomKeys.end() };
	}
	return {};
}

bool CSUtility::ReapplyCurrentPageOverrideSettings()
{
	return Feature::ReapplyCurrentPageOverrideSettings();
}

void CSUtility::SetupResources()
{
	vanillaPointLightCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<VanillaPointLightData>(), "OSUtility::VanillaPointLightData");
}

CSUtility::PerFrameData CSUtility::GetCommonBufferData() const
{
	Settings sanitizedSettings = settings;
	SanitizeSettings(sanitizedSettings);

	const auto* playerCell = globals::game::player ? globals::game::player->GetParentCell() : nullptr;
	const bool exterior = playerCell && !playerCell->IsInteriorCell() && !(globals::game::tes && globals::game::tes->interiorCell);

	const float brightnessDelta = sanitizedSettings.sceneBrightness - 1.0f;
	const float gammaOffset = -brightnessDelta * kSceneGammaWeight;
	const auto scaleMultiplier = [&](float a_value, float a_weight, float a_max = kMultiplierMax) {
		return std::clamp(a_value * (1.0f + brightnessDelta * a_weight), kMultiplierMin, a_max);
	};

	const auto combineColor = [&](ColorAdjustment a_color) {
		a_color.saturation *= sanitizedSettings.sceneColor.saturation;
		a_color.gammaOffset += sanitizedSettings.sceneColor.gammaOffset;
		return a_color;
	};

	PerFrameData data{};
	data.useAmbientEffectLighting = loaded && sanitizedSettings.useAmbientEffectLighting;
	data.effectBrightness = sanitizedSettings.effectBrightness;
	data.skyStaticBrightness = sanitizedSettings.skyStaticBrightness;
	data.skyBrightness = sanitizedSettings.skyBrightness;
	data.cloudBrightness = sanitizedSettings.cloudBrightness;
	data.ambientLightMult = scaleMultiplier(sanitizedSettings.ambientLightMult, kSceneAmbientWeight, kLightingMultiplierMax);
	data.directionalLightMult = exterior ?
	                                scaleMultiplier(sanitizedSettings.directionalLightMult, kSceneDirectionalWeight, kLightingMultiplierMax) :
	                                scaleMultiplier(1.0f, kSceneDirectionalWeight) * globals::features::interiorSun.GetDirectionalIntensity();
	data.pointLightMult = scaleMultiplier(sanitizedSettings.pointLightMult, kScenePointWeight, kLightingMultiplierMax);
	data.linearPointLightMult = scaleMultiplier(sanitizedSettings.linearPointLightMult, kScenePointWeight, kLightingMultiplierMax);
	data.spotlightMult = sanitizedSettings.spotlightMult;
	data.linearSpotlightMult = sanitizedSettings.linearSpotlightMult;
	data.omnidirectionalBulbMult = sanitizedSettings.omnidirectionalBulbMult;
	data.linearOmnidirectionalBulbMult = sanitizedSettings.linearOmnidirectionalBulbMult;
	data.waterBrightness = sanitizedSettings.water.brightness;
	data.waterReflectionAmount = sanitizedSettings.water.reflectionAmount;
	data.waterRefractionAmount = sanitizedSettings.water.refractionAmount;
	data.waterSunSpecularMultiplier = sanitizedSettings.water.sunSpecularMultiplier;
	data.waterWaveAmplitude = sanitizedSettings.water.waveAmplitude;
	data.waterFresnelMin = sanitizedSettings.water.fresnelMin;
	data.waterFresnelMax = sanitizedSettings.water.fresnelMax;
	data.waterMuddiness = sanitizedSettings.water.muddiness;
	data.emitColorMult = scaleMultiplier(sanitizedSettings.emitColorMult, kSceneEmissiveWeight);
	data.glowmapMult = scaleMultiplier(sanitizedSettings.glowmapMult, kSceneEmissiveWeight);
	data.effectLightingMult = scaleMultiplier(sanitizedSettings.effectLightingMult, kSceneEffectWeight);
	data.skyGammaOffset = sanitizedSettings.skyGammaOffset + sanitizedSettings.sceneColor.gammaOffset + gammaOffset * kSceneSkyGammaWeight;
	data.cloudGammaOffset = sanitizedSettings.cloudGammaOffset + sanitizedSettings.sceneColor.gammaOffset + gammaOffset * kSceneSkyGammaWeight;
	data.skyStaticTransparency = sanitizedSettings.skyStaticTransparency;
	data.fogGammaOffset = sanitizedSettings.fogGammaOffset + sanitizedSettings.sceneColor.gammaOffset + gammaOffset * kSceneFogGammaWeight;
	data.fogAlphaGammaOffset = sanitizedSettings.fogAlphaGammaOffset + gammaOffset * kSceneFogAlphaGammaWeight;
	data.fogIntensity = sanitizedSettings.fogIntensity;
	data.waterGammaOffset = sanitizedSettings.waterGammaOffset + sanitizedSettings.sceneColor.gammaOffset + gammaOffset * kSceneWaterGammaWeight;
	data.vlGammaOffset = sanitizedSettings.vlGammaOffset + sanitizedSettings.sceneColor.gammaOffset + gammaOffset * kSceneVolumetricGammaWeight;
	data.vlIntensity = exterior ? sanitizedSettings.vlIntensity : globals::features::interiorSun.GetVolumetricIntensity();
	data.sunGlareIntensity = sanitizedSettings.sunGlareIntensity;
	data.waterCausticsStrength = sanitizedSettings.water.causticsStrength;
	data.waterCausticsTiling = sanitizedSettings.water.causticsTiling;
	data.waterCausticsSpeed = sanitizedSettings.water.causticsSpeed;
	data.waterCausticsDispersion = sanitizedSettings.water.causticsDispersion;
	data.waterParallaxStrength = sanitizedSettings.water.parallaxStrength;
	data.skySaturation = std::clamp(sanitizedSettings.skySaturation * sanitizedSettings.sceneColor.saturation, kSaturationMin, kSaturationMax);
	data.cloudSaturation = std::clamp(sanitizedSettings.cloudSaturation * sanitizedSettings.sceneColor.saturation, kSaturationMin, kSaturationMax);
	data.waterParallaxQuality = static_cast<uint32_t>(sanitizedSettings.water.parallaxQuality);
	data.ambientLightColor = combineColor(sanitizedSettings.ambientLightColor);
	data.directionalLightColor = combineColor(sanitizedSettings.directionalLightColor);
	data.pointLightColor = combineColor(sanitizedSettings.pointLightColor);
	data.linearPointLightColor = combineColor(sanitizedSettings.linearPointLightColor);
	data.spotlightColor = sanitizedSettings.spotlightColor;
	data.linearSpotlightColor = sanitizedSettings.linearSpotlightColor;
	data.omnidirectionalBulbColor = sanitizedSettings.omnidirectionalBulbColor;
	data.linearOmnidirectionalBulbColor = sanitizedSettings.linearOmnidirectionalBulbColor;
	data.emitColor = combineColor(sanitizedSettings.emitColor);
	data.glowmapColor = combineColor(sanitizedSettings.glowmapColor);
	data.effectLightingColor = sanitizedSettings.effectLightingColor;
	data.effectColor = sanitizedSettings.effectColor;
	data.skyStaticColor = sanitizedSettings.skyStaticColor;
	data.sunGlareColor = sanitizedSettings.sunGlareColor;
	data.fogSaturation = std::clamp(sanitizedSettings.fogSaturation * sanitizedSettings.sceneColor.saturation, kSaturationMin, kSaturationMax);
	data.vlSaturation = std::clamp(sanitizedSettings.vlSaturation * sanitizedSettings.sceneColor.saturation, kSaturationMin, kSaturationMax);
	data.waterSaturation = sanitizedSettings.sceneColor.saturation;
	data.waterShallowStrength = sanitizedSettings.water.shallowWaterStrength;
	data.sceneColor = sanitizedSettings.sceneColor;
	data.fireEffectMult = loaded ? sanitizedSettings.fireEffectMult : 1.0f;
	data.fireEffectCurve = loaded ? sanitizedSettings.fireEffectCurve : 1.0f;
	data.fireColorPreservation = loaded ? sanitizedSettings.fireColorPreservation : 0.0f;
	data.fireBrightness = loaded ? sanitizedSettings.fireBrightness : 1.0f;
	data.fireSaturation = loaded ? sanitizedSettings.fireSaturation : 1.0f;
	data.fireTint = loaded ? sanitizedSettings.fireTint : float3{ 1.0f, 1.0f, 1.0f };
	return data;
}

void CSUtility::OnWeatherColorsUpdated(RE::Sky* a_sky)
{
	if (!a_sky || !a_sky->currentWeather)
		return;

	const Settings defaults{};
	a_sky->skyColor[RE::TESWeather::ColorTypes::kEffectLighting] *= Util::ClampFiniteOrDefault(settings.effectBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, defaults.effectBrightness);
	if (!PostProcessingMode::IsEffects11Rendering())
		a_sky->skyColor[RE::TESWeather::ColorTypes::kSkyStatics] *= Util::ClampFiniteOrDefault(settings.skyStaticBrightness, kWeatherBrightnessMin, kWeatherBrightnessMax, defaults.skyStaticBrightness);
}

void CSUtility::UpdateVanillaPointLightData(RE::BSRenderPass* a_pass, uint32_t a_lightCount)
{
	if (!vanillaPointLightCB || !a_pass || !a_pass->sceneLights)
		return;

	VanillaPointLightData data{};
	const uint32_t lightCount = std::min(a_lightCount, kMaxVanillaPointLights);
#if defined(_MSC_VER)
	__try
#endif
	{
		for (uint32_t lightIndex = 0; lightIndex < lightCount; ++lightIndex) {
			const uint32_t sceneLightIndex = lightIndex + kFirstPointLightSceneIndex;
			if (sceneLightIndex >= a_pass->numLights)
				break;

			auto* bsLight = a_pass->sceneLights[sceneLightIndex];
			if (!bsLight)
				continue;

			auto* niLight = bsLight->light.get();
			data.pointLightFlags[lightIndex] = PointLightFlags::GetVanillaPointLightFlags(bsLight, niLight);
		}
	}
#if defined(_MSC_VER)
	__except (1) {
		// A stale sceneLights entry means the rest of the array is suspect; stop
		// rather than resume. Zeroed flags fall back to vanilla falloff.
	}
#endif

	vanillaPointLightCB->Update(data);

	ID3D11Buffer* buffer = vanillaPointLightCB->CB();
	globals::d3d::context->PSSetConstantBuffers(kVanillaPointLightCBRegister, 1, &buffer);
}

struct CSUtility::Hooks
{
	struct BSWaterShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			func(a_shader, a_pass, a_renderFlags);

			auto& csUtility = globals::features::csUtility;
			if (!csUtility.loaded || ClusteredLighting::IsActive())
				return;

			const uint32_t lightCount = a_pass && a_pass->numLights > 0 ? a_pass->numLights - kFirstPointLightSceneIndex : 0;
			csUtility.UpdateVanillaPointLightData(a_pass, lightCount);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
		logger::debug("[CSUtility] Installed hooks");
	}
};

void CSUtility::PostPostLoad()
{
	Hooks::Install();
	InstallDepthOfFieldHooks();
}

void CSUtility::DataLoaded()
{
	UnderwaterDepthOfField::InstallHooks();
}

#undef I18N_KEY_PREFIX
