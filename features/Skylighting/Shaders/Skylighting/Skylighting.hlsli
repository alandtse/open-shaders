#ifndef __SKYLIGHTING_DEPENDENCY_HLSL__
#define __SKYLIGHTING_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

namespace Skylighting
{
#if defined(SKYLIGHTING_PROBE_REGISTER)
	Texture3D<sh2> SkylightingProbeArray : register(SKYLIGHTING_PROBE_REGISTER);
#elif defined(PSHADER)
	Texture3D<sh2> SkylightingProbeArray : register(t50);
#endif

#if defined(SKYLIGHTING_COVERAGE_REGISTER)
	Texture3D<uint> SkylightingProbeCoverage : register(SKYLIGHTING_COVERAGE_REGISTER);
	Texture2D<float> SkylightingZenithDepth : register(SKYLIGHTING_ZENITH_REGISTER);
#	define SKYLIGHTING_COVERAGE
#elif defined(PSHADER)
	Texture3D<uint> SkylightingProbeCoverage : register(t51);
	Texture2D<float> SkylightingZenithDepth : register(t52);
#	define SKYLIGHTING_COVERAGE
#endif

#if defined(SKYLIGHTING_SHADOW_VIS)
	Texture3D<float> ShadowVisibilityProbeArray : register(t53);
#endif

// FeatureData only holds skylighting data during the world pass, so earlier passes bind their own copy.
#if defined(SKYLIGHTING_SETTINGS_REGISTER)
	cbuffer SkylightingSettingsCB : register(SKYLIGHTING_SETTINGS_REGISTER)
	{
		SharedData::SkylightingSettings Settings;
	}
#	define SKYLIGHTING_SETTINGS Skylighting::Settings
#else
#	define SKYLIGHTING_SETTINGS SharedData::skylightingSettings
#endif

	const static sh2 UNIT_SH = float4(sqrt(4.0 * Math::PI), 0, 0, 0);

	uint3 GetArrayDims()
	{
		return max(SKYLIGHTING_SETTINGS.ArrayDims.xyz, uint3(1, 1, 1));
	}

	uint3 WrapProbeIndexOnce(uint3 index, uint3 arrayDims)
	{
		return index >= arrayDims ? index - arrayDims : index;
	}

	uint4 WrapProbeIndexOnce(uint4 index, uint4 arrayDims)
	{
		return index >= arrayDims ? index - arrayDims : index;
	}

	float3 GetArraySize()
	{
		return max(SKYLIGHTING_SETTINGS.ProbeArrayWorldSize, 10000.0) * float3(1, 1, 0.5);
	}
	const static float FADE_MARGIN = 0.05;
	/** @brief Floor on the tangent weight, so a sample with every probe behind its surface falls back to plain trilinear. */
	const static float MIN_TANGENT_WEIGHT = 1e-3;

	/** @brief Zenith coverage: open sky above, an occluder above, or outside the zenith capture. COVERAGE_UNKNOWN matches Skylighting::COVERAGE_UNKNOWN in C++. */
	const static uint COVERAGE_OPEN = 0;
	const static uint COVERAGE_COVERED = 1;
	const static uint COVERAGE_UNKNOWN = 2;

	/** @brief Projects positionMS into the top-down zenith capture; z is depth, larger is lower. */
	float3 ZenithProject(float3 positionMS)
	{
		return mul(SKYLIGHTING_SETTINGS.ZenithViewProj, float4(positionMS + SKYLIGHTING_SETTINGS.ZenithOffset, 1)).xyz;
	}

	/** @brief Returns the depth gap to the topmost occluder, positive below it. */
	bool SampleZenith(Texture2D<float> zenithDepth, float3 positionMS, out float gap, out uint2 dims)
	{
		float3 positionOS = ZenithProject(positionMS);
		float2 uv = float2(positionOS.x, -positionOS.y) * 0.5 + 0.5;
		gap = 0;
		dims = 0;
		if (!SKYLIGHTING_SETTINGS.ZenithValid || any(uv <= 0) || any(uv >= 1) || positionOS.z <= 0 || positionOS.z >= 1)
			return false;

		zenithDepth.GetDimensions(dims.x, dims.y);
		gap = positionOS.z - zenithDepth.Load(int3(uv * dims, 0));
		return true;
	}

	/** @brief Whether an occluder lies above positionMS in the top-down zenith capture. */
	uint GetZenithCoverage(Texture2D<float> zenithDepth, float3 positionMS)
	{
		float gap;
		uint2 dims;
		if (!SampleZenith(zenithDepth, positionMS, gap, dims))
			return COVERAGE_UNKNOWN;
		return gap > 0 ? COVERAGE_COVERED : COVERAGE_OPEN;
	}

#if defined(SKYLIGHTING_COVERAGE)
	bool RoofBelowUpperProbes(float3 positionMS, float3 normalWS, float upperProbeHeight)
	{
		float gap;
		uint2 dims;
		if (!SampleZenith(SkylightingZenithDepth, positionMS, gap, dims))
			return false;

		const float4x4 zenith = SKYLIGHTING_SETTINGS.ZenithViewProj;
		const float depthScale = abs(zenith[2][2]);
		if (gap <= 0 || gap >= upperProbeHeight * depthScale)
			return false;

		// The texel center can hit the same slope above the receiver.
		const float2 halfTexel = rcp(float2(dims) * float2(length(zenith[0].xy), length(zenith[1].xy)));
		const float slope = length(normalWS.xy) / max(abs(normalWS.z), EPSILON_DIVISION);
		const float cellHeight = GetArraySize().z / GetArrayDims().z;
		// A full cell would put every contributing probe below the roof.
		const float bias = min(length(halfTexel) * slope, 0.5 * cellHeight);
		return gap > bias * depthScale;
	}
#endif

	float GetFadeOutFactor(float3 positionMS)
	{
		const float3 ARRAY_SIZE = GetArraySize();
		float3 uvw = saturate((positionMS - SKYLIGHTING_SETTINGS.PosOffset.xyz) / ARRAY_SIZE + .5);
		float3 dists = min(uvw, 1 - uvw);
		float edgeDist = min(dists.x, min(dists.y, dists.z));
		return saturate(edgeDist / FADE_MARGIN);
	}

	/** @brief Fade-out over the probe volume's horizontal edges only, for samples whose height is clamped by ClampToArrayHeight. */
	float GetHorizontalFadeOutFactor(float3 positionMS)
	{
		return GetFadeOutFactor(float3(positionMS.xy, SKYLIGHTING_SETTINGS.PosOffset.z));
	}

	/** @brief Clamps the height inside the fade margin, so geometry above or below the probe volume reuses converged layers instead of reading as unoccluded. */
	float3 ClampToArrayHeight(float3 positionMS)
	{
		const float halfHeight = GetArraySize().z * (0.5 - FADE_MARGIN);
		const float centreZ = SKYLIGHTING_SETTINGS.PosOffset.z;
		positionMS.z = clamp(positionMS.z, centreZ - halfHeight, centreZ + halfHeight);
		return positionMS;
	}

	float MixDiffuse(float visibility)
	{
		return lerp(SKYLIGHTING_SETTINGS.MinDiffuseVisibility, 1.0, visibility);
	}

	float MixSpecular(float visibility)
	{
		return lerp(SKYLIGHTING_SETTINGS.MinSpecularVisibility, 1.0, visibility);
	}

	float CosineLobeVisibility(sh2 skylightingSH, float3 normal, float fadeOutFactor)
	{
		float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, SphericalHarmonics::EvaluateCosineLobe(normal)) / Math::PI;
		return lerp(1.0, saturate(visibility), fadeOutFactor);
	}

	float EvaluateDiffuse(sh2 skylightingSH, float3 normal, float fadeOutFactor = 1.0)
	{
		return MixDiffuse(CosineLobeVisibility(skylightingSH, normal, fadeOutFactor));
	}

	float EvaluateVisibility(sh2 skylightingSH, float fadeOutFactor = 1.0)
	{
		return MixSpecular(CosineLobeVisibility(skylightingSH, float3(0, 0, 1), fadeOutFactor));
	}

	float EvaluateSpecular(sh2 skylightingSH, sh2 specularLobe, float fadeOutFactor = 1.0)
	{
		float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, specularLobe);
		visibility = lerp(1.0, saturate(visibility), fadeOutFactor);
		return MixSpecular(visibility);
	}

#if defined(PSHADER)
	float3 ApplyAmbientOcclusion(float3 ambientColor, float3 albedo, float visibility)
	{
		return Color::IrradianceToGamma(Color::IrradianceToLinear(ambientColor) * MultiBounceAO(albedo, visibility));
	}

	void ApplySkylighting(inout float3 diffuseColor, inout float3 directionalAmbientColor, float3 albedo, float skylightingDiffuse)
	{
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		directionalAmbientColor *= maxScale;

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);

		directionalAmbientColor = ApplyAmbientOcclusion(directionalAmbientColor, albedo, skylightingDiffuse);

		diffuseColor += directionalAmbientColor;
	}
#endif

#if defined(PSHADER) || defined(SKYLIGHTING_PROBE_REGISTER)
#	if defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
	/** @brief Volume coordinates of a grid position, clamped to cell centres so wrapped filtering never crosses the grid edge. */
	float3 GetWrappedProbeUVW(float3 uvw, uint3 arrayOrigin)
	{
		const float3 arrayDims = GetArrayDims();
		return (clamp(uvw * arrayDims, 0.5, arrayDims - 0.5) + arrayOrigin) / arrayDims;
	}
#	endif

#	if defined(SKYLIGHTING_SHADOW_VIS)
	/** @brief Fade-out over every edge of the probe volume at grid coordinates uvw. */
	float GetGridFadeOutFactor(float3 uvw)
	{
		float3 dists = min(uvw, 1 - uvw);
		float edgeDist = min(dists.x, min(dists.y, dists.z));
		return saturate(edgeDist / FADE_MARGIN);
	}
#	endif

	/** @param shadowHeight The height the sun's visibility is read at, which may be another than the sky's. */
	sh2 SampleWithOrigin(float3 positionMS, float3 normalWS, float3 positionOffset, uint3 arrayOrigin
#	if defined(SKYLIGHTING_SHADOW_VIS)
		,
		out float shadowVisibility,
		float shadowHeight,
		bool sampleShadowVisibility = true
#	endif
	)
	{
		sh2 scaledUnitSH = UNIT_SH / 1e-10;

#	if defined(SKYLIGHTING_SHADOW_VIS)
		shadowVisibility = 1.0;
#	else
		const float shadowHeight = positionMS.z;
#	endif

		if (SharedData::InInterior || SKYLIGHTING_SETTINGS.Enabled == 0 || SKYLIGHTING_SETTINGS.ProbeDataReady == 0)
			return scaledUnitSH;

		const uint3 ARRAY_DIM = GetArrayDims();
		const float3 ARRAY_SIZE = GetArraySize();
		const float3 CELL_SIZE = ARRAY_SIZE / ARRAY_DIM;
		const float3 normalBias = normalWS * CELL_SIZE * 0.5;
		positionMS += normalBias;

		// w: the height of the sun's visibility.
		const float4 uvw = float4(positionMS - positionOffset, shadowHeight + normalBias.z - positionOffset.z) / ARRAY_SIZE.xyzz + .5;

		if (any(uvw.xyw < 0.0) || any(uvw.xyw > 1.0))
			return scaledUnitSH;

		const float4 cellVxCoord = uvw * ARRAY_DIM.xyzz;
		const int4 cell000 = floor(cellVxCoord - 0.5);
		const float4 trilinearPos = cellVxCoord - 0.5 - cell000;
		const uint4 lowerProbe = WrapProbeIndexOnce(uint4(max(cell000, 0)) + arrayOrigin.xyzz, ARRAY_DIM.xyzz);
		const uint4 upperProbe = WrapProbeIndexOnce(uint4(max(cell000 + 1, 0)) + arrayOrigin.xyzz, ARRAY_DIM.xyzz);

		// Of the two probes along each axis, which every probe takes its own from: outside of the grid one has no weight.
		const float4 upperOffset = 1.0 - trilinearPos;
		const float4 lowerWeight = cell000 >= 0 ? upperOffset : 0.0;
		const float4 upperWeight = cell000 + 1 < int4(ARRAY_DIM.xyzz) ? 1.0 - upperOffset : 0.0;

#	if defined(SKYLIGHTING_COVERAGE)
		const bool roofAbove = RoofBelowUpperProbes(positionMS, normalWS, upperOffset.z * CELL_SIZE.z);
#	endif

		sh2 shSum = 0;
		float shWsum = 0;
#	if defined(SKYLIGHTING_SHADOW_VIS) && !defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
		float shadowSum = 0;
		float shadowWsum = 0;
		const bool hasShadowData = sampleShadowVisibility && SKYLIGHTING_SETTINGS.ShadowDataAvailable != 0;
#	endif

		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++)
		{
			int4 cellOffset = int4(i, j, k, k);

			// The probe's place seen from here is probeOffset * CELL_SIZE, and CELL_SIZE is the same on every axis.
			float3 probeOffset = cellOffset.xyz == 0 ? -trilinearPos.xyz : upperOffset.xyz;
			float4 trilinearWeights = cellOffset == 0 ? lowerWeight : upperWeight;
			float columnW = trilinearWeights.x * trilinearWeights.y;

			uint4 cellTexID = cellOffset == 0 ? lowerProbe : upperProbe;

			// https://handmade.network/p/75/monter/blog/p/7288-engine_work__global_illumination_with_irradiance_probes
			// Hard tangent check: a wrapped weight lets probes across thin occluders (roofs) leak the probe grid in.
			float tangentWeight = saturate(dot(probeOffset, normalWS) * rsqrt(max(dot(probeOffset, probeOffset), EPSILON_WEIGHT_SUM))) + MIN_TANGENT_WEIGHT;
#	if defined(SKYLIGHTING_COVERAGE)
			// Only the upper layer can see sky through the receiver's roof.
			[branch] if (k == 1 && roofAbove)
			{
				if (SkylightingProbeCoverage[cellTexID.xyz] == COVERAGE_OPEN)
					tangentWeight = MIN_TANGENT_WEIGHT;
			}
#	endif
			float shW = columnW * trilinearWeights.z * tangentWeight;
			shSum = mad(SkylightingProbeArray[cellTexID.xyz], shW, shSum);
			shWsum += shW;

#	if defined(SKYLIGHTING_SHADOW_VIS) && !defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
			[branch] if (hasShadowData)
			{
				float shadowW = columnW * trilinearWeights.w;
				shadowSum = mad(ShadowVisibilityProbeArray[cellTexID.xyw], shadowW, shadowSum);
				shadowWsum += shadowW;
			}
#	endif
		}

#	if defined(SKYLIGHTING_SHADOW_VIS)
		const float fadeOut = GetGridFadeOutFactor(uvw.xyw);
#		if defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
		[branch] if (sampleShadowVisibility && SKYLIGHTING_SETTINGS.ShadowDataAvailable != 0)
			shadowVisibility = lerp(1.0, ShadowVisibilityProbeArray.SampleLevel(SKYLIGHTING_LINEAR_WRAP_SAMPLER, GetWrappedProbeUVW(uvw.xyw, arrayOrigin), 0), fadeOut);
#		else
		if (SKYLIGHTING_SETTINGS.ShadowDataAvailable != 0)
			shadowVisibility = lerp(1.0, shadowSum / max(shadowWsum, EPSILON_WEIGHT_SUM), fadeOut);
#		endif
#	endif

		return uvw.z == saturate(uvw.z) ? SphericalHarmonics::Scale(shSum, rcp(shWsum + EPSILON_WEIGHT_SUM)) : scaledUnitSH;
	}

	sh2 Sample(float3 positionMS, float3 normalWS
#	if defined(SKYLIGHTING_SHADOW_VIS)
		,
		out float shadowVisibility, float shadowHeight, bool sampleShadowVisibility = true
#	endif
	)
	{
		return SampleWithOrigin(positionMS, normalWS, SKYLIGHTING_SETTINGS.PosOffset.xyz, SKYLIGHTING_SETTINGS.ArrayOrigin.xyz
#	if defined(SKYLIGHTING_SHADOW_VIS)
			,
			shadowVisibility, shadowHeight, sampleShadowVisibility
#	endif
		);
	}

	float GetSkylightingDiffuse(sh2 skylightingSH, float fadeOutFactor, float3 evalNormal, float vertexAO = 1.0)
	{
		if (SharedData::InInterior || SKYLIGHTING_SETTINGS.Enabled == 0)
			return 1.0;

		float3 candidateNormal = float3(evalNormal.xy, max(0.0, evalNormal.z));
		float3 biasedNormal = dot(candidateNormal, candidateNormal) > 1e-6 ? normalize(candidateNormal) : float3(0, 0, 1);
		float skylightingDiffuse = EvaluateDiffuse(skylightingSH, biasedNormal, fadeOutFactor);

		return saturate(skylightingDiffuse / max(vertexAO, EPSILON_DIVISION));
	}

	sh2 SampleNoBias(float3 positionMS)
	{
		const uint3 ARRAY_DIM = GetArrayDims();
		const float3 ARRAY_SIZE = GetArraySize();
		sh2 scaledUnitSH = UNIT_SH / 1e-10;

		if (SharedData::InInterior || SKYLIGHTING_SETTINGS.Enabled == 0 || SKYLIGHTING_SETTINGS.ProbeDataReady == 0)
			return scaledUnitSH;

		float3 positionMSAdjusted = positionMS - SKYLIGHTING_SETTINGS.PosOffset.xyz;
		float3 uvw = positionMSAdjusted / ARRAY_SIZE + .5;

		if (any(uvw < 0) || any(uvw > 1))
			return scaledUnitSH;

#	if defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
		return SkylightingProbeArray.SampleLevel(SKYLIGHTING_LINEAR_WRAP_SAMPLER, GetWrappedProbeUVW(uvw, SKYLIGHTING_SETTINGS.ArrayOrigin.xyz), 0);
#	else
		float3 cellVxCoord = uvw * ARRAY_DIM;
		int3 cell000 = floor(cellVxCoord - 0.5);
		float3 trilinearPos = cellVxCoord - 0.5 - cell000;
		const uint3 arrayOrigin = SKYLIGHTING_SETTINGS.ArrayOrigin.xyz;
		const uint3 lowerProbe = WrapProbeIndexOnce(uint3(max(cell000, 0)) + arrayOrigin, ARRAY_DIM);
		const uint3 upperProbe = WrapProbeIndexOnce(uint3(max(cell000 + 1, 0)) + arrayOrigin, ARRAY_DIM);

		const float3 lowerWeight = cell000 >= 0 ? 1 - abs(trilinearPos) : 0;
		const float3 upperWeight = cell000 + 1 < int3(ARRAY_DIM) ? 1 - abs(1 - trilinearPos) : 0;

		sh2 sum = 0;
		float wsum = 0;
		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++)
		{
			int3 offset = int3(i, j, k);
			float3 trilinearWeights = offset == 0 ? lowerWeight : upperWeight;
			float w = trilinearWeights.x * trilinearWeights.y * trilinearWeights.z;

			uint3 cellTexID = offset == 0 ? lowerProbe : upperProbe;
			sum += SkylightingProbeArray[cellTexID] * w;
			wsum += w;
		}

		return SphericalHarmonics::Scale(sum, rcp(wsum + EPSILON_WEIGHT_SUM));
#	endif
	}

#	if defined(SKYLIGHTING_SHADOW_VIS)
	/** @brief SampleNoBias with the sun visibility, for distant receivers that do not need Sample's leak checks. */
	sh2 SampleFast(float3 positionMS, out float shadowVisibility, bool sampleShadowVisibility = true)
	{
#		if defined(SKYLIGHTING_LINEAR_WRAP_SAMPLER)
		const sh2 scaledUnitSH = UNIT_SH / 1e-10;
		shadowVisibility = 1.0;
		if (SharedData::InInterior || SKYLIGHTING_SETTINGS.Enabled == 0 || SKYLIGHTING_SETTINGS.ProbeDataReady == 0)
			return scaledUnitSH;

		const float3 uvw = (positionMS - SKYLIGHTING_SETTINGS.PosOffset.xyz) / GetArraySize() + .5;
		if (any(uvw < 0) || any(uvw > 1))
			return scaledUnitSH;

		const float3 wrappedUVW = GetWrappedProbeUVW(uvw, SKYLIGHTING_SETTINGS.ArrayOrigin.xyz);
		[branch] if (sampleShadowVisibility && SKYLIGHTING_SETTINGS.ShadowDataAvailable != 0)
			shadowVisibility = lerp(1.0, ShadowVisibilityProbeArray.SampleLevel(SKYLIGHTING_LINEAR_WRAP_SAMPLER, wrappedUVW, 0), GetGridFadeOutFactor(uvw));
		return SkylightingProbeArray.SampleLevel(SKYLIGHTING_LINEAR_WRAP_SAMPLER, wrappedUVW, 0);
#		else
		return Sample(positionMS, float3(0, 0, 1), shadowVisibility, positionMS.z, sampleShadowVisibility);
#		endif
	}
#	endif

	/** @brief Returns skylightingSH, re-sampled at the clamped height when positionMS lies above or below the probe volume. */
	sh2 SampleSpecular(sh2 skylightingSH, float3 positionMS)
	{
		const float3 clampedMS = ClampToArrayHeight(positionMS);
		sh2 specularSH = skylightingSH;
		[branch] if (clampedMS.z != positionMS.z)
			specularSH = SampleNoBias(clampedMS);
		return specularSH;
	}
#endif
}

#endif
