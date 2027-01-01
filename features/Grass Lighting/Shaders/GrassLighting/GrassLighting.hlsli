#ifndef GRASS_LIGHTING_HLSLI
#define GRASS_LIGHTING_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/PBRMath.hlsli"

namespace GrassLighting
{
	static const float LegacyTransmissionSaturation = 1.15;
	static const float LegacyGreenTransmissionBlend = 0.17;
	static const float LegacyTransmissionScale = 0.5;
	static const float LegacyMinimumForwardScatter = 0.25;

	float3 GetLegacyTransmissionTint(float3 albedo)
	{
		albedo = max(albedo, 0.0);
		float grey = dot(albedo, 0.333333.xxx);
		float3 tint = max(lerp(grey.xxx, albedo, LegacyTransmissionSaturation), 0.0);
		float greenDominance = saturate((albedo.g - max(albedo.r, albedo.b)) / max(albedo.g, EPSILON_DIVISION));
		tint.r = lerp(tint.r, tint.g, LegacyGreenTransmissionBlend * greenDominance);
		return tint;
	}

	float GetLegacyTransmissionFactor(float backLight, float VdotL, float amount)
	{
		backLight = backLight * backLight * (3.0 - 2.0 * backLight);
		float forwardScatter = saturate(-VdotL);
		forwardScatter *= forwardScatter;
		return LegacyTransmissionScale * amount * backLight * lerp(LegacyMinimumForwardScatter, 1.0, forwardScatter);
	}

	/// @param transmissionAlbedo PBR::GetThinSurfaceTransmissionAlbedo, or without the new lighting model GetLegacyTransmissionTint of the albedo.
	void GetDirectLighting(float3 reflectionAlbedo, float3 frontTransmissionAlbedo, float3 transmissionAlbedo,
		float3 irradiance, float NdotL, float VdotL, float wrap,
		float reflectionShadow, float2 transmissionShadows, out float3 reflection, out float3 transmission, float2 disk = float2(0.0, 1.0))
	{
		const float2 unwrapped = PBR::GetThinSurfaceUnwrappedCosines(NdotL, disk);
		const float normalization = SharedData::grassLightingSettings.EnableNewLightingModel ? PBR::GetThinSurfaceWrapNormalization(wrap) : 1.0;
		const float front = LightDisk::WrappedCosine(NdotL, wrap, normalization, disk, unwrapped.x);
		[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
			PBR::GetThinSurfaceDirectScattering(reflectionAlbedo, frontTransmissionAlbedo, transmissionAlbedo, irradiance,
				float2(front, LightDisk::WrappedCosine(-NdotL, wrap, normalization, disk, unwrapped.y)), unwrapped.x, reflectionShadow, transmissionShadows, reflection, transmission);
		else
		{
			reflection = reflectionAlbedo * irradiance * (reflectionShadow * front / (1.0 + wrap));
			transmission = transmissionAlbedo * irradiance * (min(transmissionShadows.x, transmissionShadows.y) * GetLegacyTransmissionFactor(unwrapped.y, VdotL, SharedData::grassLightingSettings.SubsurfaceScatteringAmount));
		}
	}

	float GetRainWetness()
	{
#if defined(WETNESS_EFFECTS)
		return saturate(SharedData::wetnessEffectsSettings.Wetness * SharedData::wetnessEffectsSettings.MaxRainWetness);
#else
		return 0.0;
#endif
	}

	void GetSubsurfaceAlbedos(float3 albedo, float amount, float balance,
		out float3 reflectionAlbedo, out float3 frontTransmissionAlbedo, out float3 backTransmissionAlbedo)
	{
		[branch] if (SharedData::grassLightingSettings.EnableNewLightingModel)
		{
			float reflectionWeight;
			PBR::GetThinSurfaceSubsurfaceAlbedos(albedo, albedo, 1.0 - 0.5 * saturate(amount), balance,
				reflectionWeight, frontTransmissionAlbedo, backTransmissionAlbedo);
			reflectionAlbedo = albedo * reflectionWeight;
		}
		else
		{
			reflectionAlbedo = albedo;
			frontTransmissionAlbedo = 0;
			backTransmissionAlbedo = 0;
		}
	}

	float3 GetLightSpecularInput(float3 L, float3 V, float3 N, float3 lightColor, float roughness, float3 F0, float2 disk = float2(0.0, 1.0))
	{
		const float3 specularLight = LightDisk::SpecularDirection(N, V, L, disk);
		float3 H = normalize(V + specularLight);
		float3 result;
#if defined(VANILLA_FRESNEL)
		if (SharedData::vanillaFresnelSettings.Enable && SharedData::vanillaFresnelSettings.EnableGGXOnGrass) {
			float NdotL = saturate(dot(N, specularLight));
			float NdotV = saturate(dot(N, V));
			float NdotH = saturate(dot(N, H));
			float VdotH = saturate(dot(V, H));

			float D = BRDF::D_GGX(roughness, NdotH) * LightDisk::GGXNormalization(roughness, disk);
			float G = BRDF::Vis_SmithJointApprox(roughness, NdotL, NdotV);
			float3 F = BRDF::F_Schlick(F0, VdotH);
			float3 specular = D * G * F;
			result = specular * lightColor * NdotL * Color::PBRLightingCompensation;
		} else
#endif
		{
			float shininess = (1.0 - roughness) * 100.f;
			// log2(0) times a zero shininess is NaN
			float HdotN = max(saturate(dot(H, N)), 1e-6);
			float lightColorMultiplier = exp2(shininess * log2(HdotN)) * LightDisk::PowerLobeNormalization(0.25 * shininess, disk);
			result = lightColor * lightColorMultiplier.xxx;
		}
		return result;
	}

	float GetCanopyVisibility(float canopyHeight)
	{
		if (!SharedData::grassLightingSettings.EnableNewLightingModel)
			return 1.0;
		return 1.0 - SharedData::grassLightingSettings.CanopyOcclusion * (1.0 - saturate(canopyHeight));
	}

	// Bend within the normal's tangent plane to avoid hemisphere flips and cancellation.
	float3 GetClumpBlendedNormal(float3 bladeNormal, float3 clumpNormal)
	{
		if (!SharedData::grassLightingSettings.EnableNewLightingModel)
			return bladeNormal;
		float3 bend = clumpNormal - bladeNormal * dot(bladeNormal, clumpNormal);
		return normalize(bladeNormal + bend * saturate(SharedData::grassLightingSettings.ClumpShading));
	}

	// Clump occlusion must not depend on which side of a blade faces the light.
	float GetClumpLightVisibility(float3 clumpNormal, float3 L)
	{
		if (!SharedData::grassLightingSettings.EnableNewLightingModel)
			return 1.0;
		return lerp(1.0, saturate(dot(clumpNormal, L) * 0.5 + 0.5), SharedData::grassLightingSettings.ClumpShading);
	}

#if defined(TRUE_PBR)
	static const float LegacyPBRDiffuseWrap = 0.5;
	static const float LegacyPBRSubsurfacePower = 12.234;

	void GetLegacyPBRDirectLighting(out DirectLightingOutput lightingOutput, DirectContext context, MaterialProperties material, bool doSpecular)
	{
		lightingOutput = (DirectLightingOutput)0;
		const float3 detailedLightColor = context.lightColor * context.detailedShadow;
		const float3 softLightColor = context.lightColor * context.softShadow;

		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 L = context.lightDir;

		float NdotL = dot(N, L);
		float VdotL = dot(V, L);

		float specularNdotL = 0;

		float3 F = 0;
		float3 Fr = 0;
		[branch] if (doSpecular)
		{
			const float3 specularLight = LightDisk::SpecularDirection(N, V, L, context.lightDisk);
			const float3 H = normalize(V + specularLight);
			specularNdotL = saturate(dot(N, specularLight));
			float satNdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
			float satNdotH = saturate(dot(N, H));
			float satVdotH = saturate(dot(V, H));
			Fr = PBR::SpecularMicrofacet(material.Roughness, material.F0, max(specularNdotL, EPSILON_DOT_CLAMP), satNdotV, satNdotH, satVdotH, F);
			Fr *= LightDisk::GGXNormalization(material.Roughness, context.lightDisk);
		}
		float3 kD = 1 - F;

		float wrappedNdotL = LightDisk::WrappedCosine(abs(NdotL), LegacyPBRDiffuseWrap, 1.0 / (1.0 + LegacyPBRDiffuseWrap), context.lightDisk);
		lightingOutput.diffuse += material.BaseColor * detailedLightColor * wrappedNdotL * BRDF::Diffuse_Lambert() * kD;
		lightingOutput.specular += Fr * detailedLightColor * specularNdotL;

		[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		{
			float forwardScatter = exp2(saturate(-VdotL) * LegacyPBRSubsurfacePower - LegacyPBRSubsurfacePower);
			if (context.lightDisk.x > 0.0) {
				const float3 cosine = saturate(LightDisk::CosineSamples(-VdotL, context.lightDisk));
				forwardScatter = dot(exp2((cosine - 1.0) * LegacyPBRSubsurfacePower), float3(0.25, 0.5, 0.25));
			}
			const float incidentCosine = max(LightDisk::DiffuseCosine(NdotL, context.lightDisk), EPSILON_DOT_CLAMP);
			float backScatter = saturate(incidentCosine * material.Thickness + (1.0 - material.Thickness)) * 0.5;
			float subsurface = lerp(backScatter, 1, forwardScatter) * (1.0 - material.Thickness);
			lightingOutput.transmission += material.SubsurfaceColor * subsurface * softLightColor * BRDF::Diffuse_Lambert() * kD;
		}
	}

	void GetLegacyPBRIndirectLighting(out IndirectLobeWeights lobeWeights, IndirectContext context, MaterialProperties material, bool doSpecular)
	{
		lobeWeights = (IndirectLobeWeights)0;

		lobeWeights.diffuse = material.BaseColor;

		[branch] if ((PBRFlags & PBR::Flags::Subsurface) != 0)
		{
			lobeWeights.diffuse += material.SubsurfaceColor * (1 - material.Thickness) / Math::PI;
		}

		[branch] if (doSpecular)
		{
			float NdotV = saturate(dot(context.worldNormal, context.viewDir));
			float2 specularBRDF = BRDF::EnvBRDF(material.Roughness, NdotV);
			lobeWeights.specular = material.F0 * specularBRDF.x + specularBRDF.y;
			lobeWeights.diffuse *= 1 - lobeWeights.specular;

			float alpha = material.Roughness * material.Roughness;
			lobeWeights.specular *= SpecularOcclusion(NdotV, alpha, material.AO);
		}

		lobeWeights.diffuse *= MultiBounceAO(material.BaseColor, material.AO);
	}
#endif

	float3 TransformNormal(float3 normal)
	{
		return normal * 2 + -1.0.xxx;
	}

	// http://www.thetenthplanet.de/archives/1180
	float3x3 CalculateTBN(float3 N, float3 p, float2 uv)
	{
		// get edge vectors of the pixel triangle
		float3 dp1 = ddx_coarse(p);
		float3 dp2 = ddy_coarse(p);
		float2 duv1 = ddx_coarse(uv);
		float2 duv2 = ddy_coarse(uv);

		// solve the linear system
		float3 dp2perp = cross(dp2, N);
		float3 dp1perp = cross(N, dp1);
		float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
		float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

		// construct a scale-invariant frame
		float maxLengthSq = max(dot(T, T), dot(B, B));
		float invmax = rsqrt(maxLengthSq == 0.0 ? 1.0 : maxLengthSq);
		return float3x3(T * invmax, B * invmax, N);
	}
}

#endif
