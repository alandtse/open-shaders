#ifndef SSPP_ACTOR_COATING_MATERIAL_INCLUDED
#define SSPP_ACTOR_COATING_MATERIAL_INCLUDED
#include "ScreenSpacePhysicalParticles/Actors/ActorBloodDecay.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorCoatingDrawData.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorCoatingLimits.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorGeneratedUV.hlsli"
#include "ScreenSpacePhysicalParticles/BloodMaterial.hlsli"
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
Texture2D<float2> ActorSnowGrain : register(t120);
Texture2DArray<float2> ActorCoatings : register(t121);
Texture2D<float4> ActorBloodPigment : register(t122);
/** @brief Returns the share of stored snow that is still frozen. */
float FrozenActorSnow(float amount)
{
	return CoatingMeltwaterExponent > 0 ? saturate((amount - SSPP_SKIN_THAW_LEVEL) / (1 - SSPP_SKIN_THAW_LEVEL)) : amount;
}
/** @brief Returns how wet melted snow leaves bare skin at a coating coordinate. */
float ActorMeltwater(float2 uv, SamplerState materialSampler)
{
	float meltwater = 0;
	[branch] if (CoatingMeltwaterExponent > 0 && CoatingSnow != 0 && CoatingSlot < SSPP_COATING_SURFACES && all(uv >= 0) && all(uv <= 1))
	{
		float amount = saturate(ActorCoatings.SampleLevel(materialSampler, float3(uv, CoatingSlot), 0).g * CoatingSnowScale);
		meltwater = pow(saturate(amount / SSPP_SKIN_THAW_LEVEL), CoatingMeltwaterExponent) * (1 - FrozenActorSnow(amount));
	}
	return meltwater;
}
float4 ApplyActorCoating(float2 uv, SamplerState materialSampler, inout MaterialProperties material, inout float3 baseColor)
{
	float4 coating = 0;
	float2 grainUV = uv * CoatingGrainScale, grainDX = ddx(grainUV), grainDY = ddy(grainUV);
	float grain = .5;
	[branch] if (CoatingEnabled != 0 && CoatingSlot < SSPP_COATING_SURFACES && all(uv >= 0) && all(uv <= 1))
	{
		float2 stored = ActorCoatings.SampleLevel(materialSampler, float3(uv, CoatingSlot), 0);
		coating.rb = saturate(float2(ActorBloodDecay(stored.r, CoatingBloodScale), stored.g * CoatingSnowScale));
		coating.r *= CoatingBlood != 0;
		coating.b = FrozenActorSnow(coating.b);
		coating.ba *= CoatingSnow != 0;
		float2 grains = ActorSnowGrain.SampleGrad(materialSampler, frac(grainUV), grainDX, grainDY);
		grain = grains.r;
		float amount = coating.b;
		float threshold = lerp(.76, .42, amount);
		float grainCoverage = smoothstep(threshold - .07, threshold + .07, grain);
		coating.b = saturate(amount * 2) * grainCoverage;
	}
	float blood = smoothstep(.02, .4, coating.r) * (1 - coating.b), snow = coating.b, coverage = blood + snow;
	[branch] if (coverage > 0)
	{
		float wet = smoothstep(ActorBloodDryFloor, .85, coating.r);
		// Sample (0.9, 0.7) at mip 4 hits the opaque round atlas cell.
		float3 pigment = ActorBloodPigment.SampleLevel(materialSampler, float2(.9, .7), 4).rgb;
		float3 bloodColor = PhysicalBloodColor(pigment);
		float3 snowColor = lerp(.68f, .86f, grain).xxx * CoatingSnowBrightness;
#if defined(TRUE_PBR)
		snowColor = SSPPColor::LinearSRGBToWorking(Color::DecodeSRGB(snowColor));
#else
		snowColor = ColorManagement::SRGBToWorking(snowColor);
#endif
		// Divide by nominal blood-on-white albedo (0.08) to approximate cloth transmittance.
		float3 bloodTint = saturate(bloodColor / .08f);
		float3 stainColor = max(material.BaseColor * bloodTint, bloodColor);
		float3 coveredColor = (stainColor * blood + Color::Albedo(snowColor) * snow) / coverage;
		float roughness = (PhysicalBloodRoughness(1 - wet) * blood + CoatingSnowRoughness * snow) / coverage;
		material.BaseColor = lerp(material.BaseColor, coveredColor, coverage);
		baseColor = material.BaseColor;
		material.Roughness = lerp(material.Roughness, roughness, coverage);
		float3 coatingF0 = (PhysicalBloodF0 * blood + .018f * snow) / coverage;
		material.F0 = lerp(material.F0, coatingF0, coverage);
#if defined(TRUE_PBR)
		material.Metallic *= 1 - coverage;
		material.CoatStrength *= 1 - coverage;
		material.FuzzWeight *= 1 - coverage;
		material.Thickness = lerp(material.Thickness, 1, coverage);
		material.SubsurfaceColor *= 1 - coverage;
		material.ActorCoatingCoverage = coverage;
#else
		float shininess = max(2 / pow(max(roughness, .05f), 4) - 2, 0);
		material.Shininess = lerp(material.Shininess, shininess, coverage);
		material.Glossiness = lerp(material.Glossiness, 1, coverage);
		material.SpecularColor = lerp(material.SpecularColor, coatingF0, coverage);
#	if defined(RIM_LIGHTING) || defined(SOFT_LIGHTING)
		material.rimSoftLightColor *= 1 - coverage;
#	endif
#	if defined(BACK_LIGHTING)
		material.backLightColor *= 1 - coverage;
#	endif
#	if defined(CS_SKIN) && defined(SKIN)
		material.RoughnessSecondary = lerp(material.RoughnessSecondary, roughness, coverage);
		material.SecondarySpecIntensity *= 1 - coverage;
		material.Thickness = lerp(material.Thickness, 1, coverage);
		material.SubsurfaceColor *= 1 - coverage;
		material.FuzzWeight *= 1 - coverage;
#	endif
#endif
	}
	return float4(coverage, snow, smoothstep(.35, .85, coating.r), 0);
}
#endif
