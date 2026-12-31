#ifndef FIRE_SETTINGS_HLSLI
#define FIRE_SETTINGS_HLSLI

#include "Common/Color.hlsli"

float3 ApplyFireSettings(float3 color, float curve, float intensity, bool effects11)
{
	const float preservation = SharedData::csUtilitySettings.fireColorPreservation;
	const bool adjustColor = SharedData::csUtilitySettings.fireBrightness != 1.0 || SharedData::csUtilitySettings.fireSaturation != 1.0 || any(SharedData::csUtilitySettings.fireTint != 1.0);
	const bool grade = adjustColor || preservation > 0.0;
	float3 fire = color;
	[branch] if (effects11 || grade || curve != 1.0 || intensity != 1.0)
	{
		// Effects 11 curves operate in scene gamma, while CS curves operate in working space.
		fire = pow(abs(effects11 ? color : Color::EffectLight(color)), curve) * intensity;
		if (effects11 && grade)
			fire = Color::EffectLight(fire);
		[branch] if (preservation > 0.0)
		{
			float3 authored = max(color, 0.0);
			if (ENABLE_LL)
				authored = pow(authored, Color::GameGamma / Color::LegacyTextureGamma);
			float3 displayed = Color::SrgbToLinear(saturate(authored * Color::LinearToSrgb(max(intensity, 0.0).xxx)));
			displayed = Color::EffectLight(displayed, true);
			const float luminance = Color::RGBToLuminance(displayed);
			if (luminance > EPSILON_DIVISION)
				fire = lerp(fire, displayed * (Color::RGBToLuminance(fire) / luminance), preservation);
		}
		[branch] if (adjustColor)
		{
			fire = Color::Saturation(fire, SharedData::csUtilitySettings.fireSaturation);
			fire = Color::ApplyLinearSrgbTint(fire, SharedData::csUtilitySettings.fireTint) * SharedData::csUtilitySettings.fireBrightness;
		}
		if (!effects11 || grade)
			fire = Color::EffectLightToGamma(fire);
	}
	return fire;
}

float3 ApplyAdditiveCurves(float3 color, bool isFire, bool isLightSprite)
{
#if defined(EFFECTS11)
	if (SharedData::enbSettings.Enable) {
		if (isFire)
			color = ApplyFireSettings(color, SharedData::enbSettings.FireCurve, SharedData::enbSettings.FireIntensity, true);
		else if (isLightSprite)
			color = pow(abs(color), SharedData::enbSettings.LightSpriteCurve) * SharedData::enbSettings.LightSpriteIntensity;
	} else
#endif
	{
		if (isFire)
			color = ApplyFireSettings(color, SharedData::csUtilitySettings.fireEffectCurve, SharedData::csUtilitySettings.fireEffectMult, false);
	}
	return color;
}

#endif
