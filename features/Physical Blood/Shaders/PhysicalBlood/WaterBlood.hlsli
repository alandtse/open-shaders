#ifndef PHYSICAL_BLOOD_WATER_INCLUDED
#define PHYSICAL_BLOOD_WATER_INCLUDED
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"

#include "ScreenSpacePhysicalParticles/BloodMaterial.hlsli"

#include "Common/SceneAmbient.hlsli"
#include "Common/SceneSunlight.hlsli"

// Water vertices are camera-relative, whereas the blood density field uses absolute world XY.

Texture2D<float2> PhysicalBloodWaterDensity : register(t96);
Texture2D<float4> PhysicalBloodPigmentAtlas : register(t97);
SamplerState PhysicalBloodLinearClampSampler : register(s12);
cbuffer PhysicalBloodWaterField : register(b10)
{
	float2 PhysicalBloodCenter;
	float2 PhysicalBloodPreviousCenter;
	float PhysicalBloodExtent;
	float PhysicalBloodFlowStep;
	float PhysicalBloodDiffusionBlend;
	float PhysicalBloodDecayMultiplier;
	float PhysicalBloodCoreReleaseFraction;
	float PhysicalBloodFlowOffsetX;
	float PhysicalBloodFlowOffsetY;
	float PhysicalBloodFlowWidth;
	float PhysicalBloodFlowHeight;
	uint PhysicalBloodDensityActive;
	float2 PhysicalBloodInverseDimensions;
	float PhysicalBloodWaterOpacity;
	float PhysicalBloodWaterReserved;
	float2 PhysicalBloodWaterPadding;
};

bool HasPhysicalBloodWaterDensity()
{
	return PhysicalBloodDensityActive != 0u;
}

float SamplePhysicalBloodCubicBSpline(float2 uv, float2 inverseDimensions)
{
	float2 size = rcp(inverseDimensions);
	float2 texelPosition = uv * size - 0.5f;
	float2 base = floor(texelPosition);
	float2 fraction = texelPosition - base;
	float2 fraction2 = fraction * fraction;
	float2 fraction3 = fraction2 * fraction;

	float2 weight0 = (1.0f - 3.0f * fraction + 3.0f * fraction2 - fraction3) / 6.0f;
	float2 weight1 = (4.0f - 6.0f * fraction2 + 3.0f * fraction3) / 6.0f;
	float2 weight2 = (1.0f + 3.0f * fraction + 3.0f * fraction2 - 3.0f * fraction3) / 6.0f;
	float2 weight3 = fraction3 / 6.0f;
	float2 group0 = weight0 + weight1;
	float2 group1 = weight2 + weight3;

	float2 uv0 = (base - 1.0f + weight1 / group0 + 0.5f) * inverseDimensions;
	float2 uv1 = (base + 1.0f + weight3 / group1 + 0.5f) * inverseDimensions;
	float2 halfTexel = 0.5f * inverseDimensions;
	uv0 = clamp(uv0, halfTexel, 1.0f - halfTexel);
	uv1 = clamp(uv1, halfTexel, 1.0f - halfTexel);

	float2 density00 = PhysicalBloodWaterDensity.SampleLevel(
		PhysicalBloodLinearClampSampler, float2(uv0.x, uv0.y), 0);
	float2 density10 = PhysicalBloodWaterDensity.SampleLevel(
		PhysicalBloodLinearClampSampler, float2(uv1.x, uv0.y), 0);
	float2 density01 = PhysicalBloodWaterDensity.SampleLevel(
		PhysicalBloodLinearClampSampler, float2(uv0.x, uv1.y), 0);
	float2 density11 = PhysicalBloodWaterDensity.SampleLevel(
		PhysicalBloodLinearClampSampler, float2(uv1.x, uv1.y), 0);
	float2 density = density00 * group0.x * group0.y + density10 * group1.x * group0.y +
	                 density01 * group0.x * group1.y + density11 * group1.x * group1.y;
	return density.x + density.y;
}

float GetPhysicalBloodWaterDensity(float3 cameraRelativePosition, uint eyeIndex)
{
	float2 worldPosition = cameraRelativePosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy;
	float2 uv = (worldPosition - PhysicalBloodCenter) / max(PhysicalBloodExtent, 1.0f) + 0.5f;
	if (any(uv < 0.0f) || any(uv >= 1.0f))
		return 0.0f;
	return SamplePhysicalBloodCubicBSpline(uv, PhysicalBloodInverseDimensions);
}

float4 GetPhysicalBloodWaterTint(float3 cameraRelativePosition, float3 normal, float shadow, float skylightingDiffuse, uint eyeIndex)
{
	float4 tint = 0.0f;
	[branch] if (HasPhysicalBloodWaterDensity())
	{
		float density = max(GetPhysicalBloodWaterDensity(cameraRelativePosition, eyeIndex), 0.0f);
		if (density > 0.0f) {
			float opacity = saturate(1.0f - exp(-density * 1.35f)) *
			                saturate(PhysicalBloodWaterOpacity);
			float3 pigment = PhysicalBloodPigmentAtlas.SampleLevel(
														  PhysicalBloodLinearClampSampler, float2(0.1f, 0.1f), 4.0f)
			                     .rgb;
			pigment = PhysicalBloodColor(pigment);
			float3 ambient = Color::Ambient(max(0.0f, SharedData::GetAmbient(normal)));
			ambient = SceneAmbient::ApplyIBL(ambient, normal, skylightingDiffuse, cameraRelativePosition, true, false);
			float cosine = saturate(dot(normal, SharedData::DirLightDirection.xyz));
			float3 direct = SceneSunlight::ApplyAtmosphere(ShadowSampling::GetDirectionalLighting(), cameraRelativePosition, eyeIndex, PhysicalBloodLinearClampSampler) * cosine * shadow;
			direct *= SSPPColor::BRDFScale * DirectLighting::SunTint(cameraRelativePosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
			float3 albedo = pigment * Color::PBRLightingScale;
			float3 ambientPart = albedo * ambient;
			float3 bloodColor = ambientPart + albedo * direct;
#if defined(SKYLIGHTING)
			if (SceneAmbient::SkylightingAppliesToAmbient())
				Skylighting::ApplySkylighting(bloodColor, ambientPart, albedo, skylightingDiffuse);
#endif
			tint = float4(bloodColor, opacity);
		}
	}
	return tint;
}

// Call before applying atmospheric fog or underwater attenuation.
float3 ApplyPhysicalBloodWaterTint(float3 color, float3 cameraRelativePosition, float3 normal, float shadow, float skylightingDiffuse, uint eyeIndex)
{
	float4 tint = GetPhysicalBloodWaterTint(cameraRelativePosition, normal, shadow, skylightingDiffuse, eyeIndex);
	return lerp(color, tint.rgb, tint.a);
}

#endif
