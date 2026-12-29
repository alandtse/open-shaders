#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/VR.hlsli"

#if defined(COMPUTESHADER)
SamplerState ShadowmapSampler : register(s0);
SamplerState ShadowmapVLSampler : register(s1);
SamplerState InverseRepartitionSampler : register(s2);
SamplerState NoiseSampler : register(s3);

Texture2DArray<float> ShadowmapTex : register(t0);
Texture2DArray<float> ShadowmapVLTex : register(t1);
Texture1D<float> InverseRepartitionTex : register(t2);
Texture3D<float> NoiseTex : register(t3);

RWTexture3D<float> DensityRW : register(u0);

#	define LinearSampler ShadowmapSampler
#	define DIRECT_LIGHTING_CONSUMER

#	include "Common/Framebuffer.hlsli"
#	include "Common/SharedData.hlsli"

#	include "Common/ShadowSampling.hlsli"
#	include "Common/WindowShadow.hlsli"

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler ShadowmapSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

cbuffer PerTechnique : register(b0)
{
#	ifndef VR
	row_major float4x4 CameraViewProj[1] : packoffset(c0);
	row_major float4x4 CameraViewProjInverse[1] : packoffset(c4);
	float4x3 ShadowMapProj[1][3] : packoffset(c8);
	float3 EndSplitDistances : packoffset(c17.x);
	float ShadowMapCount : packoffset(c17.w);
	float EnableShadowCasting : packoffset(c18);
	float3 DirLightDirection : packoffset(c19);
	float3 TextureDimensions : packoffset(c20);
	float3 WindInput[1] : packoffset(c21);
	float InverseDensityScale : packoffset(c21.w);
	float3 PosAdjust[1] : packoffset(c22);
	float IterationIndex : packoffset(c22.w);
	float PhaseContribution : packoffset(c23.x);
	float PhaseScattering : packoffset(c23.y);
	float DensityContribution : packoffset(c23.z);
#	else
	row_major float4x4 CameraViewProj[2] : packoffset(c0);
	row_major float4x4 CameraViewProjInverse[2] : packoffset(c8);
	float4x3 ShadowMapProj[2][3] : packoffset(c16);
	float3 EndSplitDistances : packoffset(c34.x);
	float ShadowMapCount : packoffset(c34.w);
	float EnableShadowCasting : packoffset(c35.x);
	float3 DirLightDirection : packoffset(c36);
	float3 TextureDimensions : packoffset(c37);
	float3 WindInput[2] : packoffset(c38);
	float InverseDensityScale : packoffset(c39.w);
	float3 PosAdjust[2] : packoffset(c40);
	float IterationIndex : packoffset(c41.w);
	float PhaseContribution : packoffset(c42.x);
	float PhaseScattering : packoffset(c42.y);
	float DensityContribution : packoffset(c42.z);
#	endif
}

// Mirrors the constant depth biases in ShadowmapCascadeRasterizerFix::cascadeDescriptors, in 16-bit shadow map steps
static const float3 CascadeRasterDepthBias = float3(160, 100, 100) / 65535.0;
// Halvings used to place a light edge inside the interval it falls in
static const uint EdgeSearchSteps = 3;
// Distance over which VL fades in, so light shafts don't clip with the camera
static const float NearFadeDistance = 256.0;

/** @brief Shadow test intervals in a depth slice: slices close to the camera are up to 125 units thick and can hide whole shafts. */
uint GetIntervalCount(uint slice)
{
	return slice < 8 ? 8 : slice < 32 ? 2 :
	                                    1;
}

/** @brief Standard (not reversed) device depth at a normalized depth coordinate of the density volume. */
float GetVolumeDepth(float depthUv)
{
	return InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv, 0);
}

/** @brief Camera-relative world position of a point in one eye's view at the given standard device depth. */
float3 GetPositionWS(float2 uv, float depth, uint eyeIndex)
{
	float4 positionWS = mul(CameraViewProjInverse[eyeIndex], float4(2 * uv.x - 1, 1 - 2 * uv.y, FrameBuffer::ToNativeDepth(depth), 1));
	return positionWS.xyz * rcp(positionWS.w);
}

/** @brief Vector from a camera-relative world position to the eye that sees it. */
float3 GetVectorToEye(float3 positionWS, uint eyeIndex)
{
#	if defined(VR)
	return FrameBuffer::ViewToWorld(float3(0.0, 0.0, 0.0), true, eyeIndex) - positionWS;
#	else
	return -positionWS;
#	endif
}

/** @brief Whether the sun reaches a camera-relative world position, from the shadow cascades and window panes. */
bool IsSunlit(float3 positionWS, float shadowMapDepth, bool hasWindows, uint eyeIndex)
{
	bool noShadow = !SharedData::InInterior;
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascadeIndex = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                                0;
		float shadowMapThreshold = cascadeIndex == 0 ? 0.01f : 0.0f;
		// Interior walls are thin, so undo the raster bias to keep sunlit air from showing through them
		if (SharedData::InInterior)
			shadowMapThreshold = -CascadeRasterDepthBias[cascadeIndex];
		float4x3 lightProjectionMatrix = ShadowMapProj[eyeIndex][cascadeIndex];

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS, 1)).xyz;
		float shadowMapValue = ShadowmapTex.SampleLevel(ShadowmapSampler, float3(positionLS.xy, cascadeIndex), 0);
		noShadow = shadowMapValue >= positionLS.z - shadowMapThreshold;

		[branch] if (noShadow && EnableShadowCasting < 0.5)
		{
			float shadowMapVLValue = ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0);
			noShadow = noShadow & shadowMapVLValue >= positionLS.z - shadowMapThreshold;
		}

		// Interior Sun clips casters sunward of a window pane, so only air past the pane may be lit
		[branch] if (noShadow && hasWindows)
			noShadow = noShadow & WindowShadow::ActiveVisibility(cascadeIndex, positionLS, false) > 0;
	}

	return noShadow;
}

/** @brief Light scattered towards the camera by a depth slice, given the fraction of it the sun reaches. */
float GetScattering(float3 positionWS, float shadowContribution, uint eyeIndex)
{
	float3 noiseUv = 0.0125 * (InverseDensityScale * (positionWS + WindInput[eyeIndex]));
	float noise = NoiseTex.SampleLevel(NoiseSampler, noiseUv, 0);
	float densityFactor = noise * (1 - 0.75 * smoothstep(0, 1, saturate(2 * positionWS.z / 300)));
	float densityContribution = lerp(1, densityFactor, DensityContribution);

	float LdotN = dot(normalize(GetVectorToEye(positionWS, eyeIndex)), DirLightDirection);
	float phaseFactor = (1 - PhaseScattering * PhaseScattering) * rcp(4 * Math::PI * (1 - LdotN * PhaseScattering));
	float phaseContribution = lerp(1, phaseFactor, PhaseContribution);

#	if defined(TERRAIN_SHADOWS) || defined(CLOUD_SHADOWS) || defined(LOD_SHADOWS)
	shadowContribution *= sqrt(ShadowSampling::GetWorldShadow(positionWS, PosAdjust[eyeIndex], eyeIndex));
#	endif

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		shadowContribution *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS, PosAdjust[eyeIndex]);
#	endif

#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		shadowContribution *= PhysSky::GetDirlightTransmittance(positionWS + PosAdjust[eyeIndex], ShadowmapSampler, true).x;
#	endif

	return shadowContribution * densityContribution * phaseContribution;
}

// Smaller groups avoid this register pressure warning but measure slower
#	pragma warning(disable: 4714)

// Walks one volume column per thread and stores the light accumulated up to each slice, so no raymarch pass is needed.
// The game's IterationIndex offsets are left out: they shift the whole volume every frame, which makes light shafts wobble.
[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float2 volumeUV = (dispatchID.xy + 0.5) * rcp(TextureDimensions.xy);
	const uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(volumeUV);
	const float2 uv = Stereo::ConvertFromStereoUV(volumeUV, eyeIndex);
	const uint sliceCount = (uint)TextureDimensions.z;
	const float sliceSize = rcp(TextureDimensions.z);
	const bool hasWindows = SharedData::InInterior && SharedData::HasDirectionalShadows && WindowShadow::AnyActive();
	const bool traced = ShadowSampling::HasDirectionalShadows() && DirectLighting::IsActive();

	float accumulated = 0;
	float start = -1.5 * sliceSize;
	bool startLit = false;
	[loop] for (uint slice = 0; slice < sliceCount; slice++)
	{
		const float sliceCenter = (slice - 1.0) * sliceSize;
		const uint intervalCount = GetIntervalCount(slice);
		float litSize = 0;
		[loop] for (uint interval = 0; interval < intervalCount; interval++)
		{
			float end = sliceCenter + ((interval + 1.0) / intervalCount - 0.5) * sliceSize;
			[branch] if (traced)
			{
				const float3 centerWS = GetPositionWS(uv, GetVolumeDepth(0.5 * (start + end)), eyeIndex);
				litSize += (end - start) * DirectLighting::SampleVolume(centerWS + PosAdjust[eyeIndex]).a * smoothstep(0, NearFadeDistance, length(GetVectorToEye(centerWS, eyeIndex)));
				start = end;
				continue;
			}
			float endDepth = GetVolumeDepth(end);
			bool endLit = IsSunlit(GetPositionWS(uv, endDepth, eyeIndex), endDepth, hasWindows, eyeIndex);
			[branch] if (startLit || endLit)
			{
				float2 litRange = float2(start, end);
				[branch] if (startLit != endLit)
				{
					float2 edgeRange = litRange;
					[unroll] for (uint i = 0; i < EdgeSearchSteps; i++)
					{
						float middle = 0.5 * (edgeRange.x + edgeRange.y);
						float middleDepth = GetVolumeDepth(middle);
						if (IsSunlit(GetPositionWS(uv, middleDepth, eyeIndex), middleDepth, hasWindows, eyeIndex) == startLit)
							edgeRange.x = middle;
						else
							edgeRange.y = middle;
					}
					float edge = 0.5 * (edgeRange.x + edgeRange.y);
					litRange = startLit ? float2(start, edge) : float2(edge, end);
				}
				float3 litCenterWS = GetPositionWS(uv, GetVolumeDepth(0.5 * (litRange.x + litRange.y)), eyeIndex);
				litSize += (litRange.y - litRange.x) * smoothstep(0, NearFadeDistance, length(GetVectorToEye(litCenterWS, eyeIndex)));
			}
			start = end;
			startLit = endLit;
		}

		// Air in shadow adds nothing, so skip the remaining lookups
		[branch] if (litSize > 0)
			accumulated += GetScattering(GetPositionWS(uv, GetVolumeDepth(sliceCenter), eyeIndex), litSize * sliceCount, eyeIndex);
		DensityRW[uint3(dispatchID.xy, slice)] = accumulated;
	}
}
#endif
