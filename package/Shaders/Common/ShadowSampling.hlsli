#ifndef __SHADOW_SAMPLING_DEPENDENCY_HLSL__
#define __SHADOW_SAMPLING_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/DirectLighting.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif

#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif

#if defined(LOD_SHADOWS)
#	include "LODShadows/LODShadows.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#elif defined(SKYLIGHTING)
#	include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#endif

// Populated once per frame by Deferred::CopyShadowLightData from BSShadowDirectionalLight.
// Column-major float4x4 projections so HLSL `mul(proj, float4(pos, 1))` matches the
// XMMATRIX layout written by XMStoreFloat4x4 on the C++ side.
struct DirectionalShadowLightData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
	float DistantEndSplit;
	uint3 _pad0;
	column_major float4x4 DistantShadowProj;
};

StructuredBuffer<DirectionalShadowLightData> DirectionalShadowLights : register(t98);

#if defined(VOLUMETRIC_SHADOWS)
#	include "VolumetricShadows/VolumetricShadows.hlsli"
#endif

namespace ShadowSampling
{
	static const float MinDirectionalLightMultiplier = 1e-5;
	static const float3 LightingSampleNormal = float3(0, 0, 1);
	static const float3 ImageBasedLightingNormal = float3(0, 0, -1);

	bool HasDirectionalShadows()
	{
		return SharedData::HasDirectionalShadows;
	}

	float GetTerrainCloudShadow(float3 positionWS, float3 offset, uint eyeIndex, bool sampleDistantShadow = true)
	{
		if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
			return 1.0;

		float worldShadow = 1.0;
#if defined(TERRAIN_SHADOWS)
#	if defined(LOD_SHADOWS)
		[branch] if (!sampleDistantShadow || !LODShadows::ReplacesTerrainShadows())
#	endif
			worldShadow = TerrainShadows::GetTerrainShadow(positionWS + offset, LinearSampler);
#endif

#if defined(CLOUD_SHADOWS)
		worldShadow *= CloudShadows::GetCloudShadowMult(positionWS, LinearSampler);
#endif

		return worldShadow;
	}

	bool HasDistantShadows()
	{
#if defined(LOD_SHADOWS)
		return !SharedData::InInterior && !SharedData::HideSky && !SharedData::InMapMenu && LODShadows::ReplacesTerrainShadows();
#else
		return false;
#endif
	}

	float GetDistantShadow(float3 positionWS, uint eyeIndex, bool surface = true)
	{
		float shadow = 1.0;
#if defined(LOD_SHADOWS)
#	if defined(RAYTRACED_ILLUMINATION)
		[branch] if (DirectLighting::IsUnshadowed())
			return 1.0;
#	endif
		[branch] if (HasDistantShadows())
		{
			float coverage = 0.0;
			shadow = LODShadows::GetShadow(positionWS, LinearSampler, eyeIndex, surface, coverage);
		}
#endif
		return shadow;
	}

	float GetWorldShadow(float3 positionWS, float3 offset, uint eyeIndex, bool surface = false, bool sampleDistantShadow = true)
	{
		[branch] if (DirectLighting::IsUnshadowed())
			return 1.0;
		return GetTerrainCloudShadow(positionWS, offset, eyeIndex, sampleDistantShadow) * (sampleDistantShadow ? GetDistantShadow(positionWS + offset, eyeIndex, surface) : 1.0);
	}

	float Get3DFilteredShadow(float3 positionWS, float3 viewDirection, float2 screenPosition, uint eyeIndex, out float surfaceShadow, bool sampleDistantShadow = true)
	{
		[branch] if (DirectLighting::IsUnshadowed())
		{
			surfaceShadow = 1.0;
			return 1.0;
		}
#if defined(EFFECT)
		float viewRayLength = min(Permutation::EffectRadius * 0.2, 256);
		float3 startPosition = positionWS - viewDirection * viewRayLength;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#elif defined(UNDERWATER)
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS - viewDirection * viewRayLength;
#else
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#endif

#if defined(EFFECT)
		float totalRayLength = distance(endPosition, startPosition);
		const float stepSize = 32.0;  // Fixed step size in world units
		uint sampleCount = clamp(uint(totalRayLength / stepSize + 0.5), 1, 4);
#else
		// Water's ray is always 128 units, four 32-unit steps: a constant count unrolls the loop so its lookups overlap.
		const uint sampleCount = 4;
#endif
		float rcpSampleCount = rcp(sampleCount);

		float noise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(screenPosition, SharedData::BufferDim.xy), SharedData::FrameCount);

#if !defined(EFFECT)
		const bool worldShadows = !(SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu);
		// Cloud shadows are sky-scale and do not change along a ray this short: one lookup at its middle (GetWorldShadow).
		float cloudShadow = 1.0;
#	if defined(CLOUD_SHADOWS)
		if (worldShadows)
			cloudShadow = CloudShadows::GetCloudShadowMult((startPosition + endPosition) * 0.5, LinearSampler);
#	endif

#	if defined(TERRAIN_SHADOWS)
		// Water's 128-unit ray spans about one heightmap texel: one column lookup at its middle serves every step's height.
		TerrainShadows::ShadowColumn terrainColumn = TerrainShadows::GetShadowColumn((startPosition.xy + endPosition.xy) * 0.5 + SharedData::GetWorldEyePosition(eyeIndex).xy, LinearSampler);
		terrainColumn.lit = terrainColumn.lit || !worldShadows || (sampleDistantShadow && HasDistantShadows());
#	endif
#endif

		float worldShadow = 0.0;
		for (uint i = 0; i < sampleCount; i++) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 sampledPositionWS = lerp(endPosition, startPosition, t);
#if defined(EFFECT)
			float worldShadowSample = ShadowSampling::GetWorldShadow(sampledPositionWS, SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, false, sampleDistantShadow);
#else
			float worldShadowSample = 1.0;
#	if defined(TERRAIN_SHADOWS)
			worldShadowSample = TerrainShadows::GetColumnShadow(terrainColumn, sampledPositionWS.z + SharedData::GetWorldEyePosition(eyeIndex).z);
#	endif
			if (sampleDistantShadow)
				worldShadowSample *= GetDistantShadow(sampledPositionWS + SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, false);
#endif
			surfaceShadow = worldShadowSample;
			worldShadow += worldShadowSample;
		}
#if !defined(EFFECT)
		worldShadow *= cloudShadow;
		surfaceShadow *= cloudShadow;
#endif

		if (worldShadow == 0.0 && surfaceShadow == 0.0)
			return 0.0;

		worldShadow *= rcpSampleCount;

		[branch] if (HasDirectionalShadows() && DirectLighting::IsActive())
		{
			const float3 offset = FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
			surfaceShadow *= DirectLighting::SampleVolume(startPosition + offset).a;
			return worldShadow * DirectLighting::SunVisibility(startPosition + offset, endPosition + offset, noise);
		}

#if defined(VOLUMETRIC_SHADOWS)
		if (HasDirectionalShadows()) {
			float vsmSurfaceShadow;
			float shadow = VolumetricShadows::GetVSMShadow3D(startPosition, endPosition, noise, sampleCount, eyeIndex, vsmSurfaceShadow);
			surfaceShadow *= vsmSurfaceShadow;
			return worldShadow * shadow;
		}
#endif
		return worldShadow;
	}

	float GetLightingShadow(float3 worldPosition, uint eyeIndex, out float detailedShadow)
	{
		if (!HasDirectionalShadows()) {
			detailedShadow = 1.0;
			return 1.0;
		}

		[branch] if (DirectLighting::IsActive())
		{
			detailedShadow = DirectLighting::SampleVolume(worldPosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz).a;
			return detailedShadow;
		}

#if defined(VOLUMETRIC_SHADOWS)
		float shadow = VolumetricShadows::GetVSMShadow2D(worldPosition, worldPosition + SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, detailedShadow);
		return shadow;
#else
		detailedShadow = 1.0;
		return 1.0;
#endif
	}

	float3 GetRawAmbientLighting()
	{
		return max(0, SharedData::GetAmbient(LightingSampleNormal));
	}

	float3 GetAmbientLighting(float3 positionMS)
	{
		float3 ambientColor = Color::Ambient(GetRawAmbientLighting());

#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, ImageBasedLightingNormal, positionMS);
		}
#endif

		return ambientColor;
	}

#if defined(SKYLIGHTING) && !defined(INTERIOR)
	float3 GetAmbientLightingOccluded(float skylightingDiffuse, float3 positionMS)
	{
		float3 ambientColor = Color::Ambient(GetRawAmbientLighting());

#	if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			ambientColor = ImageBasedLighting::GetDiffuseIBLOccluded(ambientColor, ImageBasedLightingNormal, skylightingDiffuse, positionMS);
		}
#	endif

		return ambientColor;
	}
#endif

	float3 GetDirectionalLighting()
	{
		float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear && !SharedData::InInterior) ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
		return Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, MinDirectionalLightMultiplier), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult * (HasDirectionalShadows() ? 1.0 : DirectLighting::AuthoredFill());
	}

	float3 GetSceneLightingColor(float3 positionMS)
	{
		return GetAmbientLighting(positionMS) + GetDirectionalLighting();
	}

	void ExtractLightingWithAmbient(float3 inputColor, float3 ambientColorAmb, out float3 dirColor, out float3 ambientColor)
	{
		float3 dirLightColorDir = GetDirectionalLighting();

		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColorAmb);
		float dirLightLuma = Color::RGBToLuminance(dirLightColorDir);
		float totalLuma = ambientLuma + dirLightLuma;

		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColorAmb *= inputLuma / totalLuma;

		ambientColor = ambientColorAmb;
		dirColor = max(0.0, inputColor - ambientColor);
	}

#if defined(SKYLIGHTING) && !defined(INTERIOR)
	void ExtractLighting(float3 inputColor, float3 positionMS, out float3 dirColor, out float3 ambientColor, float skylightingDiffuse)
	{
		ExtractLightingWithAmbient(inputColor, GetAmbientLightingOccluded(skylightingDiffuse, positionMS), dirColor, ambientColor);
	}
#endif

	void ExtractLighting(float3 inputColor, float3 positionMS, out float3 dirColor, out float3 ambientColor)
	{
		ExtractLightingWithAmbient(inputColor, GetAmbientLighting(positionMS), dirColor, ambientColor);
	}
}

#endif  // __SHADOW_SAMPLING_DEPENDENCY_HLSL__
