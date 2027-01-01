#ifndef __COLOR_DEPENDENCY_HLSL__
#define __COLOR_DEPENDENCY_HLSL__

#include "Common/ColorSpaces.hlsli"
#include "Common/Math.hlsli"
#include "Common/PointLightFlags.hlsli"
#include "Common/SharedData.hlsli"

#if !defined(VSHADER) || defined(VERTEX_LIGHTING)
#	define ENABLE_LL SharedData::linearLightingSettings.enableLinearLighting
#	define ENABLE_ACEScg SharedData::linearLightingSettings.enableACEScg
#endif

#if defined(PSHADER) && defined(LIGHTING)
#	include "Common/Permutation.hlsli"

cbuffer LLPerGeometry : register(b8)
{
	float emissiveMult;
	float3 projectedMaterialColorScale;
};
#endif

#if defined(PSHADER) && defined(CS_UTILITY) && !defined(LIGHT_LIMIT_FIX)
cbuffer CSUtilityPerGeometry : register(b3)
{
	uint4 CSUtilityPointLightFlags0;
	uint4 CSUtilityPointLightFlags1;
};
#endif

// Float limits
#define FLT_MIN asfloat(0x00800000)  // 1.175494351e-38f
#define FLT_MAX asfloat(0x7F7FFFFF)  // 3.402823466e+38f

namespace Color
{
	static float GammaCorrectionValue = 2.2;
	static const uint PointLightFlagLinear = POINT_LIGHT_FLAG_LINEAR;
	static const uint PointLightFlagSpot = POINT_LIGHT_FLAG_SPOT;
	static const uint PointLightFlagOmnidirectionalBulb = POINT_LIGHT_FLAG_OMNIDIRECTIONAL;
	static const uint PackedPointLightFlagVectorSize = 4;
	static const uint MaxVanillaPointLightFlags = 8;
	static const float MinAdjustedGamma = 0.1;
	static const float MaxAdjustedGamma = 3.0;
	static const float GameGamma = 1.6;
	static const float LegacyTextureGamma = 1.8;
	static const float AuthoredColorGamma = 2.2;
	static const float SRGBEncodedThreshold = 0.04045;
	static const float SRGBLinearThreshold = 0.0031308;
	static const float SRGBLinearScale = 12.92;
	static const float SRGBOffset = 0.055;
	static const float SRGBScale = 1.055;
	static const float SRGBExponent = 2.4;
	static const float MinEmissiveDivisor = 1e-5f;

	// Copyright 2019 Google LLC.
	// SPDX-License-Identifier: Apache-2.0
	// Polynomial approximation in GLSL for the Turbo colormap
	// Original LUT: https://gist.github.com/mikhailov-work/ee72ba4191942acecc03fe6da94fc73f
	// Authors: Anton Mikhailov (mikhailov@google.com), Ruofei Du (ruofei@google.com)
	// https://ai.googleblog.com/2019/08/turbo-improved-rainbow-colormap-for.html
	float3 TurboColormap(float x)
	{
		const float4 kRedVec4 = float4(0.13572138, 4.61539260, -42.66032258, 132.13108234);
		const float4 kGreenVec4 = float4(0.09140261, 2.19418839, 4.84296658, -14.18503333);
		const float4 kBlueVec4 = float4(0.10667330, 12.64194608, -60.58204836, 110.36276771);
		const float2 kRedVec2 = float2(-152.94239396, 59.28637943);
		const float2 kGreenVec2 = float2(4.27729857, 2.82956604);
		const float2 kBlueVec2 = float2(-89.90310912, 27.34824973);

		x = saturate(x);
		float4 v4 = float4(1.0, x, x * x, x * x * x);
		float2 v2 = v4.zw * v4.z;
		return float3(
			dot(v4, kRedVec4) + dot(v2, kRedVec2),
			dot(v4, kGreenVec4) + dot(v2, kGreenVec2),
			dot(v4, kBlueVec4) + dot(v2, kBlueVec2));
	}

	float RGBToLuminance(float3 color, float3 luminanceWeights)
	{
		return dot(color, luminanceWeights);
	}

	static const float3 kRec709LuminanceWeights = float3(0.2125, 0.7154, 0.0721);
	static const float3 kAP1LuminanceWeights = float3(0.2722287168, 0.6740817658, 0.0536895174);

#if defined(PSHADER) || defined(COMPUTESHADER) || defined(VERTEX_LIGHTING)
	float RGBToLuminance(float3 color)
	{
		// AP1 (ACEScg) luminance coefficients from AP1_2_XYZ_MAT Y row
		return dot(color, ENABLE_ACEScg ? kAP1LuminanceWeights : kRec709LuminanceWeights);
	}

	float RGBToLuminanceAlternative(float3 color)
	{
		// For ACEScg, fall back to the accurate AP1 luminance
		return dot(color, ENABLE_ACEScg ? kAP1LuminanceWeights : float3(0.3, 0.59, 0.11));
	}

	float RGBToLuminance2(float3 color)
	{
		// For ACEScg, fall back to the accurate AP1 luminance
		return dot(color, ENABLE_ACEScg ? kAP1LuminanceWeights : float3(0.299, 0.587, 0.114));
	}
#else
	float RGBToLuminance(float3 color)
	{
		return dot(color, kRec709LuminanceWeights);
	}

	float RGBToLuminanceAlternative(float3 color)
	{
		return dot(color, float3(0.3, 0.59, 0.11));
	}

	float RGBToLuminance2(float3 color)
	{
		return dot(color, float3(0.299, 0.587, 0.114));
	}
#endif

	float3 RGBToYCoCg(float3 color)
	{
		float tmp = 0.25 * (color.r + color.b);
		return float3(
			tmp + 0.5 * color.g,        // Y
			0.5 * (color.r - color.b),  // Co
			-tmp + 0.5 * color.g        // Cg
		);
	}

	float3 YCoCgToRGB(float3 color)
	{
		float tmp = color.x - color.z;
		return float3(
			tmp + color.y,
			color.x + color.z,
			tmp - color.y);
	}

	float3 Saturation(float3 color, float saturation)
	{
		float grey = RGBToLuminance(color);
		return max(mad(color - grey, saturation, grey), 0.0f);
	}

	float SkyrimGammaToLinear(float color)
	{
		return pow(abs(color), GameGamma);
	}

	float LinearToSkyrimGamma(float color)
	{
		return pow(abs(color), 1.0 / GameGamma);
	}

	float3 SkyrimGammaToLinear(float3 color)
	{
		return pow(abs(color), GameGamma);
	}

	float3 LinearToSkyrimGamma(float3 color)
	{
		return pow(abs(color), 1.0 / GameGamma);
	}

	float3 SrgbToLinear(float3 color)
	{
		return pow(abs(color), 2.2);
	}

	float3 LinearToSrgb(float3 color)
	{
		return pow(abs(color), 1.0 / 2.2);
	}

	float3 SignedPow(float3 color, float exponent)
	{
		return asfloat(asuint(pow(abs(color), exponent)) | (asuint(color) & 2147483648u));  // 0x80000000, the sign of the color
	}

	float3 SelectChannels(bool3 condition, float3 whenTrue, float3 whenFalse)
	{
		return float3(condition.x ? whenTrue.x : whenFalse.x, condition.y ? whenTrue.y : whenFalse.y, condition.z ? whenTrue.z : whenFalse.z);
	}

	float3 DecodeSRGB(float3 color)
	{
		float3 magnitude = abs(color);
		float3 linearColor = SelectChannels(magnitude <= SRGBEncodedThreshold, magnitude / SRGBLinearScale, pow((magnitude + SRGBOffset) / SRGBScale, SRGBExponent));
		return SelectChannels(color < 0.0, -linearColor, linearColor);
	}

	float DecodeSRGB(float color)
	{
		return DecodeSRGB(color.xxx).x;
	}

	float3 EncodeSRGB(float3 color)
	{
		float3 magnitude = abs(color);
		float3 encoded = SelectChannels(magnitude <= SRGBLinearThreshold, magnitude * SRGBLinearScale, SRGBScale * pow(magnitude, 1.0 / SRGBExponent) - SRGBOffset);
		return encoded * sign(color);
	}

	float3 ApplyConversionSaturation(float3 color, float saturation)
	{
		if (saturation < 1.0) {
			float luminance = dot(color, kRec709LuminanceWeights);
			color = mad(color - luminance, saturation, luminance);
		}
		return color;
	}

	/** @brief Maps diffuse channels with Jiaye's bounded reflectance curve. */
	float3 CalibrateDiffuse(float3 color, float gamma, float curve, float whiteReflectance, float saturation = 1.0)
	{
		color = pow(saturate(color), gamma);
		float3 scaledColor = curve * color;
		color = whiteReflectance * (scaledColor / (1.0 - color + scaledColor));
		return ApplyConversionSaturation(color, saturation);
	}

	float3 GammaToLinearSafe(float3 color)
	{
		return SignedPow(color, 2.2);
	}

	float3 LinearToGammaSafe(float3 color)
	{
		return SignedPow(color, 1.0 / 2.2);
	}

	static const float3x3 BT709_2_BT2020 = {
		0.627403914928436279296875f, 0.3292830288410186767578125f, 0.0433130674064159393310546875f,
		0.069097287952899932861328125f, 0.9195404052734375f, 0.011362315155565738677978515625f,
		0.01639143936336040496826171875f, 0.08801330626010894775390625f, 0.895595252513885498046875f
	};

	static const float3x3 BT2020_2_BT709 = {
		1.66049098968505859375f, -0.58764111995697021484375f, -0.072849862277507781982421875f,
		-0.12455047667026519775390625f, 1.13289988040924072265625f, -0.0083494223654270172119140625f,
		-0.01815076358616352081298828125f, -0.100578896701335906982421875f, 1.11872971057891845703125f
	};

	float3 BT709ToBT2020(float3 color)
	{
		return mul(BT709_2_BT2020, color);
	}

	float3 BT2020ToBT709(float3 color)
	{
		return mul(BT2020_2_BT709, color);
	}

	namespace pq
	{
		static const float M1 = 2610.f / 16384.f;           // 0.1593017578125f;
		static const float M2 = 128.f * (2523.f / 4096.f);  // 78.84375f;
		static const float C1 = 3424.f / 4096.f;            // 0.8359375f;
		static const float C2 = 32.f * (2413.f / 4096.f);   // 18.8515625f;
		static const float C3 = 32.f * (2392.f / 4096.f);   // 18.6875f;

		float3 Encode(float3 color, float scaling = 10000.f)
		{
			color *= (scaling / 10000.f);
			float3 y_m1 = pow(max(0.0, color), M1);
			return pow((C1 + C2 * y_m1) / (1.f + C3 * y_m1), M2);
		}

		float3 Decode(float3 color, float scaling = 10000.f)
		{
			float3 e_m12 = pow(max(0.0, color), 1.f / M2);
			float3 out_color = pow(max(0.0, (e_m12 - C1) / (C2 - C3 * e_m12)), 1.f / M1);
			return out_color * (10000.f / scaling);
		}

	}  // namespace pq

#if defined(PSHADER) || defined(COMPUTESHADER) || defined(VERTEX_LIGHTING)
	// Attempt to match vanilla materials that are darker than PBR
	const static float PBRLightingScale = ENABLE_LL ? 1.0 : 0.65;

	// Attempt to normalise reflection brightness against DALC
	const static float ReflectionNormalisationScale = ENABLE_LL ? 1.0 : 0.65;

	const static float PBRLightingCompensation = ENABLE_LL ? 1.0 : Math::PI;

	// Linear Lighting Functions
	// Gamut transform: converts linear sRGB-gamut color to ACEScg when enabled
	float3 GamutTransform(float3 linearColor)
	{
		return ENABLE_ACEScg ? sRGBToAP1(linearColor) : linearColor;
	}

	/** @brief Adjusts working-space color independently of brightness multipliers. */
	float3 AdjustUtilityColor(float3 color, float2 adjustment)
	{
		[branch] if (adjustment.x != 1.0 || adjustment.y != 0.0)
		{
			const bool useACEScg = ENABLE_LL && ENABLE_ACEScg;
			float3 inputColor = useACEScg ? AP1TosRGB(color) : color;
			if (adjustment.y != 0.0) {
				float baseGamma = ENABLE_LL ? AuthoredColorGamma : 1.0;
				inputColor = SignedPow(inputColor, clamp(baseGamma + adjustment.y, MinAdjustedGamma, MaxAdjustedGamma) / baseGamma);
			}
			if (adjustment.x != 1.0) {
				float luminance = dot(inputColor, kRec709LuminanceWeights);
				inputColor = max(mad(inputColor - luminance, adjustment.x, luminance), 0.0);
			}
			color = useACEScg ? sRGBToAP1(inputColor) : inputColor;
		}
		return color;
	}

	float3 ApplyLinearSrgbTint(float3 color, float3 tint)
	{
		// Apply tint in linear sRGB so white stays neutral in ACEScg.
		float3 linearSrgbColor = ENABLE_ACEScg ? AP1TosRGB(color) : color;
		return GamutTransform(linearSrgbColor * tint);
	}

	float3 AuthoredGammaToLinear(float3 color)
	{
		return DecodeSRGB(color);
	}

	float3 AuthoredGammaToLinear(float3 color, float gammaOffset)
	{
		color = DecodeSRGB(color);
		if (gammaOffset != 0.0) {
			float gamma = clamp(AuthoredColorGamma + gammaOffset, MinAdjustedGamma, MaxAdjustedGamma);
			color = SignedPow(color, gamma / AuthoredColorGamma);
		}
		return color;
	}

	float3 LinearToAuthoredGamma(float3 color)
	{
		return EncodeSRGB(color);
	}

	float3 DecodeAuthoredColor(float3 color)
	{
		return GamutTransform(AuthoredGammaToLinear(color));
	}

	float3 EncodeAuthoredColor(float3 color)
	{
		return LinearToAuthoredGamma(ENABLE_ACEScg ? AP1TosRGB(color) : color);
	}

	/** @brief Compensates converted input colors in linear sRGB before the working gamut transform. */
	float3 CompensateConvertedColor(float3 linearColor)
	{
		return ENABLE_LL ? ApplyConversionSaturation(linearColor, SharedData::linearLightingSettings.conversionSaturation) : linearColor;
	}

	/** @brief Compensates authored inputs that must retain their gamma blending domain. */
	float3 CompensateGammaInput(float3 color, float gamma)
	{
		[branch] if (ENABLE_LL && SharedData::linearLightingSettings.conversionSaturation < 1.0)
			color = SignedPow(CompensateConvertedColor(SignedPow(color, gamma)), 1.0 / gamma);
		return color;
	}

	float3 AuthoredColor(float3 color)
	{
		return ENABLE_LL ? GamutTransform(CompensateConvertedColor(AuthoredGammaToLinear(color))) : color;
	}

	float3 AdjustedAuthoredColor(float3 color, float gammaOffset)
	{
		if (ENABLE_LL)
			color = AuthoredGammaToLinear(color, gammaOffset);
		else if (gammaOffset != 0.0)
			color = SignedPow(color, clamp(1.0 + gammaOffset, MinAdjustedGamma, MaxAdjustedGamma));
		return ENABLE_LL ? GamutTransform(CompensateConvertedColor(color)) : color;
	}

	/** @brief Converts a diffuse texture to the working gamut, calibrating legacy inputs. */
	float3 DiffuseToWorking(float3 color, bool linearInput = false)
	{
		if (!ENABLE_LL)
			return color;
		if (!linearInput)
			color = CalibrateDiffuse(color, SharedData::linearLightingSettings.diffuseGamma, SharedData::linearLightingSettings.diffuseCurve, SharedData::linearLightingSettings.diffuseWhiteReflectance, SharedData::linearLightingSettings.conversionSaturation);
		return GamutTransform(color);
	}

	float4 DiffuseToWorking(float4 color, bool linearInput = false)
	{
		return float4(DiffuseToWorking(color.rgb, linearInput), color.a);
	}

	float3 TextureToWorking(float3 color, float3 authoredTint = 1.0)
	{
		if (!ENABLE_LL)
			return color * authoredTint;
		float3 linearColor = CompensateConvertedColor(pow(abs(color), LegacyTextureGamma));
		float3 linearTint = CompensateConvertedColor(AuthoredGammaToLinear(authoredTint));
		return GamutTransform(linearColor * linearTint);
	}

	float3 EnbColorPow(float3 color)
	{
#	if defined(EFFECTS11)
		if (SharedData::enbSettings.Enable)
			color = pow(abs(color), SharedData::enbSettings.ColorPow);
#	endif
		return color;
	}

	/** @brief Decodes a PBR material color for linear energy calculations. */
	float3 PBRMaterialToLinear(float3 color)
	{
		[branch] if (!ENABLE_LL)
			color = SrgbToLinear(color);
		return color;
	}

	/** @brief Encodes a linear energy value in the current PBR material domain. */
	float3 LinearToPBRMaterial(float3 color)
	{
		[branch] if (!ENABLE_LL)
			color = LinearToSrgb(color);
		return color;
	}

	float3 Albedo(float3 color)
	{
		color = EnbColorPow(color);
#	if defined(TRUE_PBR)
		return LinearToPBRMaterial(color);
#	else
		return color;
#	endif
	}

	float3 Diffuse(float3 color)
	{
#	if defined(TRUE_PBR)
		return Albedo(DiffuseToWorking(color, true));
#	else
		return Albedo(DiffuseToWorking(color));
#	endif
	}

	float3 ProjectedDiffuse(float3 color, float3 tint, float3 materialColorScale, bool linearInput = false)
	{
		if (linearInput)
			color = LinearToSrgb(color);
#	if defined(TRUE_PBR)
		// Preserve the authored projection tint when the texture view already decodes sRGB.
		float3 projectedColor = max(0, color * tint * materialColorScale);
		return ENABLE_LL ? GamutTransform(CompensateConvertedColor(SrgbToLinear(projectedColor))) : projectedColor;
#	else
		if (!ENABLE_LL)
			return EnbColorPow(color * tint);
#		if defined(PSHADER) && defined(LIGHTING) && (defined(LODOBJECTS) || defined(LODOBJECTSHD))
		if (ENABLE_LL && projectedMaterialColorScale.x >= 0.0)
			return GamutTransform(CompensateConvertedColor(SrgbToLinear(max(0, color * tint * projectedMaterialColorScale))));
#		endif
		float3 linearTint = CompensateConvertedColor(AuthoredGammaToLinear(tint));
		return ApplyLinearSrgbTint(Albedo(DiffuseToWorking(color)), linearTint);
#	endif
	}

	float3 Light(float3 color, bool isLinear = false, float2 adjustment = float2(1.0, 0.0))
	{
		[branch] if (ENABLE_LL)
		{
			if (!isLinear)
				color = CompensateConvertedColor(AuthoredGammaToLinear(color));
			color = GamutTransform(color);
		}
		color = AdjustUtilityColor(color, adjustment);
#	if defined(TRUE_PBR)
		return color * PBRLightingCompensation;  // Compensate for traditional Lambertian diffuse
#	else
		return color;
#	endif
	}

	float3 SceneGammaToLinear(float3 color);
	float3 SceneLinearToGamma(float3 color);

	float3 EffectLight(float3 color, bool isLinear = false)
	{
		return ENABLE_LL ? (isLinear ? GamutTransform(color) : SceneGammaToLinear(color)) : color;
	}

	float3 EffectLightToGamma(float3 color)
	{
		return ENABLE_LL ? SceneLinearToGamma(color) : color;
	}

	float3 SceneGammaToLinear(float3 color)
	{
		float3 linearColor = SkyrimGammaToLinear(color);
		return ENABLE_LL ? GamutTransform(sign(color) * linearColor) : linearColor;
	}

	float3 SceneLinearToGamma(float3 color)
	{
		float3 sourceColor = (ENABLE_LL && ENABLE_ACEScg) ? AP1TosRGB(color) : color;
		float3 gammaColor = LinearToSkyrimGamma(sourceColor);
		return ENABLE_LL ? sign(sourceColor) * gammaColor : gammaColor;
	}

	/** @brief Adjusts effect lighting while retaining the scene blending domain. */
	float3 AdjustUtilityEffectColor(float3 color, float2 adjustment)
	{
		[branch] if (adjustment.x != 1.0 || adjustment.y != 0.0)
			color = EffectLightToGamma(AdjustUtilityColor(EffectLight(color), adjustment));
		return color;
	}

	/** @brief Adjusts the weather or ambient lighting used by effect meshes. */
	float3 WeatherEffect(float3 color, bool isSkyObject, bool useSceneAdjustment = false)
	{
		float2 adjustment = isSkyObject ? SharedData::csUtilitySettings.skyStaticColor : SharedData::csUtilitySettings.effectColor;
		if (useSceneAdjustment) {
			adjustment.x *= SharedData::csUtilitySettings.sceneColor.x;
			adjustment.y += SharedData::csUtilitySettings.sceneColor.y;
		}
		return AdjustUtilityColor(color, adjustment);
	}

	/** @brief Forward menu models use their own lights even when the world renders behind them. */
	bool UseSceneLighting()
	{
#	if defined(PSHADER) && defined(LIGHTING) && !defined(EFFECT) && !defined(DEFERRED)
		return (Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::InWorld | Permutation::ExtraFlags::InReflection)) != 0;
#	else
		return true;
#	endif
	}

	float3 DirectionalLight(float3 color, bool isLinear = false)
	{
		const bool useSceneLighting = UseSceneLighting();
		return Light(color, isLinear, useSceneLighting ? SharedData::csUtilitySettings.directionalLightColor : float2(1.0, 0.0)) *
		       (((ENABLE_LL && !isLinear) ? Math::PI : 1.0f) *
				   (useSceneLighting ? SharedData::csUtilitySettings.directionalLightMult : 1.0f));
	}

	float GetPointLightMultiplier(bool isLinear)
	{
		return (ENABLE_LL && isLinear) ? SharedData::csUtilitySettings.linearPointLightMult : SharedData::csUtilitySettings.pointLightMult;
	}

	float GetPointLightTypeMultiplier(bool isLinear, uint lightFlags)
	{
		const bool useLinearMultiplier = ENABLE_LL && isLinear;
		if ((lightFlags & PointLightFlagSpot) != 0)
			return useLinearMultiplier ? SharedData::csUtilitySettings.linearSpotlightMult : SharedData::csUtilitySettings.spotlightMult;
		if ((lightFlags & PointLightFlagOmnidirectionalBulb) != 0)
			return useLinearMultiplier ? SharedData::csUtilitySettings.linearOmnidirectionalBulbMult : SharedData::csUtilitySettings.omnidirectionalBulbMult;
		return 1.0f;
	}

	/** @brief Selects global and type-specific adjustments without decoding a light twice. */
	float2 GetPointLightColorAdjustment(bool isLinear, uint lightFlags)
	{
		const bool useLinear = ENABLE_LL && isLinear;
		float2 adjustment = useLinear ? SharedData::csUtilitySettings.linearPointLightColor : SharedData::csUtilitySettings.pointLightColor;
		float2 typeAdjustment = float2(1.0, 0.0);
		if ((lightFlags & PointLightFlagSpot) != 0)
			typeAdjustment = useLinear ? SharedData::csUtilitySettings.linearSpotlightColor : SharedData::csUtilitySettings.spotlightColor;
		else if ((lightFlags & PointLightFlagOmnidirectionalBulb) != 0)
			typeAdjustment = useLinear ? SharedData::csUtilitySettings.linearOmnidirectionalBulbColor : SharedData::csUtilitySettings.omnidirectionalBulbColor;
		adjustment.x *= typeAdjustment.x;
		adjustment.y += typeAdjustment.y;
		return adjustment;
	}

	float LegacyLightFalloff(float attenuation)
	{
		return ENABLE_LL ? SkyrimGammaToLinear(attenuation) : attenuation;
	}

	float3 PointLight(float3 color, bool isLinear = false, uint lightFlags = 0)
	{
		const bool useSceneLighting = UseSceneLighting();
		return Light(color, isLinear, useSceneLighting ? GetPointLightColorAdjustment(isLinear, lightFlags) : float2(1.0, 0.0)) *
		       (((ENABLE_LL && !isLinear) ? Math::PI : 1.0f) *
				   (useSceneLighting ? GetPointLightMultiplier(isLinear) * GetPointLightTypeMultiplier(isLinear, lightFlags) : 1.0f));
	}

	float3 EffectPointLight(float3 color, bool isLinear = false, uint lightFlags = 0)
	{
		[branch] if (ENABLE_LL)
		{
			if (!isLinear)
				color = CompensateConvertedColor(AuthoredGammaToLinear(color));
			color = GamutTransform(color);
		}
		return AdjustUtilityColor(color, GetPointLightColorAdjustment(isLinear, lightFlags)) *
		       GetPointLightMultiplier(isLinear) *
		       GetPointLightTypeMultiplier(isLinear, lightFlags);
	}

	uint GetVanillaPointLightFlags(uint lightIndex)
	{
#	if defined(PSHADER) && defined(CS_UTILITY) && !defined(LIGHT_LIMIT_FIX)
		if (lightIndex >= MaxVanillaPointLightFlags)
			return 0;
		uint component = lightIndex % PackedPointLightFlagVectorSize;
		return lightIndex < PackedPointLightFlagVectorSize ? CSUtilityPointLightFlags0[component] : CSUtilityPointLightFlags1[component];
#	else
		return 0;
#	endif
	}
#	if defined(LIGHTING)
	float3 EmitColor(float3 color, float materialMultiplier = 1.0)
	{
		if (ENABLE_LL) {
			const float emissiveSign = emissiveMult < 0.0f ? -1.0f : 1.0f;
			const float emissiveDivisor = emissiveSign * max(abs(emissiveMult), MinEmissiveDivisor);
			color = AdjustUtilityColor(GamutTransform(color / emissiveDivisor), SharedData::csUtilitySettings.emitColor) * (emissiveMult * materialMultiplier);
		} else
			color = AdjustUtilityColor(color * materialMultiplier, SharedData::csUtilitySettings.emitColor);
		return color * SharedData::csUtilitySettings.emitColorMult;
	}
#	endif

	float3 Glowmap(float3 color)
	{
#	if defined(TRUE_PBR)
		color = ENABLE_LL ? GamutTransform(color) : LinearToSrgb(color);
#	else
		if (ENABLE_LL)
			color = GamutTransform(color);
#	endif
		return AdjustUtilityColor(color, SharedData::csUtilitySettings.glowmapColor) * SharedData::csUtilitySettings.glowmapMult;
	}

	float3 EffectLighting(float3 color)
	{
		float multiplier = SharedData::csUtilitySettings.effectLightingMult;
		return AdjustUtilityEffectColor(color, SharedData::csUtilitySettings.effectLightingColor) *
		       (ENABLE_LL ? pow(abs(multiplier), 1.0 / GameGamma) : multiplier);
	}

	float3 Ambient(float3 color)
	{
		color = AuthoredColor(color);
		if (UseSceneLighting())
			color = AdjustUtilityColor(color, SharedData::csUtilitySettings.ambientLightColor) * SharedData::csUtilitySettings.ambientLightMult;
		return color * (ENABLE_LL ? SharedData::linearLightingSettings.ambientMult : 1.0);
	}

	float3 Fog(float3 color)
	{
		float gammaOffset = SharedData::csUtilitySettings.fogGammaOffset;
		float saturation = SharedData::csUtilitySettings.fogSaturation;
#	if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled && SharedData::exponentialHeightFogSettings.disableVanillaFog) {
			gammaOffset = 0.0;
			saturation = 1.0;
		}
#	endif
		return AdjustUtilityColor(AdjustedAuthoredColor(color, gammaOffset), float2(saturation, 0.0));
	}

	float FogAlpha(float alpha)
	{
		float gammaOffset = SharedData::csUtilitySettings.fogAlphaGammaOffset;
		alpha = gammaOffset == 0.0 ? alpha : pow(saturate(alpha), clamp(1.0 + gammaOffset, MinAdjustedGamma, MaxAdjustedGamma));
		return saturate(alpha * SharedData::csUtilitySettings.fogIntensity);
	}

	float3 BlendFog(float3 color, float3 fogColor, float fogFactor, float colorScale, float fogColorScale)
	{
		fogFactor = FogAlpha(fogFactor);
		if (!ENABLE_LL)
			return lerp(colorScale * color, fogColorScale * fogColor, fogFactor);

		float3 linearSrgbColor = ENABLE_ACEScg ? AP1TosRGB(color) : color;
		float3 linearSrgbFogColor = ENABLE_ACEScg ? AP1TosRGB(fogColor) : fogColor;
		float3 gammaColor = colorScale * LinearToAuthoredGamma(linearSrgbColor);
		float3 gammaFogColor = fogColorScale * LinearToAuthoredGamma(linearSrgbFogColor);
		return DecodeAuthoredColor(lerp(gammaColor, gammaFogColor, fogFactor));
	}

	float3 BlendFog(float3 color, float3 fogColor, float fogFactor)
	{
		return BlendFog(color, fogColor, fogFactor, 1.0, 1.0);
	}

	float3 Sky(float3 color)
	{
#	if defined(CLOUDS)
		return AdjustedAuthoredColor(color, SharedData::csUtilitySettings.cloudGammaOffset);
#	else
		return AdjustedAuthoredColor(color, SharedData::csUtilitySettings.skyGammaOffset);
#	endif
	}

	float3 Water(float3 color)
	{
		return AdjustUtilityColor(AdjustedAuthoredColor(color, SharedData::csUtilitySettings.waterGammaOffset), float2(SharedData::csUtilitySettings.waterSaturation, 0.0));
	}

	float VolumetricLighting(float intensity)
	{
		float gammaOffset = SharedData::csUtilitySettings.vlGammaOffset;
		if (ENABLE_LL)
			intensity = AuthoredGammaToLinear(intensity.xxx, gammaOffset).x;
		else if (gammaOffset != 0.0)
			intensity = sign(intensity) * pow(abs(intensity), clamp(1.0 + gammaOffset, MinAdjustedGamma, MaxAdjustedGamma));
		return intensity * SharedData::csUtilitySettings.vlIntensity;
	}

	float3 RadianceToLinear(float3 color)
	{
		[branch] if (!ENABLE_LL)
			color = SkyrimGammaToLinear(color);
		return color;
	}

	float IrradianceToLinear(float color)
	{
		[branch] if (!ENABLE_LL)
			color = SkyrimGammaToLinear(color);
		return color;
	}

	float IrradianceToGamma(float color)
	{
		[branch] if (!ENABLE_LL)
			color = LinearToSkyrimGamma(color);
		return color;
	}

	float3 IrradianceToLinear(float3 color)
	{
		[branch] if (!ENABLE_LL)
			color = SkyrimGammaToLinear(color);
		return color;
	}

	float3 IrradianceToGamma(float3 color)
	{
		[branch] if (!ENABLE_LL)
			color = LinearToSkyrimGamma(color);
		return color;
	}

	float VanillaNormalization()
	{
		return ENABLE_LL ? 1.0 / Math::PI : 1.0f;
	}
#else
	const static float PBRLightingScale = 1.0;
	const static float ReflectionNormalisationScale = 1.0;
	const static float PBRLightingCompensation = Math::PI;

	float3 Diffuse(float3 color)
	{
#	if defined(TRUE_PBR)
		return LinearToSrgb(color);
#	else
		return color;
#	endif
	}

	float3 Light(float3 color)
	{
#	if defined(TRUE_PBR)
		return color * Math::PI;  // Compensate for traditional Lambertian diffuse
#	else
		return color;
#	endif
	}
#endif

	namespace Correct
	{
		static const float3x3 BT709_2_OKLABLMS = {
			0.4122214708f, 0.5363325363f, 0.0514459929f,
			0.2119034982f, 0.6806995451f, 0.1073969566f,
			0.0883024619f, 0.2817188376f, 0.6299787005f
		};
		static const float3x3 OKLABLMS_2_OKLAB = {
			0.2104542553f, 0.7936177850f, -0.0040720468f,
			1.9779984951f, -2.4285922050f, 0.4505937099f,
			0.0259040371f, 0.7827717662f, -0.8086757660f
		};
		float3 BT709ToOKLab(float3 bt709)
		{
			float3 lms = mul(BT709_2_OKLABLMS, bt709);
			lms = pow(abs(lms), 1.0 / 3.0) * sign(lms);
			return mul(OKLABLMS_2_OKLAB, lms);
		}

		static const float3x3 OKLAB_2_OKLABLMS = {
			1.f, 0.3963377774f, 0.2158037573f,
			1.f, -0.1055613458f, -0.0638541728f,
			1.f, -0.0894841775f, -1.2914855480f
		};
		static const float3x3 OKLABLMS_2_BT709 = {
			4.0767416621f, -3.3077115913f, 0.2309699292f,
			-1.2684380046f, 2.6097574011f, -0.3413193965f,
			-0.0041960863f, -0.7034186147f, 1.7076147010f
		};
		float3 OkLabToBT709(float3 oklab)
		{
			float3 lms = mul(OKLAB_2_OKLABLMS, oklab);
			lms = lms * lms * lms;
			return mul(OKLABLMS_2_BT709, lms);
		}

		float3 OkLabToOkLCh(float3 oklab)
		{
			float l = oklab.x;
			float a = oklab.y;
			float b = oklab.z;
			return float3(l, sqrt((a * a) + (b * b)), atan2(b, a));
		}

		float3 OkLChToOkLab(float3 oklch)
		{
			float l = oklch.x;
			float c = oklch.y;
			float h = oklch.z;
			return float3(l, c * cos(h), c * sin(h));
		}

		float3 OkLChToBT709(float3 oklch)
		{
			float3 oklab = OkLChToOkLab(oklch);
			return OkLabToBT709(oklab);
		}

		// from Pumbo
		// 0 None
		// 1 Reduce saturation and increase brightness until luminance is >= 0
		// 2 Clip negative colors (makes luminance >= 0)
		// 3 Snap to black
		void FixColorGradingLUTNegativeLuminance(inout float3 col, uint type = 1)
		{
			if (type <= 0) {
				return;
			}

			float luminance = RGBToLuminance(col.xyz);
			if (luminance < -FLT_MIN)  // 1.175494351e-38f
			{
				if (type == 1) {
					// Make the color more "SDR" (less saturated, and thus less beyond Rec.709) until the luminance is not negative anymore (negative luminance means the color was beyond Rec.709 to begin with, unless all components were negative).
					// This is preferrable to simply clipping all negative colors or snapping to black, because it keeps some HDR colors, even if overall it's still "black", luminance wise.
					// This should work even in case "positiveLuminance" was <= 0, as it will simply make the color black.
					float3 positiveColor = max(col.xyz, 0.0);
					float3 negativeColor = min(col.xyz, 0.0);
					float positiveLuminance = RGBToLuminance(positiveColor);
					float negativeLuminance = RGBToLuminance(negativeColor);
#pragma warning(disable: 4008)
					float negativePositiveLuminanceRatio = positiveLuminance / -negativeLuminance;
#pragma warning(default: 4008)
					negativeColor.xyz *= negativePositiveLuminanceRatio;
					col.xyz = positiveColor + negativeColor;
				} else if (type == 2) {
					// This can break gradients as it snaps colors to brighter ones (it depends on how the displays clips HDR10 or scRGB invalid colors)
					col.xyz = max(col.xyz, 0.0);
				} else  // if (type >= 3)
				{
					col.xyz = 0.0;
				}
			}
		}

		float3 Hue(float3 incorrect_color, float3 correct_color, float strength = 1.f)
		{
			if (strength == 0.f)
				return incorrect_color;

			float3 correct_lab = BT709ToOKLab(correct_color);
			float3 correct_lch = OkLabToOkLCh(correct_lab);

			float3 incorrect_lab = BT709ToOKLab(incorrect_color);
			float3 incorrect_lch = OkLabToOkLCh(incorrect_lab);
			if (strength == 1.f) {
				incorrect_lch[2] = correct_lch[2];
			} else {
				float old_chroma = incorrect_lch[1];

				incorrect_lab.yz = lerp(incorrect_lab.yz, correct_lab.yz, strength);
				incorrect_lch = OkLabToOkLCh(incorrect_lab);
				incorrect_lch[1] = old_chroma;
			}

			float3 color = OkLChToBT709(incorrect_lch);

			return color;
		}

	}  // namespace Correct
}

// ============================================================================
// DICE Tonemapping Support
// Adapted from Luma Framework (MIT License - Copyright (c) 2024+ Filippo Tarpini)
// https://github.com/Filoppi/Luma-Framework
// ============================================================================

static const float HDR10_MaxWhiteNits = 10000.0;

#define GCT_NONE 0
#define GCT_POSITIVE 1
#define GCT_SATURATE 2
#define GCT_MIRROR 3
#define GCT_DEFAULT GCT_NONE

#define CS_BT709 0
#define CS_BT2020 1
#define CS_DEFAULT CS_BT709

static const float3 Rec2020_Luminance = float3(0.2627066, 0.6779996, 0.0592938);

static const float3x3 DICE_BT709_2_BT2020 = {
	0.627403914928436279296875f, 0.3292830288410186767578125f, 0.0433130674064159393310546875f,
	0.069097287952899932861328125f, 0.9195404052734375f, 0.011362315155565738677978515625f,
	0.01639143936336040496826171875f, 0.08801330626010894775390625f, 0.895595252513885498046875f
};

static const float3x3 DICE_BT2020_2_BT709 = {
	1.66049098968505859375f, -0.58764111995697021484375f, -0.072849862277507781982421875f,
	-0.12455047667026519775390625f, 1.13289988040924072265625f, -0.0083494223654270172119140625f,
	-0.01815076358616352081298828125f, -0.100578896701335906982421875f, 1.11872971057891845703125f
};

static const float DICE_PQ_M1 = 0.1593017578125;
static const float DICE_PQ_M2 = 78.84375;
static const float DICE_PQ_C1 = 0.8359375;
static const float DICE_PQ_C2 = 18.8515625;
static const float DICE_PQ_C3 = 18.6875;

float max3(float3 v) { return max(v.x, max(v.y, v.z)); }
float min3(float3 v) { return min(v.x, min(v.y, v.z)); }
float average(float3 v) { return (v.x + v.y + v.z) / 3.0; }
float safeDivision(float a, float b, float fallback = 0) { return (b == 0) ? fallback : (a / b); }
float3 safeDivision(float3 a, float3 b, float3 fallback = 0)
{
	return float3(
		(b.x == 0) ? fallback.x : (a.x / b.x),
		(b.y == 0) ? fallback.y : (a.y / b.y),
		(b.z == 0) ? fallback.z : (a.z / b.z));
}
float Sign_Fast(float x) { return (x >= 0) ? 1.0 : -1.0; }
float3 Sign_Fast(float3 x) { return float3(Sign_Fast(x.x), Sign_Fast(x.y), Sign_Fast(x.z)); }

float GetLuminance(float3 color, uint colorSpace = CS_DEFAULT)
{
	return (colorSpace == CS_BT2020) ? dot(color, Rec2020_Luminance) : Color::RGBToLuminance(color);
}

float3 FromColorSpaceToColorSpace(float3 color, uint colorSpaceIn, uint colorSpaceOut)
{
	if (colorSpaceIn == CS_BT709 && colorSpaceOut == CS_BT2020)
		return mul(DICE_BT709_2_BT2020, color);
	if (colorSpaceIn == CS_BT2020 && colorSpaceOut == CS_BT709)
		return mul(DICE_BT2020_2_BT709, color);
	return color;
}

float3 Linear_to_PQ(float3 c, int clampType = GCT_DEFAULT)
{
	float3 s = Sign_Fast(c);
	if (clampType == GCT_POSITIVE)
		c = max(c, 0.0);
	else if (clampType == GCT_SATURATE)
		c = saturate(c);
	else if (clampType == GCT_MIRROR)
		c = abs(c);
	float3 p = pow(c, DICE_PQ_M1);
	float3 pqResult = pow((DICE_PQ_C1 + DICE_PQ_C2 * p) / (1.0 + DICE_PQ_C3 * p), DICE_PQ_M2);
	return (clampType == GCT_MIRROR) ? pqResult * s : pqResult;
}

float3 PQ_to_Linear(float3 c, int clampType = GCT_DEFAULT)
{
	float3 s = Sign_Fast(c);
	if (clampType == GCT_POSITIVE)
		c = max(c, 0.0);
	else if (clampType == GCT_SATURATE)
		c = saturate(c);
	else if (clampType == GCT_MIRROR)
		c = abs(c);
	float3 p = pow(c, 1.0 / DICE_PQ_M2);
	float3 lin = pow(max(p - DICE_PQ_C1, 0.0) / (DICE_PQ_C2 - DICE_PQ_C3 * p), 1.0 / DICE_PQ_M1);
	return (clampType == GCT_MIRROR) ? lin * s : lin;
}

#endif  //__COLOR_DEPENDENCY_HLSL__

#if defined(COLOR_HSV) && !defined(COLOR_HSV_INCLUDED)
#define COLOR_HSV_INCLUDED

namespace Color
{
	static const float HSVSectorCount = 6.0;
	static const float3 HSVHueOffsets = float3(0.0, 2.0 / 3.0, 1.0 / 3.0);

	float3 RGBtoHSV(float3 color)
	{
		color = max(color, 0.0);
		float value = max(color.r, max(color.g, color.b));
		float chroma = value - min(color.r, min(color.g, color.b));
		float hue = 0.0;
		float saturation = 0.0;
		if (chroma > 0.0) {
			saturation = chroma / value;
			float3 delta = (value - color) / chroma;
			delta.rgb -= delta.brg;
			delta.rg += HSVSectorCount * float2(1.0 / 3.0, 2.0 / 3.0);
			hue = color.r >= value ? delta.b : (color.g >= value ? delta.r : delta.g);
			hue = frac(hue / HSVSectorCount);
		}
		return float3(hue, saturation, value);
	}

	float3 HSVtoRGB(float3 color)
	{
		float3 hue = saturate(abs(frac(color.xxx + HSVHueOffsets) * HSVSectorCount - HSVSectorCount * 0.5) - 1.0);
		return lerp(1.0, hue, color.y) * color.z;
	}
}

#endif
