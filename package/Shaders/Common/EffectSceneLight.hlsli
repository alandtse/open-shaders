#ifndef __EFFECT_SCENE_LIGHT_DEPENDENCY_HLSL__
#define __EFFECT_SCENE_LIGHT_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/Math.hlsli"
#include "Common/ShadowSampling.hlsli"
#include "Common/SharedData.hlsli"

/// Outdoor light on blended effects that have no lights of their own, such as smoke, dust and flames.
/// Include the Exponential Height Fog and Physical Sky headers first where those features are defined.
namespace EffectSceneLight
{
	static const float DirectionalLightScale = 0.5;
	static const float SelfLitAshBrightness = 0.45;
	static const float AuthoredWhite = 1.0;

	/** @brief True when the scene's ambient and sun light replace the weather's effect color. World effects only. */
	bool UsesAmbient()
	{
		return SharedData::csUtilitySettings.useAmbientEffectLighting && !SharedData::InInterior && !SharedData::InMapMenu;
	}

	/** @brief Share of an authored, unlit colour kept under the given light: all of it from unit luminance up, proportionally less below. */
	float GetAuthoredColorScale(float3 light)
	{
		return saturate(Color::RGBToLuminance(light));
	}

	/** @brief Share of its own light a pixel gives off, for effects authored brighter than white: none for ash, all of it for flames and embers. */
	float GetSelfLitAmount(float3 authoredColor)
	{
		return smoothstep(SelfLitAshBrightness, AuthoredWhite, max3(authoredColor));
	}

	float3 GetDirectionalLighting()
	{
		float intensity = (ENABLE_LL && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0;
		float3 sourceColor = SharedData::DirLightColor.xyz / max(intensity, ShadowSampling::MinDirectionalLightMultiplier);
		return Color::AdjustUtilityColor(SharedData::linearLightingSettings.isDirLightLinear ? Color::EffectLight(sourceColor, true) : Color::AuthoredColor(sourceColor), SharedData::csUtilitySettings.directionalLightColor) *
		       intensity * SharedData::csUtilitySettings.directionalLightMult;
	}

	/** @brief The sun's light for Shade. */
	float3 GetSunColor(bool useAmbient)
	{
		float3 sunColor;
		if (useAmbient)
			sunColor = GetDirectionalLighting() * DirectionalLightScale;
		else
			sunColor = GetDirectionalLighting();
		return sunColor;
	}

	/** @brief The weather's effect color, before the user's color adjustment. */
	float3 GetWeatherColor(bool isSkyObject)
	{
		const float3 color = isSkyObject ? SharedData::linearLightingSettings.skyStaticsColor : SharedData::linearLightingSettings.effectLightingColor;
		return Color::EffectLight(color, true) * SharedData::linearLightingSettings.dirLightMult;
	}

	float3 LimitWeather(float3 weatherReference, float3 sceneReference, bool inWorld)
	{
		if (SharedData::InInterior || !inWorld)
			return weatherReference;

		// Limit the authored light before splitting it, so lost sunlight cannot reappear as ambient.
		float available = Color::RGBToLuminance(sceneReference) * SharedData::csUtilitySettings.effectBrightness;
		return weatherReference * saturate(available / max(Color::RGBToLuminance(weatherReference), EPSILON_DIVISION));
	}

	/** @brief Share of the sun's light that reaches worldPosition, which is relative to cameraPosition, given the shadow there. */
	float3 GetSunlightTransmission(float shadow, float3 worldPosition, float3 cameraPosition, SamplerState samp)
	{
#if defined(EXP_HEIGHT_FOG)
		[branch] if (SharedData::exponentialHeightFogSettings.enabled)
		{
			shadow *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, cameraPosition);
		}
#endif

		float3 sunlightTransmission = shadow;
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			sunlightTransmission *= PhysSky::SampleDirLightTr(samp);
#endif
		return sunlightTransmission;
	}

	/** @brief materialColor under the scene's light, with sunColor from GetSunColor. Sky objects keep skyColor, their own weather color, outside the ambient mode. */
	float3 Shade(float3 materialColor, float3 skyColor, float3 sunColor, float3 ambientLighting, float3 sunlightTransmission, bool useAmbient, bool isSkyObject, bool inWorld)
	{
		float3 color;
		if (useAmbient) {
			float brightness = isSkyObject ? SharedData::csUtilitySettings.skyStaticBrightness : SharedData::csUtilitySettings.effectBrightness;
			float3 lighting = Color::EffectLightToGamma(Color::WeatherEffect(sunColor * sunlightTransmission + ambientLighting, isSkyObject));
			color = materialColor * (isSkyObject ? lighting : Color::EffectLighting(lighting)) * brightness;
		} else {
			float3 directionalReference = Color::EffectLightToGamma(sunColor);
			float3 sceneReference = directionalReference + Color::EffectLightToGamma(ambientLighting);
			float3 shadowScale = 1.0 - saturate(directionalReference * (1.0 - sunlightTransmission) / max(sceneReference, EPSILON_DIVISION));
			// Authored colours keep their hue: a per-channel ratio would tint them opposite a coloured light
			if (isSkyObject) {
				shadowScale = Color::RGBToLuminance(sceneReference * shadowScale) / max(Color::RGBToLuminance(sceneReference), EPSILON_DIVISION);
				if (!SharedData::InInterior && inWorld)
					shadowScale *= GetAuthoredColorScale(sceneReference);
#if defined(EFFECTS11)
				if (SharedData::enbSettings.Enable)
					shadowScale *= SharedData::csUtilitySettings.skyStaticBrightness;
#endif
			}
			float3 reference = isSkyObject ? Color::EffectLightToGamma(skyColor) : LimitWeather(Color::EffectLightToGamma(Color::WeatherEffect(GetWeatherColor(false), false, true)), sceneReference, inWorld);
			color = isSkyObject ? reference * shadowScale : materialColor * Color::EffectLighting(reference * shadowScale);
		}
		return color;
	}

	/** @brief baseColor of a particle that the scene's light does not reach, tinted by propertyColor, the light its owner gives it. */
	float3 Tint(float3 baseColor, float3 propertyColor, float lightingInfluence)
	{
		float3 lighting = Color::EffectLightToGamma(Color::WeatherEffect(Color::EffectLight(propertyColor), false, true));
		lighting = Color::EffectLighting(lighting) * SharedData::csUtilitySettings.effectBrightness;
		return baseColor * lerp(1.0.xxx, lighting, lightingInfluence);
	}
}

#endif
