#ifndef LIGHTING_EVAL_HLSLI
#define LIGHTING_EVAL_HLSLI
#include "Common/LightingCommon.hlsli"

#include "Common/BRDF.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"
#if defined(TRUE_PBR)
#	include "Common/PBR.hlsli"
#elif defined(GRASS_LIGHTING)
#	include "Common/PBRMath.hlsli"
#endif
#if defined(WETNESS_EFFECTS)
#	include "WetnessEffects/WetnessEffects.hlsli"
#endif

#if defined(TRUE_PBR)
DirectContext CreateDirectLightingContext(float3 worldNormal, float3 coatWorldNormal, float3 vertexNormal, float3 viewDir, float3 coatViewDir, float3 lightDir, float3 coatLightDir, float3 lightColor, float detailedShadow, float softShadow)
#else
DirectContext CreateDirectLightingContext(float3 worldNormal, float3 vertexNormal, float3 viewDir, float3 lightDir, float3 lightColor, float detailedShadow, float softShadow)
#endif
{
	DirectContext context = (DirectContext)0;
	context.worldNormal = normalize(worldNormal);
	context.vertexNormal = normalize(vertexNormal);
	context.viewDir = normalize(viewDir);
	context.lightDir = normalize(lightDir);
	context.halfVector = normalize(context.viewDir + context.lightDir);
	context.lightColor = lightColor;
	context.detailedShadow = detailedShadow;
	context.softShadow = softShadow;
#if defined(TRUE_PBR)
	context.backTransmissionVisibility = 1.0f;
	context.coatWorldNormal = normalize(coatWorldNormal);
	context.coatViewDir = normalize(coatViewDir);
	context.coatLightDir = normalize(coatLightDir);
	context.coatHalfVector = normalize(context.coatViewDir + context.coatLightDir);
	[branch] if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
	{
		context.coatLightColor = lightColor * softShadow;
	}
	else
	{
		context.coatLightColor = context.lightColor * detailedShadow;
	}
#endif
	return context;
}

IndirectContext CreateIndirectLightingContext(float3 worldNormal, float3 vertexNormal, float3 viewDir)
{
	IndirectContext context = (IndirectContext)0;
	context.worldNormal = normalize(worldNormal);
	context.vertexNormal = normalize(vertexNormal);
	context.viewDir = normalize(viewDir);
	return context;
}

float3 VanillaSpecular(DirectContext context, float shininess, bool specular, float2 uv, float2 uv_ddx, float2 uv_ddy)
{
	const float3 N = context.worldNormal;
	const float3 G = context.vertexNormal;
	float3 V = context.viewDir;
	float HdotN;
#if defined(ANISO_LIGHTING)
	const float3 AN = normalize(N * 0.5 + G);
	const float3 L = context.lightDir;
	const float3 H = context.halfVector;
	const float deviation = max(0.0, abs(dot(AN, L - H)) - sqrt(LightDisk::CosineVariance(dot(AN, L), context.lightDisk)));
	HdotN = 1 - min(1, deviation);
#else
	const float3 L = LightDisk::SpecularDirection(N, V, context.lightDir, context.lightDisk);
	const float3 H = context.lightDisk.x > 0.0 ? normalize(V + L) : context.halfVector;
	HdotN = saturate(dot(H, N));
#endif

#if defined(SPARKLE)
	float lightColorMultiplier = 0;
#else
	float lightColorMultiplier = HdotN;
#endif
	if (specular)
		lightColorMultiplier = (shininess > 0.0 ? pow(HdotN, shininess) : 1.0) * LightDisk::PowerLobeNormalization(0.25 * shininess, context.lightDisk);

#if defined(ANISO_LIGHTING)
	lightColorMultiplier *= 0.7 * LightDisk::DiffuseCosine(L.z, context.lightDisk);
#endif

#if defined(SPARKLE) && !defined(SNOW)
	float3 sparkleUvScale = exp2(float3(1.3, 1.6, 1.9) * log2(abs(SparkleParams.x)).xxx);

	float sparkleColor1 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.xx, uv_ddx * sparkleUvScale.x, uv_ddy * sparkleUvScale.x).z;
	float sparkleColor2 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.yy, uv_ddx * sparkleUvScale.y, uv_ddy * sparkleUvScale.y).z;
	float sparkleColor3 = TexProjDetail.SampleGrad(SampProjDetailSampler, uv * sparkleUvScale.zz, uv_ddx * sparkleUvScale.z, uv_ddy * sparkleUvScale.z).z;
	float sparkleColor = ProcessSparkleColor(sparkleColor1) + ProcessSparkleColor(sparkleColor2) + ProcessSparkleColor(sparkleColor3);
	float VdotN = dot(V, N);
	V += N * -(2 * VdotN);
	float sparkleMultiplier = (SparkleParams.w > 0 ? LightDisk::PhongCosine(-V, context.lightDir, SparkleParams.w, context.lightDisk) : 1.0) * (SparkleParams.z * sparkleColor);
	sparkleMultiplier = sparkleMultiplier >= 0.5 ? 1 : 0;
	lightColorMultiplier += sparkleMultiplier * HdotN;
#endif
	return lightColorMultiplier;
}

float3 MicrofacetSpecular(DirectContext context, float3 F0, float roughness)
{
	const float3 N = context.worldNormal;
	const float3 V = context.viewDir;
	const float3 L = LightDisk::SpecularDirection(N, V, context.lightDir, context.lightDisk);
	const float3 H = context.lightDisk.x > 0.0 ? normalize(V + L) : context.halfVector;

	float NdotL = clamp(dot(N, L), EPSILON_DOT_CLAMP, 1);
	float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
	float NdotH = saturate(dot(N, H));
	float VdotH = saturate(dot(V, H));

	float D = BRDF::D_GGX(roughness, NdotH) * LightDisk::GGXNormalization(roughness, context.lightDisk);
	float G = BRDF::Vis_SmithJointApprox(roughness, NdotV, NdotL);
	float3 F = BRDF::F_Schlick(F0, VdotH);

	return D * G * F * NdotL;
}

#if defined(LIGHTING) && !defined(TRUE_PBR)
float3 EvaluateSoftLighting(DirectContext context, MaterialProperties material, float NdotL)
{
	float3 lighting = 0.0;
	if (HasSoftLighting()) {
		float scatter = GetSoftLightMultiplier(NdotL);
		if (context.lightDisk.x > 0.0) {
			const float3 cosine = LightDisk::CosineSamples(NdotL, context.lightDisk);
			scatter = 0.25 * (GetSoftLightMultiplier(cosine.x) + 2.0 * GetSoftLightMultiplier(cosine.y) + GetSoftLightMultiplier(cosine.z));
		}
		lighting += scatter * material.rimSoftLightColor;
	}
	if (HasRimLighting()) {
		const float backlight = LightDisk::DiffuseCosine(-dot(context.viewDir, context.lightDir), context.lightDisk);
		lighting += GetRimLightMultiplier(context.viewDir, context.worldNormal, backlight) * material.rimSoftLightColor;
	}
	if (HasBackLighting())
		lighting += LightDisk::DiffuseCosine(-NdotL, context.lightDisk) * material.backLightColor;
	return lighting * context.lightColor * context.softShadow;
}
#endif

void EvaluateLighting(DirectContext context, MaterialProperties material, float3x3 tbnTr, float2 uv, float2 uv_ddx, float2 uv_ddy, out DirectLightingOutput lightingOutput)
{
	lightingOutput = (DirectLightingOutput)0;
#if defined(TRUE_PBR)
	PBR::GetDirectLightInput(lightingOutput, context, material, tbnTr, uv);
#elif defined(LIGHTING)
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		Hair::GetHairDirectLight(lightingOutput, context, material, tbnTr, uv);
		return;
	}
#	endif
#	if defined(CS_SKIN_SHADING)
	if (Skin::GetSkinData().skinParams.w > 0.0f) {
		Skin::SkinDirectLightInput(lightingOutput, context, material);
		// SSS fallback for forward skin rendering
#		if !defined(DEFERRED)
		const float NdotL = dot(context.worldNormal, context.lightDir);
		lightingOutput.diffuse += EvaluateSoftLighting(context, material, NdotL);
#		endif
		return;
	}
#	endif
	const float NdotL = dot(context.worldNormal, context.lightDir);
	float3 diffuseLightColor = context.lightColor * context.detailedShadow;
	lightingOutput.diffuse = LightDisk::DiffuseCosine(NdotL, context.lightDisk) * diffuseLightColor * Color::VanillaNormalization();
#	if defined(TREE_ANIM)
	[branch] if (SharedData::foliageLightingSettings.EnableFoliageScattering != 0)
	{
		lightingOutput.transmission += material.BaseColor * GetFoliageTransmission(NdotL, dot(context.viewDir, context.lightDir), context.lightDisk) * diffuseLightColor * Color::VanillaNormalization();
	}
#	endif
	[branch] if (HasLightingFlag(Permutation::LightingFlags::SoftLighting | Permutation::LightingFlags::RimLighting | Permutation::LightingFlags::BackLighting))
	{
		lightingOutput.diffuse += EvaluateSoftLighting(context, material, NdotL) * Color::VanillaNormalization();
	}

#	if defined(VANILLA_FRESNEL)
	if (SharedData::vanillaFresnelSettings.Enable && SharedData::vanillaFresnelSettings.EnableGGX) {
		lightingOutput.specular = diffuseLightColor * MicrofacetSpecular(context, material.F0, material.Roughness) * Color::PBRLightingCompensation * Color::PBRLightingScale;

		float2 specularBRDF = BRDF::EnvBRDF(material.Roughness, saturate(dot(context.worldNormal, context.viewDir)));
		lightingOutput.specular *= 1 + material.F0 * (1 / (specularBRDF.x + specularBRDF.y) - 1);
		return;
	}
#	endif

	lightingOutput.specular = VanillaSpecular(context, material.Shininess, HasSpecular(), uv, uv_ddx, uv_ddy) * material.SpecularColor * material.Glossiness * diffuseLightColor * Color::VanillaNormalization();
#endif
}

void GetIndirectLobeWeights(out IndirectLobeWeights lobeWeights, IndirectContext context, MaterialProperties material,
	float2 uv)
{
	lobeWeights = (IndirectLobeWeights)0;
#if defined(TRUE_PBR)
	PBR::GetIndirectLobeWeights(lobeWeights, context, material);
#else
#	if defined(CS_HAIR_SHADING)
	if (SharedData::hairSpecularSettings.Enabled) {
		Hair::GetHairIndirectLobeWeights(lobeWeights, context, material, uv);
		return;
	}
#	endif
#	if defined(CS_SKIN_SHADING)
	if (Skin::GetSkinData().skinParams.w > 0.0f) {
		Skin::SkinIndirectLobeWeights(lobeWeights, material, context);
		return;
	}
#	endif
	lobeWeights.diffuse = material.BaseColor;
#	if defined(DYNAMIC_CUBEMAPS)
	if (any(material.F0 > 0.0)) {
		const float3 N = context.worldNormal;
		const float3 V = context.viewDir;
		const float3 VN = context.vertexNormal;

		float NdotV = saturate(dot(N, V));

		float2 specularBRDF = BRDF::EnvBRDF(material.Roughness, NdotV);
		lobeWeights.specular = material.F0 * specularBRDF.x + specularBRDF.y;
	}
#	endif
#endif
}

#if defined(WETNESS_EFFECTS)
void EvaluateWetnessLighting(float3 wetnessNormal, DirectContext context, float roughness, inout DirectLightingOutput lightingOutput)
{
#	if defined(TRUE_PBR)
	const float3 viewDir = context.coatViewDir;
	const float3 lightDir = context.coatLightDir;
	const float3 lightColor = context.coatLightColor;
	const float specularScale = 1.0;
#	else
	const float3 viewDir = context.viewDir;
	const float3 lightDir = context.lightDir;
	const float3 lightColor = context.lightColor;
	const float specularScale = context.detailedShadow * Color::PBRLightingCompensation * Color::PBRLightingScale;
#	endif

	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::InitSurfaceWetnessState(wetnessNormal, roughness);

	float3 wetnessSpecular = 0;
	float3 wetnessThroughput = WetnessEffects::ApplySurfaceWetnessDirectLighting(wetnessState, viewDir, lightDir, lightColor, specularScale, lightingOutput.diffuse, lightingOutput.specular, wetnessSpecular, context.lightDisk);
#	if defined(TRUE_PBR)
	if (PBR::IsThinSurfaceMaterial(PBRFlags))
		lightingOutput.transmission *= wetnessThroughput;
#	endif
	lightingOutput.specular += wetnessSpecular;
}

float3 GetWetnessIndirectLobeWeights(inout IndirectLobeWeights lobeWeights, float3 wetnessNormal, float roughness, IndirectContext context)
{
	WetnessEffects::SurfaceWetnessState wetnessState = WetnessEffects::InitSurfaceWetnessState(wetnessNormal, roughness);
	float3 wetnessReflectance = WetnessEffects::ApplySurfaceWetnessIndirectLobeWeights(lobeWeights.diffuse, lobeWeights.specular, wetnessState, context.viewDir);
#	if defined(TRUE_PBR)
	if (PBR::IsThinSurfaceMaterial(PBRFlags)) {
		lobeWeights.frontTransmission *= 1.0 - wetnessReflectance;
		lobeWeights.backTransmission *= 1.0 - wetnessReflectance;
	}
#	endif
	return wetnessReflectance;
}
#endif

// Only PBR materials and grass have thin surfaces.
#if defined(TRUE_PBR) || defined(GRASS_LIGHTING)
// Bottle-style scalar approximation: express the total diffuse/transmission
// response as a gain on the reflection albedo used by the SSGI composite.
// Inputs are in the G-buffer albedo domain (including PBR scale where used).
float GetSSGITransmissionBoost(float3 reflectionAlbedo, float3 transmissionAlbedo)
{
	float3 reflection = max(0.0, reflectionAlbedo) / Color::PBRLightingScale;
	float3 transmission = max(0.0, transmissionAlbedo) / Color::PBRLightingScale;
	float reflectionY = Color::RGBToLuminance(Color::IrradianceToLinear(reflection));
	float totalY = Color::RGBToLuminance(Color::IrradianceToLinear(reflection + transmission));
	return clamp((totalY - reflectionY) / max(reflectionY, EPSILON_DIVISION), 0.0, 8.0);
}

// Foliage passes its own opacity to treat sky occluders as canopy. Other thin surfaces pass 1 for opaque occluders.
float3 GetThinSurfaceTransmissionLighting(float3 ambientColor, float3 transmissionWeight, float3 transmissionNormal,
	float3 worldPosition, float vertexAO, float skyOccluderOpacity, out float3 transmittedAmbientColor
#	if defined(IBL) && defined(LIGHTING)
	,
	SamplerState iblSampler, bool useStaticIBL
#	endif
#	if defined(SKYLIGHTING)
	,
	sh2 skylightingSH
#	endif
)
{
#	if defined(SKYLIGHTING)
	// The ordinary diffuse helper biases downward normals upward. Subsurface needs the requested hemisphere.
	float skylightingDiffuse = SharedData::InInterior ? 1.0f :
	                                                    saturate(Skylighting::EvaluateDiffuse(skylightingSH, transmissionNormal, Skylighting::GetFadeOutFactor(worldPosition)) /
																 max(vertexAO, EPSILON_DIVISION));
	skylightingDiffuse = PBR::GetFoliageShadowVisibility(skylightingDiffuse, skyOccluderOpacity);
#	endif
#	if defined(IBL)
	if (ImageBasedLighting::UseForDraw()) {
#		if defined(LIGHTING)
		if (useStaticIBL)
			ambientColor = ImageBasedLighting::GetStaticDiffuseIBL(transmissionNormal, iblSampler);
		else
#		endif
		{
#		if defined(SKYLIGHTING) && !defined(INTERIOR)
			ambientColor = ImageBasedLighting::GetDiffuseIBLOccluded(ambientColor, -transmissionNormal, skylightingDiffuse, worldPosition);
#		else
			ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, -transmissionNormal, worldPosition);
#		endif
		}
	}
#	endif
	transmittedAmbientColor = transmissionWeight * ambientColor;
	float3 diffuseColor = transmittedAmbientColor;
#	if defined(SKYLIGHTING)
#		if defined(IBL) && !defined(INTERIOR)
	if (!ImageBasedLighting::UseForDraw())
#		endif
		Skylighting::ApplySkylighting(diffuseColor, transmittedAmbientColor, transmissionWeight, skylightingDiffuse);
#	endif
	return diffuseColor;
}
#endif

#endif
