#ifndef LIGHTING_COMMON_HLSLI
#define LIGHTING_COMMON_HLSLI

#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"

#if defined(SKIN) && defined(CS_SKIN) && !defined(TRUE_PBR)
#	define CS_SKIN_SHADING
#endif

#if defined(HAIR) && defined(CS_HAIR) && !defined(TRUE_PBR)
#	define CS_HAIR_SHADING
#endif

struct DirectContext
{
	float3 worldNormal;
	float3 vertexNormal;
	float3 viewDir;
	float3 lightDir;
	float3 halfVector;
	float3 lightColor;
	float detailedShadow;
	float softShadow;
	float2 lightDisk;
#if defined(TRUE_PBR)
	float frontTransmissionVisibility;
	float backTransmissionVisibility;
	float3 coatWorldNormal;
	float3 coatViewDir;
	float3 coatLightDir;
	float3 coatHalfVector;
	float3 coatLightColor;
#elif defined(CS_HAIR_SHADING)
	float hairShadow;
#endif
};

struct IndirectContext
{
	float3 worldNormal;
	float3 vertexNormal;
	float3 viewDir;
};

struct DirectLightingOutput
{
	float3 diffuse;
	float3 specular;
	float3 transmission;
#if defined(TRUE_PBR)
	float3 coatDiffuse;
#endif
};

struct IndirectLobeWeights
{
	float3 diffuse;
	float3 specular;
#if defined(TRUE_PBR)
	float3 frontTransmission;
	float3 backTransmission;
#endif
};

#if defined(TRUE_PBR) || defined(PBR_MATO)
#	include "Common/PBRMath.hlsli"
#	if defined(GLINT)
#		include "Common/Glints/Glints2023.hlsli"
#	else
namespace Glints
{
	typedef float GlintCachedVars;
}
#	endif
#endif

struct MaterialProperties
{
	float3 BaseColor;
#ifdef SSPP_ACTOR_COATINGS
	float ActorCoatingCoverage;
#endif
#if defined(RAYTRACED_ILLUMINATION) && defined(LIGHTING) && defined(NATIVE_LLF) && defined(DEFERRED) && defined(VANILLA_FRESNEL) && !defined(TRUE_PBR) && !defined(PBR_MATO) && !defined(CS_SKIN_SHADING) && !defined(CS_HAIR_SHADING) && !defined(LOD)
#	define SHARED_VANILLA_GGX
#endif
#if defined(TRUE_PBR) || defined(PBR_MATO) || defined(CS_SKIN_SHADING) || defined(SHARED_VANILLA_GGX)
	float3 DirectSpecularEnergyCompensation;
#endif
#if !defined(TRUE_PBR)
	float Shininess;
	float Glossiness;
	float3 SpecularColor;
	float3 rimSoftLightColor;
	float3 backLightColor;
	float Roughness;
	float3 F0;
	// The PBR evaluators read AO, so every layout has it; Lighting.hlsl defaults it to 1.
	float AO;
#	if defined(CS_SKIN_SHADING)
	float RoughnessSecondary;
	float SecondarySpecIntensity;
	float Curvature;
	float Thickness;
	float3 SubsurfaceColor;
	float FuzzRoughness;
	float3 FuzzColor;
	float FuzzWeight;
#	endif
#else
	float Roughness;
	float Metallic;
	float AO;
	float3 F0;
	float3 SubsurfaceColor;
	float Thickness;
	float SubsurfaceBalance;
	float ThinSurfaceSpecularWeight;
	float3 CoatColor;
	float CoatStrength;
	float CoatRoughness;
	float3 CoatF0;
	float3 FuzzColor;
	float FuzzWeight;
	float FuzzRoughness;
#endif
#if defined(TRUE_PBR) || defined(PBR_MATO)
	float GlintScreenSpaceScale;
	float GlintLogMicrofacetDensity;
	float GlintMicrofacetRoughness;
	float GlintDensityRandomization;
	Glints::GlintCachedVars GlintCache;
	float Noise;
#endif
#if defined(TRUE_PBR)
	PBR::FuzzLayer Fuzz;
#endif
};

namespace Foliage
{
	namespace Constants
	{
		static const float Wrap = 0.5f;
		static const float ScatterRoughness = 0.6f;
		static const float Pi = 3.14159265f;
	}

	float GetDirectionalShadowScale(float detailedShadow, float directionalCoverage)
	{
		// The lit cascade fallback must not contribute to foliage transmission.
		return max(detailedShadow - (1.0 - directionalCoverage), 0.0) / max(detailedShadow, EPSILON_DIVISION);
	}
}

// Cheap view-dependent foliage transmission shared by PBR and vanilla foliage paths.
float GetFoliageTransmission(float NdotL, float VdotL, float2 disk = float2(0.0, 1.0))
{
	const float wrapDenominator = (1.0f + Foliage::Constants::Wrap) * (1.0f + Foliage::Constants::Wrap);
	float wrappedBacklight = LightDisk::WrappedCosine(-NdotL, Foliage::Constants::Wrap, 1.0f / wrapDenominator, disk);

	float forwardScatter = saturate(-VdotL);
	const float scatterAlpha2 = Foliage::Constants::ScatterRoughness * Foliage::Constants::ScatterRoughness;
	float scatterDenominator = forwardScatter * forwardScatter * (scatterAlpha2 - 1.0f) + 1.0f;
	float scatter = scatterAlpha2 / (Foliage::Constants::Pi * scatterDenominator * scatterDenominator);

	return wrappedBacklight * scatter;
}

#if defined(PBR_MATO)
struct ProjectedLayer
{
	MaterialProperties material;
	float3 normal;
	float weight;
	float3 diffuse;
	float3 specular;
#	if defined(WETNESS_EFFECTS)
	float3 wetNormal;
	float wetRoughness;
#	endif
};
#endif

float ShininessToRoughness(float shininess)
{
	return pow(abs(2.0 / (shininess + 2.0)), 0.25);
}
#endif
