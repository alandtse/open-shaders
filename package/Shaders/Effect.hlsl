// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#define EFFECT

#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/NeuralRenderingCategory.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"
#include "Common/VR.hlsli"

#if defined(RAYTRACED_ILLUMINATION) && defined(TEXTURE) && defined(VC)
#	include "Common/IlluminationMaterialFlags.hlsli"
#	if defined(PSHADER)
#		define SHORE_FOAM_PIXEL
#	endif
#	if !defined(SKINNED) && !defined(MSN_SPU_SKINNED) && !defined(STRIP_PARTICLES) && !defined(MEMBRANE) && \
		!defined(BLOOD) && !defined(LIGHTING) && !defined(PROJECTED_UV) && !defined(MULTBLEND) &&            \
		!defined(MULTBLEND_DECAL) && !defined(SKY_OBJECT) && !defined(MOTIONVECTORS_NORMALS)
#		define ILLUMINATION_FIRE
#		include "Common/IlluminationFire.hlsli"

float2 FireWind()
{
	return SharedData::InInterior ? 0.0f : clamp(SharedData::WindFieldAmbient.xy, -1.0f, 1.0f);
}

float FireRain()
{
#		if defined(WETNESS_EFFECTS)
	return !SharedData::InInterior && SharedData::wetnessEffectsSettings.EnableWetnessEffects ?
	           saturate(SharedData::wetnessEffectsSettings.Raining) :
	           0.0f;
#		else
	return 0.0f;
#		endif
}
#	endif
#endif

#if defined(SOFT) && defined(NORMALS) && defined(TEXTURE) && defined(FALLOFF) && defined(VC) && \
	!defined(LIGHTING) && !defined(PARTICLES) && !defined(STRIP_PARTICLES) &&                   \
	!defined(BLOOD) && !defined(MEMBRANE) && !defined(ADDBLEND) && !defined(MULTBLEND) &&       \
	!defined(MULTBLEND_DECAL) && !defined(ALPHA_TEST) && !defined(DEFERRED) && !defined(SKINNED)
#	define IS_VOLUMETRIC_FOG
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
#	if defined(TEXCOORD)
#		if defined(STRIP_PARTICLES)
	float3
#		else
	float2
#		endif
		TexCoord0: TEXCOORD0;
#	endif
#	if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
	float4 Normal: NORMAL0;
#	endif
#	if defined(BINORMAL_TANGENT)
	float4 Bitangent: BINORMAL0;
#	endif
#	if defined(VC)
	float4 Color: COLOR0;
#	endif
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif
#	if defined(VR)
	uint InstanceID: SV_INSTANCEID;
#	endif  // VR
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float4 TexCoord0: TEXCOORD0;
	float4 WorldPosition: POSITION1;
#if defined(VC)
	float4 Color: COLOR0;
#endif
#if !defined(MOTIONVECTORS_NORMALS)
	float4 FogParam: COLOR1;
#endif
#if defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS)
	float3 ScreenSpaceNormal: TEXCOORD1;
#elif (defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS))) || (defined(PROJECTED_UV) && defined(NORMALS))
	float3 TBN0: TEXCOORD1;
#endif
#if defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS))
	float FogAlpha: TEXCOORD5;
#endif
#if (defined(MEMBRANE) && defined(SKINNED) && !defined(NORMALS)) || (defined(PROJECTED_UV) && defined(NORMALS) && !defined(MEMBRANE))
	float3 TBN1: TEXCOORD2;
#endif
#if (defined(MEMBRANE) && defined(SKINNED) && !defined(NORMALS))
	float3 TBN2: TEXCOORD3;
#endif
#if defined(MEMBRANE)
	float4 ViewVector: TEXCOORD4;
#endif
#if defined(LIGHTING)
	float3 MSPosition: TEXCOORD6;
#endif
#if !(defined(MEMBRANE) && (defined(SKINNED) || defined(NORMALS)))
	float FogAlpha: TEXCOORD5;
#endif
#if defined(MOTIONVECTORS_NORMALS)
#	if !defined(LIGHTING) && !(defined(MEMBRANE) && defined(SKINNED)) && !(defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS))
	float3 ScreenSpaceNormal: TEXCOORD7;
#	endif
	float4 PreviousWorldPosition: POSITION2;
#	if (defined(LIGHTING) || (defined(MEMBRANE) && defined(SKINNED))) && !(defined(MEMBRANE) && defined(NORMALS))
	float3 ScreenSpaceNormal: TEXCOORD7;
#	endif
#endif
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;  // o11
	float CullDistance: SV_CullDistance0;  // p11
	uint EyeIndex: EYEIDX0;
#endif  // VR
};

#ifdef VSHADER
cbuffer VS_PerFrame : register(b12)
{
#	if !defined(VR)
	row_major float4x4 ScreenProj[1] : packoffset(c0);
	row_major float4x4 Proj[1] : packoffset(c4);
	row_major float4x4 ViewProj[1] : packoffset(c8);
#		if defined(SKINNED)
	float3 BonesPivot[1] : packoffset(c40);
#			if defined(MOTIONVECTORS_NORMALS)
	float3 PreviousBonesPivot[1] : packoffset(c41);
#			endif  // MOTIONVECTORS_NORMALS
#		endif      // SKINNED
#	else
	row_major float4x4 ScreenProj[2] : packoffset(c0);
	row_major float4x4 Proj[2] : packoffset(c8);
	row_major float4x4 ViewProj[2] : packoffset(c16);
#		if defined(SKINNED)
	float3 BonesPivot[2] : packoffset(c80);
#			if defined(MOTIONVECTORS_NORMALS)
	float3 PreviousBonesPivot[2] : packoffset(c82);
#			endif  // MOTIONVECTORS_NORMALS
#		endif      // SKINNED
#	endif          // VR
};

cbuffer PerTechnique : register(b0)
{
	float4 FogParam : packoffset(c0);
	float4 FogNearColor : packoffset(c1);
	float4 FogFarColor : packoffset(c2);
};

cbuffer PerMaterial : register(b1)
{
	float4 TexcoordOffset : packoffset(c0);
	float4 SoftMateralVSParams : packoffset(c1);
	float4 FalloffData : packoffset(c2);
};

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	row_major float3x4 World[1] : packoffset(c0);
	row_major float3x4 PreviousWorld[1] : packoffset(c3);
	float4 MatProj[3] : packoffset(c6);
	float4 EyePosition[1] : packoffset(c12);
	float4 PosAdjust[1] : packoffset(c13);
	float4 TexcoordOffsetMembrane : packoffset(c14);
#	else
	row_major float3x4 World[2] : packoffset(c0);
	row_major float3x4 PreviousWorld[2] : packoffset(c6);
	float4 MatProj[3] : packoffset(c12);
	float4 EyePosition[2] : packoffset(c21);
	float4 PosAdjust[2] : packoffset(c23);
	float4 TexcoordOffsetMembrane : packoffset(c25);
#	endif  // VR
}

cbuffer IndexedTexcoordBuffer : register(b11)
{
	float4 IndexedTexCoord[128] : packoffset(c0);
}

#	if defined(PROJECTED_UV)
float GetProjectedU(float3 worldPosition, float4 texCoordOffset)
{
	float projUvTmp = min(abs(worldPosition.x), abs(worldPosition.y)) *
	                  (1 / max(abs(worldPosition.x), abs(worldPosition.y)));
	float projUvTmpSqr = projUvTmp * projUvTmp;
	float projUvTmp2 =
		projUvTmpSqr *
			(projUvTmpSqr *
					(projUvTmpSqr * (projUvTmpSqr * 0.0208350997 + -0.0851330012) + 0.180141002) +
				-0.330299497) +
		0.999866009;
	float projUvTmp5;
	if (abs(worldPosition.x) > abs(worldPosition.y)) {
		projUvTmp5 = projUvTmp * projUvTmp2 * -2 + Math::HALF_PI;
	} else {
		projUvTmp5 = 0;
	}
	float projUvTmp6 = projUvTmp * projUvTmp2 + projUvTmp5;
	float projUvTmp7;
	if (worldPosition.y < -worldPosition.y) {
		projUvTmp7 = -Math::PI;
	} else {
		projUvTmp7 = 0;
	}
	float projUvTmp4 = projUvTmp6 + projUvTmp7;
	float minCoord = min(worldPosition.x, worldPosition.y);
	float maxCoord = max(worldPosition.x, worldPosition.y);
	if (minCoord < -minCoord && maxCoord >= -maxCoord) {
		projUvTmp4 = -projUvTmp4;
	}
	return abs(0.318309158 * projUvTmp4) * texCoordOffset.w + texCoordOffset.y;
}

float GetProjectedV(float3 worldPosition, uint a_eyeIndex = 0)
{
	return (-PosAdjust[a_eyeIndex].x + (PosAdjust[a_eyeIndex].z + worldPosition.z)) / PosAdjust[a_eyeIndex].y;
}
#	endif

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;
	uint eyeIndex = Stereo::GetEyeIndexVS(
#	if defined(VR)
		input.InstanceID
#	endif  // VR
	);
	precise float4 inputPosition = float4(input.Position.xyz, 1.0);

	precise row_major float4x4 world4x4 = float4x4(World[eyeIndex][0], World[eyeIndex][1], World[eyeIndex][2], float4(0, 0, 0, 1));
	precise float3x3 world3x3 =
		transpose(float3x3(transpose(World[eyeIndex])[0], transpose(World[eyeIndex])[1], transpose(World[eyeIndex])[2]));

#	if defined(SKY_OBJECT)
#		ifdef REVERSE_Z
	float4 skyObjectDepthRow = FrameBuffer::IsReverseProjection(Proj[eyeIndex]) ? 0.0.xxxx : ViewProj[eyeIndex][3];
#		else
	float4 skyObjectDepthRow = ViewProj[eyeIndex][3];
#		endif
	float4x4 viewProj = float4x4(ViewProj[eyeIndex][0], ViewProj[eyeIndex][1], skyObjectDepthRow, ViewProj[eyeIndex][3]);
#	else
	row_major float4x4 viewProj = ViewProj[eyeIndex];
#	endif

#	if defined(SKINNED)
	precise int4 actualIndices = 765.01.xxxx * input.BoneIndices.xyzw;
#		if defined(MOTIONVECTORS_NORMALS)
	float3x4 previousBoneTransformMatrix =
		Skinned::GetBoneTransformMatrix(PreviousBones, actualIndices, PreviousBonesPivot[eyeIndex], input.BoneWeights);
	precise float4 previousWorldPosition =
		float4(mul(inputPosition, transpose(previousBoneTransformMatrix)), 1);
#		endif
	float3x4 boneTransformMatrix =
		Skinned::GetBoneTransformMatrix(Bones, actualIndices, BonesPivot[eyeIndex], input.BoneWeights);
	precise float4 worldPosition = float4(mul(inputPosition, transpose(boneTransformMatrix)), 1);
	float4 viewPos = mul(viewProj, worldPosition);
#	else
	precise float4 worldPosition = float4(mul(World[eyeIndex], inputPosition), 1);
	precise float4 previousWorldPosition = float4(mul(PreviousWorld[eyeIndex], inputPosition), 1);
	precise row_major float4x4 modelView = mul(viewProj, world4x4);
	float4 viewPos = mul(modelView, inputPosition);
#		if defined(ILLUMINATION_FIRE)
	[branch] if (Permutation::ExtraFeatureDescriptor & kIlluminationFire)
	{
		const float3 position = worldPosition.xyz + SharedData::WorldEyePosition;
		worldPosition.xyz += IlluminationFire::Displacement(position, Permutation::EffectCenterZ, Permutation::EffectRadius,
			SharedData::Timer, FireWind(), FireRain(), (Permutation::ExtraFeatureDescriptor & kIlluminationCandle) != 0);
		viewPos = mul(viewProj, worldPosition);
	}
#		endif
#	endif

	vsout.Position = viewPos;

#	if defined(SKINNED)
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, actualIndices, input.BoneWeights);
	float3x3 boneRSMatrixTr = transpose(boneRSMatrix);
#	endif

#	if defined(NORMALS) || defined(MOTIONVECTORS_NORMALS)
	float3 normal = input.Normal.xyz * 2 - 1;

#		if defined(SKINNED)
	float3 worldNormal = normalize(mul(normal, boneRSMatrixTr));
#		else
	float3 worldNormal = normalize(mul(world3x3, normal));
#		endif
#	endif

#	if defined(VC)
	vsout.Color = input.Color;
#	endif

#	if !defined(MOTIONVECTORS_NORMALS)
	float fogColorParam = min(FogParam.w,
		exp2(FogParam.z * log2(saturate(length(FrameBuffer::ToStandardClip(viewPos, FrameBuffer::IsReverseProjection(Proj[eyeIndex]))) * FogParam.y - FogParam.x))));

	vsout.FogParam.xyz = lerp(FogNearColor.xyz, FogFarColor.xyz, fogColorParam);
	vsout.FogParam.w = fogColorParam;
#	endif

	float4 texCoord = float4(0, 0, 1, 0);

#	if defined(MEMBRANE)
	float4 texCoordOffset = TexcoordOffsetMembrane;
#	else
	float4 texCoordOffset = TexcoordOffset;
#	endif

#	if defined(TEXCOORD_INDEX)
#		if defined(NORMALS)
	uint index = input.TexCoord0.z;
#		else
	uint index = input.Position.w;
#		endif
#	endif

#	if defined(PROJECTED_UV)
#		if defined(NORMALS) && !defined(MEMBRANE)
	texCoord.x = dot(MatProj[0].xyz, inputPosition.xyz);
#		else
	texCoord.x = GetProjectedU(worldPosition.xyz, texCoordOffset);
#		endif
#	else
#		if defined(TEXTURE)
	float u = input.TexCoord0.x;
#			if defined(TEXCOORD_INDEX)
	u = IndexedTexCoord[index].y * u + IndexedTexCoord[index].x;
#			endif
	texCoord.x = u * texCoordOffset.z + texCoordOffset.x;
#		endif
#	endif
#	if defined(PROJECTED_UV)
#		if defined(NORMALS) && !defined(MEMBRANE)
	texCoord.y = dot(MatProj[1].xyz, inputPosition.xyz);
#		else
	texCoord.y = GetProjectedV(worldPosition.xyz, eyeIndex);
#		endif
#	else
#		if defined(TEXTURE)
	float v = input.TexCoord0.y;
#			if defined(TEXCOORD_INDEX)
	v = IndexedTexCoord[index].w * v + IndexedTexCoord[index].z;
#			endif
	texCoord.y = v * texCoordOffset.w + texCoordOffset.y;
#		endif
#	endif
#	if defined(PROJECTED_UV) && !defined(NORMALS)
	texCoord.w = input.TexCoord0.y;
#	elif defined(SOFT)
	texCoord.w = viewPos.w / SoftMateralVSParams.x;
#	elif defined(MEMBRANE) && (!defined(NORMALS) || defined(ALPHA_TEST))
	texCoord.w = input.TexCoord0.y;
#	endif
#	if defined(PROJECTED_UV) && !defined(NORMALS)
	texCoord.z = input.TexCoord0.x;
#	elif defined(FALLOFF)
	float3 inverseWorldDirection = normalize(-worldPosition.xyz);
	float WdotN = dot(worldNormal, inverseWorldDirection);
	float falloff = saturate((-FalloffData.x + abs(WdotN)) / (FalloffData.y - FalloffData.x));
	float falloffParam = (falloff * falloff) * (3 - falloff * 2);
	texCoord.z = lerp(FalloffData.z, FalloffData.w, falloffParam);
#	elif defined(MEMBRANE) && (!defined(NORMALS) || defined(ALPHA_TEST))
	texCoord.z = input.TexCoord0.x;
#	endif
	vsout.TexCoord0 = texCoord;

	float3 eyePosition = 0.0.xxx;
#	if defined(MEMBRANE) && defined(TEXTURE) && !defined(SKINNED)
	eyePosition = EyePosition[eyeIndex].xyz;
#	endif

	float3 viewPosition = inputPosition.xyz;
#	if defined(SKINNED)
	viewPosition = worldPosition.xyz;
#	endif

#	if defined(MEMBRANE)
#		if defined(SKINNED)
#			if defined(NORMALS)
	vsout.TBN0.xyz = worldNormal;
#			else
	float3x3 tbnTr = float3x3(normalize(boneRSMatrixTr[0]), normalize(boneRSMatrixTr[1]),
		normalize(boneRSMatrixTr[2]));
#				if defined(MOTIONVECTORS_NORMALS)
	tbnTr[2] = worldNormal;
#				endif
	float3x3 tbn = transpose(tbnTr);
	vsout.TBN0.xyz = tbn[0];
	vsout.TBN1.xyz = tbn[1];
	vsout.TBN2.xyz = tbn[2];
#			endif
#		endif

	vsout.ViewVector.xyz = normalize(eyePosition - viewPosition);
	vsout.ViewVector.w = 1;
#	endif

#	if !defined(SKINNED) && defined(NORMALS) && !(defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS))
#		if defined(MEMBRANE)
	vsout.TBN0.xyz = normal;
#		elif defined(PROJECTED_UV)
	vsout.TBN0.xyz = input.Normal.xyz;
#		endif
#	endif

#	if defined(MOTIONVECTORS_NORMALS) && !(defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
#		if defined(SKINNED) && !defined(MEMBRANE)
	float3 screenSpaceNormal = normal;
#		elif defined(FALLOFF) || (defined(SKINNED) && defined(MEMBRANE))
	float3 screenSpaceNormal = worldNormal;
#		else
	float4x4 modelScreen = mul(ScreenProj[eyeIndex], world4x4);
	float3 screenSpaceNormal = normalize(mul(modelScreen, float4(normal, 0))).xyz;
#		endif

	vsout.ScreenSpaceNormal = screenSpaceNormal;
#	endif

#	if defined(LIGHTING)
	vsout.MSPosition = viewPosition;
#	endif

	vsout.FogAlpha.x = FogNearColor.w;

#	if defined(PROJECTED_UV) && defined(NORMALS) && !defined(MEMBRANE)
	vsout.TBN1.xyz = MatProj[2].xyz;
#	endif

	vsout.WorldPosition = worldPosition;
#	if defined(MOTIONVECTORS_NORMALS)
	vsout.PreviousWorldPosition = previousWorldPosition;
#	endif

#	ifdef VR
	vsout.EyeIndex = eyeIndex;
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(vsout.Position, eyeIndex);
	vsout.Position = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#	endif  // VR
	return vsout;
}
#endif

typedef VS_OUTPUT PS_INPUT;
SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampNoiseSampler : register(s2);
SamplerState SampDepthSampler : register(s3);
SamplerState SampGrayscaleSampler : register(s4);

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexNormalSampler : register(t1);
Texture2D<float4> TexNoiseSampler : register(t2);
Texture2D<float4> TexDepthSamplerEffect : register(t3);
Texture2D<float4> TexGrayscaleSampler : register(t4);

#if defined(DEFERRED)
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
#	if defined(MOTIONVECTORS_NORMALS)
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
#	elif defined(NORMALS)
	float4 NormalGlossiness: SV_Target2;
#	endif
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};
#else
struct PS_OUTPUT
{
	float4 Diffuse: SV_Target0;
#	if defined(IBL)
	float4 ReflectionRadiance: SV_Target7;
#	endif
#	if defined(MOTIONVECTORS_NORMALS)
	float2 MotionVectors: SV_Target1;
	float4 ScreenSpaceNormals: SV_Target2;
#	else
	float4 Color2: SV_Target2;
#	endif
};
#endif

#ifdef PSHADER

#	if !defined(VR)
cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}
#	endif  // !VR

cbuffer PerTechnique : register(b0)
{
	float4 CameraDataEffect : packoffset(c0);
	float2 VPOSOffset : packoffset(c1);
	float2 FilteringParam : packoffset(c1.z);
};

cbuffer PerMaterial : register(b1)
{
	float4 BaseColor : packoffset(c0);
	float4 BaseColorScale : packoffset(c1);
	float4 LightingInfluence : packoffset(c2);
};

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	float4 PLightPositionX[1] : packoffset(c0);
	float4 PLightPositionY[1] : packoffset(c1);
	float4 PLightPositionZ[1] : packoffset(c2);
	float4 PLightingRadiusInverseSquared : packoffset(c3);
	float4 PLightColorR : packoffset(c4);
	float4 PLightColorG : packoffset(c5);
	float4 PLightColorB : packoffset(c6);
	float4 DLightColor : packoffset(c7);
	float4 PropertyColor : packoffset(c8);
	float4 AlphaTestRef : packoffset(c9);
	float4 MembraneRimColor : packoffset(c10);
	float4 MembraneVars : packoffset(c11);
#	else
	float4 PLightPositionX[2] : packoffset(c0);
	float4 PLightPositionY[2] : packoffset(c2);
	float4 PLightPositionZ[2] : packoffset(c4);
	float4 PLightingRadiusInverseSquared : packoffset(c6);
	float4 PLightColorR : packoffset(c7);
	float4 PLightColorG : packoffset(c8);
	float4 PLightColorB : packoffset(c9);
	float4 DLightColor : packoffset(c10);
	float4 PropertyColor : packoffset(c11);  // VR should be 11; this could start earlier though
	float4 AlphaTestRef : packoffset(c12);
	float4 MembraneRimColor : packoffset(c13);
	float4 MembraneVars : packoffset(c14);
#	endif
};

#	define LinearSampler SampBaseSampler

#	if defined(SKYLIGHTING)
#		include "Skylighting/Skylighting.hlsli"
#	endif

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler SampBaseSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		include "Common/ViewMedium.hlsli"
#	endif

#	include "Common/ShadowSampling.hlsli"

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

static const float EffectDirectionalLightScale = 0.5;

/** @brief Share of an authored, unlit colour kept under the given light: all of it from unit luminance up, proportionally less below. */
float GetAuthoredColorScale(float3 light)
{
	return saturate(Color::RGBToLuminance(light));
}

static const float SELF_LIT_ASH_BRIGHTNESS = 0.45;
static const float AUTHORED_WHITE_BRIGHTNESS = 1.0;

/** @brief Share of its own light a pixel gives off: bright parts of palette effects authored brighter than white, such as flames and embers. */
float GetSelfLitAmount(float3 authoredColor)
{
	// The engine writes BaseColorScale only with a color palette; otherwise BaseColor already contains it.
	const bool isAuthoredBright = (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor) ?
	                                  BaseColorScale.x > AUTHORED_WHITE_BRIGHTNESS :
	                                  (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) && any(BaseColor.xyz > AUTHORED_WHITE_BRIGHTNESS);
	const float brightness = max3(authoredColor);
	return isAuthoredBright ? smoothstep(SELF_LIT_ASH_BRIGHTNESS, AUTHORED_WHITE_BRIGHTNESS, brightness) : 0.0;
}

#	if defined(ADDBLEND)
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
#		if defined(EFFECTS11)
	if (SharedData::enbSettings.Enable) {
		if (isFire)
			color = ApplyFireSettings(color, SharedData::enbSettings.FireCurve, SharedData::enbSettings.FireIntensity, true);
		else if (isLightSprite)
			color = pow(abs(color), SharedData::enbSettings.LightSpriteCurve) * SharedData::enbSettings.LightSpriteIntensity;
	} else
#		endif
	{
		if (isFire)
			color = ApplyFireSettings(color, SharedData::csUtilitySettings.fireEffectCurve, SharedData::csUtilitySettings.fireEffectMult, false);
	}
	return color;
}
#	endif

bool UseAmbientEffectLighting()
{
	return SharedData::csUtilitySettings.useAmbientEffectLighting && !SharedData::InInterior && !SharedData::InMapMenu &&
	       (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
}

float3 GetEffectDirectionalLighting()
{
	float intensity = (ENABLE_LL && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0;
	float3 sourceColor = SharedData::DirLightColor.xyz / max(intensity, ShadowSampling::MinDirectionalLightMultiplier);
	return Color::AdjustUtilityColor(SharedData::linearLightingSettings.isDirLightLinear ? Color::EffectLight(sourceColor, true) : Color::AuthoredColor(sourceColor), SharedData::csUtilitySettings.directionalLightColor) *
	       intensity * SharedData::csUtilitySettings.directionalLightMult;
}

float3 GetWeatherEffectLighting(bool isSkyObject)
{
	const float3 weatherLightingColor = isSkyObject ? SharedData::linearLightingSettings.skyStaticsColor : SharedData::linearLightingSettings.effectLightingColor;
#	if defined(LIGHTING)
	return Color::WeatherEffect(ENABLE_LL ? Color::EffectLight(weatherLightingColor, true) * SharedData::linearLightingSettings.dirLightMult : DLightColor.xyz, isSkyObject, true);
#	else
	return Color::WeatherEffect(Color::EffectLight(weatherLightingColor, true) * SharedData::linearLightingSettings.dirLightMult, isSkyObject, true);
#	endif
}

float3 LimitWeatherEffectLighting(float3 weatherReference, float3 sceneReference)
{
	if (SharedData::InInterior || !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
		return weatherReference;

	// Limit the authored light before splitting it, so lost sunlight cannot reappear as ambient.
	float available = Color::RGBToLuminance(sceneReference) * SharedData::csUtilitySettings.effectBrightness;
	return weatherReference * saturate(available / max(Color::RGBToLuminance(weatherReference), EPSILON_DIVISION));
}

void ExtractEffectLightingReference(
	float3 inputReference,
	float3 ambientReference,
	float3 directionalReference,
	out float3 dirColor,
	out float3 ambientColor)
{
	static const float minLightingLuminance = 1e-5;

	float inputLuminance = Color::RGBToLuminance(inputReference);
	float ambientLuminance = Color::RGBToLuminance(ambientReference);
	float directionalLuminance = Color::RGBToLuminance(directionalReference);
	float totalLuminance = ambientLuminance + directionalLuminance;

	if (totalLuminance > minLightingLuminance && ambientLuminance > minLightingLuminance)
		ambientReference *= inputLuminance / totalLuminance;

	ambientColor = ambientReference;
	dirColor = max(0.0, inputReference - ambientColor);
}

void ExtractEffectLighting(float3 inputColor, float3 ambientLighting, out float3 dirColor, out float3 ambientColor)
{
	ExtractEffectLightingReference(
		Color::EffectLightToGamma(inputColor),
		Color::EffectLightToGamma(ambientLighting),
		Color::EffectLightToGamma(GetEffectDirectionalLighting()),
		dirColor,
		ambientColor);
}

#	if defined(LIGHTING)
float3 GetLightingColor(
	float3 msPosition,
	float3 worldPosition,
	float2 screenPosition,
	uint eyeIndex,
	float lightingInfluence,
	out float3 shadowedWeatherReference,
	out float3 shadowedInfluencedWeatherReference,
	out bool applyWeatherInfluenceToShadows,
	inout float shadowVariance,
	bool sampleDistantShadow)
{
	const bool isSkyObject = Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject;
	float3 color = GetWeatherEffectLighting(isSkyObject);
	bool suppressExternalEmittance = SharedData::InInterior && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SuppressExternalEmittance);
	shadowedWeatherReference = 0.0;
	shadowedInfluencedWeatherReference = 0.0;
	applyWeatherInfluenceToShadows = false;

#		if defined(SKYLIGHTING)
	float skylightingDiffuse = 1.0;
	if (!SharedData::InInterior) {
#			if defined(VR)
		float3 positionMSSkylight = worldPosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#			else
		float3 positionMSSkylight = worldPosition;
#			endif

		sh2 skylightingSH = Skylighting::SampleNoBias(positionMSSkylight);
		skylightingDiffuse = Skylighting::EvaluateDiffuse(skylightingSH, float3(0, 0, 1), Skylighting::GetFadeOutFactor(positionMSSkylight));
	}
#		endif

#		if defined(SKYLIGHTING) && !defined(INTERIOR)
	const float3 sceneAmbientColor = ShadowSampling::GetAmbientLightingOccluded(skylightingDiffuse, worldPosition);
#		else
	const float3 sceneAmbientColor = ShadowSampling::GetAmbientLighting(worldPosition);
#		endif

	float3 dirColor;
	float3 ambientColor;
	float3 influencedDirColor = 0.0;
	float3 influencedAmbientColor = 0.0;
	const bool useAmbientEffectLighting = UseAmbientEffectLighting();
	bool useWeatherEffectLighting = !suppressExternalEmittance && !useAmbientEffectLighting;
	if (useWeatherEffectLighting) {
		float3 weatherReference = Color::EffectLightToGamma(color);
		float3 ambientReference = Color::EffectLightToGamma(sceneAmbientColor);
		float3 directionalReference = Color::EffectLightToGamma(GetEffectDirectionalLighting());
		if (!isSkyObject)
			weatherReference = LimitWeatherEffectLighting(weatherReference, ambientReference + directionalReference);
		ExtractEffectLightingReference(weatherReference, ambientReference, directionalReference, dirColor, ambientColor);
		applyWeatherInfluenceToShadows = ENABLE_LL && lightingInfluence > 0.0 && lightingInfluence < 1.0;
		if (applyWeatherInfluenceToShadows) {
			float3 influencedReference = lerp(1.0.xxx, weatherReference, lightingInfluence);
			ExtractEffectLightingReference(influencedReference, ambientReference, directionalReference, influencedDirColor, influencedAmbientColor);
		}
	} else {
		dirColor = useAmbientEffectLighting ? GetEffectDirectionalLighting() * EffectDirectionalLightScale : ShadowSampling::GetDirectionalLighting();
		ambientColor = sceneAmbientColor;
	}

#		if defined(EFFECTS11)
	if (SharedData::enbSettings.EnableParticle && !useAmbientEffectLighting) {
		useWeatherEffectLighting = false;
		applyWeatherInfluenceToShadows = false;
		dirColor = ShadowSampling::GetDirectionalLighting();
		ambientColor = sceneAmbientColor;
		dirColor *= SharedData::enbSettings.ParticleLightingInfluence;
		ambientColor *= SharedData::enbSettings.ParticleAmbientInfluence;
	}
#		endif

	float dirShadow = 1.0;
#		if !defined(SOFT) || !defined(LIGHT_LIMIT_FIX)
	float3 viewDirection = normalize(worldPosition.xyz);
	float unusedSurfaceShadow;
#		endif

	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);

	[branch] if (inWorld && ShadowSampling::HasDirectionalShadows())
	{
#		if defined(SOFT) && defined(LIGHT_LIMIT_FIX)
		float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(screenPosition, SharedData::BufferDim.xy), SharedData::FrameCount);
		float2 rotation;
		sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
		float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);
		float3 worldPositionWS = worldPosition.xyz + SharedData::GetWorldEyePosition(eyeIndex);
		dirShadow = LightLimitFix::GetDirectionalShadow(worldPosition.xyz, worldPositionWS, rotationMatrix, eyeIndex);
		dirShadow *= ShadowSampling::GetWorldShadow(worldPosition.xyz, SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, false, sampleDistantShadow);
#		else
		dirShadow = ShadowSampling::Get3DFilteredShadow(worldPosition.xyz, viewDirection, screenPosition, eyeIndex, unusedSurfaceShadow, sampleDistantShadow);
#		endif
	}

	shadowVariance = 1.0 - sqrt(saturate(fwidth(dirShadow)));

	float sunlightFogAttenuation = 1.0;
#		if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		sunlightFogAttenuation = ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, SharedData::GetWorldEyePosition(eyeIndex));
#		endif
	dirColor *= dirShadow * sunlightFogAttenuation;
	if (applyWeatherInfluenceToShadows)
		influencedDirColor *= dirShadow * sunlightFogAttenuation;

#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled) {
		const float3 sunTransmittance = PhysSky::SampleDirLightTr(SampDepthSampler) *
		                                PhysSky::GetDirlightTransmittance(worldPosition + SharedData::GetWorldEyePosition(eyeIndex), SampDepthSampler, true);
		dirColor *= sunTransmittance;
		influencedDirColor *= sunTransmittance;
	}
#		endif

#		if defined(SKYLIGHTING)
#			if defined(IBL)
	if (!SharedData::iblSettings.EnableIBL)
#			endif
	{
		if (useWeatherEffectLighting)
			ambientColor = Color::EffectLight(ambientColor);
		ambientColor = Color::IrradianceToLinear(ambientColor);
		ambientColor *= skylightingDiffuse;
		ambientColor = Color::IrradianceToGamma(ambientColor);
		if (useWeatherEffectLighting)
			ambientColor = Color::EffectLightToGamma(ambientColor);
		if (applyWeatherInfluenceToShadows) {
			influencedAmbientColor = Color::EffectLight(influencedAmbientColor);
			influencedAmbientColor = Color::IrradianceToLinear(influencedAmbientColor);
			influencedAmbientColor *= skylightingDiffuse;
			influencedAmbientColor = Color::IrradianceToGamma(influencedAmbientColor);
			influencedAmbientColor = Color::EffectLightToGamma(influencedAmbientColor);
		}
	}
#		endif

	if (useWeatherEffectLighting) {
		shadowedWeatherReference = dirColor + ambientColor;
		color = Color::EffectLight(shadowedWeatherReference);
		if (applyWeatherInfluenceToShadows)
			shadowedInfluencedWeatherReference = influencedDirColor + influencedAmbientColor;
	} else {
		color = dirColor + ambientColor;
	}
	if (useAmbientEffectLighting) {
		float brightness = isSkyObject ? SharedData::csUtilitySettings.skyStaticBrightness : SharedData::csUtilitySettings.effectBrightness;
		color = Color::EffectLight(Color::EffectLightToGamma(Color::WeatherEffect(color, isSkyObject)) * brightness);
	}

#		if defined(LIGHT_LIMIT_FIX)
	[branch] if (!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
#		endif
	{
		float4 lightDistanceSquared = (PLightPositionX[eyeIndex] - msPosition.xxxx) * (PLightPositionX[eyeIndex] - msPosition.xxxx) + (PLightPositionY[eyeIndex] - msPosition.yyyy) * (PLightPositionY[eyeIndex] - msPosition.yyyy) + (PLightPositionZ[eyeIndex] - msPosition.zzzz) * (PLightPositionZ[eyeIndex] - msPosition.zzzz);
		float4 lightFadeMul = 1.0.xxxx - saturate(PLightingRadiusInverseSquared * lightDistanceSquared);
#		if defined(EFFECTS11)
		float pointScale = SharedData::enbSettings.EnableParticle ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#		else
		float pointScale = 1.0;
#		endif
		[unroll] for (uint lightIndex = 0; lightIndex < 4; lightIndex++)
		{
			float3 pointColor = float3(PLightColorR[lightIndex], PLightColorG[lightIndex], PLightColorB[lightIndex]);
			color += Color::EffectPointLight(pointColor) * Color::LegacyLightFalloff(lightFadeMul[lightIndex]) * pointScale;
		}
	}

	return color;
}
#	else
float GetViewRayShadow(float3 worldPosition, float depth, uint eyeIndex, float noise, bool sampleDistantShadow)
{
	static const uint sampleCount = 8;
	static const float rcpSampleCount = 1.0 / float(sampleCount);

	// Enough for sky statics
	float maxDistance = max(0, SharedData::GetScreenDepth(depth));
	float viewRayLength = 2048.0;
	float3 viewDirection = normalize(worldPosition);
	float3 startPosition = worldPosition - viewDirection * viewRayLength;
	float3 endPosition = worldPosition + viewDirection * min(maxDistance, viewRayLength);

	float shadow = 1.0;

	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);

	[branch] if (inWorld && !SharedData::InInterior)
	{
		shadow = 0.0;
#		if defined(LOD_SHADOWS)
		LODShadows::RayProjection lodRay = LODShadows::PrepareRay(startPosition + SharedData::GetWorldEyePosition(eyeIndex),
			endPosition + SharedData::GetWorldEyePosition(eyeIndex), sampleDistantShadow && ShadowSampling::HasDistantShadows());
		[branch] if (lodRay.mode != LODShadows::RayOccluded)
#		endif
			for (uint i = 0; i < sampleCount; i++)
		{
			float t = (float(i) + noise) * rcpSampleCount;
			float3 samplePositionWS = lerp(startPosition, endPosition, t);
			float sampleShadow = 0.0;
#		if defined(LOD_SHADOWS)
			float visibility = LODShadows::SampleRay(lodRay, t, samplePositionWS + SharedData::GetWorldEyePosition(eyeIndex), LinearSampler);
			[branch] if (visibility > 0.0)
				sampleShadow = ShadowSampling::GetTerrainCloudShadow(samplePositionWS, SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, sampleDistantShadow) * visibility;
#		else
			sampleShadow = ShadowSampling::GetWorldShadow(samplePositionWS, SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, false, sampleDistantShadow);
#		endif
#		if defined(PHYSICAL_SKY)
			if (SharedData::physSkyData.enabled)
				sampleShadow *= dot(PhysSky::GetDirlightTransmittance(samplePositionWS + SharedData::GetWorldEyePosition(eyeIndex), SampDepthSampler, true), 1.0f.xxx / 3.0f);
#		endif
			shadow += sampleShadow;
		}
		shadow *= rcpSampleCount;
	}

	return shadow;
}

float3 GetLightingShadow(float3 color, float3 materialColor, float3 worldPosition, float2 screenPosition, float depth, uint eyeIndex, inout float shadowVariance, float noise, bool isSkyObject, bool sampleDistantShadow, bool relightSkyStatic)
{
	color = Color::EffectLight(color);
	if (isSkyObject)
		color = Color::WeatherEffect(color, true, true);

	float3 dirColor;
	float3 ambientColor;
#		if defined(SKYLIGHTING) && !defined(INTERIOR)
	float3 ambientLighting = ShadowSampling::GetAmbientLightingOccluded(1.0, worldPosition);
#		else
	float3 ambientLighting = ShadowSampling::GetAmbientLighting(worldPosition);
#		endif
	const bool useAmbientEffectLighting = UseAmbientEffectLighting();
	if (useAmbientEffectLighting) {
		dirColor = GetEffectDirectionalLighting() * EffectDirectionalLightScale;
		ambientColor = ambientLighting;
	} else {
		dirColor = GetEffectDirectionalLighting();
		ambientColor = ambientLighting;
	}

	float shadow;
	[branch] if (isSkyObject)
	{
		shadow = GetViewRayShadow(worldPosition, depth, eyeIndex, noise, sampleDistantShadow);
	}
	else
	{
		shadow = ShadowSampling::GetWorldShadow(worldPosition, SharedData::GetWorldEyePosition(eyeIndex), eyeIndex, false, sampleDistantShadow);
	}

	shadowVariance = 1.0 - sqrt(saturate(fwidth(shadow)));

#		if defined(EXP_HEIGHT_FOG)
	[branch] if (SharedData::exponentialHeightFogSettings.enabled)
	{
		shadow *= ExponentialHeightFog::GetSunlightFogAttenuation(worldPosition.xyz, SharedData::GetWorldEyePosition(eyeIndex));
	}
#		endif

	float3 sunlightTransmission = shadow;
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		sunlightTransmission *= PhysSky::SampleDirLightTr(SampDepthSampler);
	if (relightSkyStatic) {
		float3 sunLight = ShadowSampling::GetDirectionalLighting();
		float3 sceneLight = ShadowSampling::GetSceneLightingColor(worldPosition);
		float3 shadowedSceneLight = sceneLight * (1.0 - saturate(sunLight * (1.0 - sunlightTransmission) / max(sceneLight, EPSILON_DIVISION)));
		color = materialColor * Color::EffectLightToGamma(shadowedSceneLight * SharedData::physSkyData.skyStaticsBrightness / Math::PI);
	} else
#		endif
		if (useAmbientEffectLighting) {
		dirColor *= sunlightTransmission;
		float brightness = isSkyObject ? SharedData::csUtilitySettings.skyStaticBrightness : SharedData::csUtilitySettings.effectBrightness;
		float3 lighting = Color::EffectLightToGamma(Color::WeatherEffect(dirColor + ambientColor, isSkyObject));
		color = materialColor * (isSkyObject ? lighting : Color::EffectLighting(lighting)) * brightness;
	} else {
		float3 directionalReference = Color::EffectLightToGamma(dirColor);
		float3 sceneReference = directionalReference + Color::EffectLightToGamma(ambientColor);
		float3 shadowScale = 1.0 - saturate(directionalReference * (1.0 - sunlightTransmission) / max(sceneReference, EPSILON_DIVISION));
		// Authored colours keep their hue: a per-channel ratio would tint them opposite a coloured light
		if (isSkyObject) {
			shadowScale = Color::RGBToLuminance(sceneReference * shadowScale) / max(Color::RGBToLuminance(sceneReference), EPSILON_DIVISION);
			if (!SharedData::InInterior && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
				shadowScale *= GetAuthoredColorScale(sceneReference);
#		if defined(EFFECTS11)
			if (SharedData::enbSettings.Enable)
				shadowScale *= SharedData::csUtilitySettings.skyStaticBrightness;
#		endif
		}
		float3 reference = isSkyObject ? Color::EffectLightToGamma(color) : LimitWeatherEffectLighting(Color::EffectLightToGamma(GetWeatherEffectLighting(false)), sceneReference);
		color = isSkyObject ? reference * shadowScale : materialColor * Color::EffectLighting(reference * shadowScale);
	}
	return color;
}
#	endif

PS_OUTPUT ShadeEffect(PS_INPUT input, bool sampleDistantShadow)
{
	PS_OUTPUT psout = (PS_OUTPUT)0;

#	if defined(SHORE_FOAM_PIXEL)
	// Foam now shades on the rolling water mesh. The original, taller sheet would still cover its crests.
	if (Permutation::ExtraFeatureDescriptor & kIlluminationShoreWave)
		discard;
#	endif

#	if defined(ILLUMINATION_FIRE)
	const bool physicalFlame = (Permutation::ExtraFeatureDescriptor & kIlluminationFire) != 0;
#	endif

#	if !defined(VR)
	uint eyeIndex = 0;
#	else
	uint eyeIndex = input.EyeIndex;
#	endif  // !VR

	float4 fogMul = 1;
#	if !defined(MULTBLEND)
	fogMul.xyz = input.FogAlpha;
#	endif

#	if defined(MEMBRANE)
#		if !defined(MOTIONVECTORS_NORMALS) && defined(ALPHA_TEST)
	float noiseAlpha = TexNoiseSampler.Sample(SampNoiseSampler, input.TexCoord0.zw).w;
#			if defined(VC)
	noiseAlpha *= input.Color.w;
#			endif
	if (noiseAlpha - AlphaTestRef.x < 0) {
		discard;
	}
#		endif

#		if defined(MOTIONVECTORS_NORMALS) && defined(MEMBRANE) && !defined(SKINNED) && defined(NORMALS)
	float3 normal = input.ScreenSpaceNormal;
#		elif defined(NORMALS)
	float3 normal = input.TBN0;
#		else
	float3 normal = TexNormalSampler.Sample(SampNormalSampler, input.TexCoord0.zw).xzy * 2 - 1;
#			if defined(SKINNED)
	normal = mul(normal, transpose(float3x3(input.TBN0, input.TBN1, input.TBN2)));
#			endif
#		endif
	float NdotV = dot(normal, input.ViewVector.xyz);
	float membraneColorMul = pow(saturate(1 - NdotV), MembraneVars.x);
	float4 membraneColor = MembraneRimColor * membraneColorMul;
#	elif defined(PROJECTED_UV) && defined(NORMALS)
	float2 noiseTexCoord = 0.00333333341 * input.TexCoord0.xy;
	float noise = TexNoiseSampler.Sample(SampNoiseSampler, noiseTexCoord).x * 0.2 + 0.4;
	if (dot(input.TBN0, input.TBN1) - noise < 0) {
		discard;
	}
#	endif

	float softMul = 1;
	float depth = 1;
#	if defined(SOFT)
	depth = TexDepthSamplerEffect.Load(int3(input.Position.xy, 0)).x;
#		ifdef REVERSE_Z
	if (FrameBuffer::IsReverseProjection())
		depth = 1 - depth;
#		endif
	softMul = saturate(-input.TexCoord0.w + LightingInfluence.y / ((1 - depth) * CameraDataEffect.z + CameraDataEffect.y));
#	endif

	float4 baseTexColor = float4(1, 1, 1, 1);
	float4 baseColor = float4(1, 1, 1, 1);
#	if !defined(TEXTURE)
	[branch] if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor || Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha)
#	endif
	{
		baseTexColor = TexBaseSampler.Sample(SampBaseSampler, input.TexCoord0.xy);
		baseColor *= baseTexColor;
		if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::IgnoreTexAlpha || Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) {
			baseColor.w = 1;
		}
	}

#	if defined(MEMBRANE)
	float4 baseColorMul = float4(1, 1, 1, 1);
#	else
	float4 baseColorMul = BaseColor;
#		if defined(VC) && !defined(PROJECTED_UV)
	baseColorMul *= input.Color;
#		endif
#	endif

#	if defined(MEMBRANE)
	baseColor.w *= input.ViewVector.w;
#	else
	baseColor.w *= input.TexCoord0.z;
#	endif

	baseColor = baseColorMul * baseColor;
	baseColor.w *= softMul;

#	if defined(SOFT) && !(defined(FALLOFF) && defined(MULTBLEND))
	if (baseColor.w - 0.003 < 0) {
		discard;
	}
#	endif

	float lightingInfluence = LightingInfluence.x;
	float3 propertyColor = PropertyColor.xyz;
#	if !defined(LIGHTING) && !defined(MEMBRANE)
	propertyColor = Color::CompensateGammaInput(propertyColor, Color::GameGamma);
#	endif
	float3 shadowedWeatherReference = 0.0;
	float3 shadowedInfluencedWeatherReference = 0.0;
	bool applyWeatherInfluenceToShadows = false;
	float shadowVariance = 1.0;

	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(input.Position.xy, SharedData::BufferDim.xy), SharedData::FrameCount);

	float2 rotation;
	sincos(Math::TAU * screenNoise, rotation.y, rotation.x);
	float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);

#	if defined(ADDBLEND) || defined(EFFECTS11) || defined(PHYSICAL_SKY)
	bool isFire = false;
	bool isLightSprite = false;
#		if defined(ADDBLEND) && !defined(LIGHTING) && !defined(MEMBRANE) && !defined(BLOOD) && !defined(PROJECTED_UV)
	const bool grayscaleToColor = Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor;
	const bool grayscaleToAlpha = Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha;
	const bool skyObject = Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject;
#			if defined(TEXTURE)
	const bool plainTexture = !grayscaleToColor && !grayscaleToAlpha && !(Permutation::PixelShaderDescriptor & Permutation::EffectFlags::IgnoreTexAlpha);
#			else
	const bool plainTexture = false;
#			endif
#			if defined(PARTICLES) && defined(TEXCOORD_INDEX) && defined(INDEXED_TEXTURE) && !defined(SOFT)
	isFire = true;
#			else
	// ENB's classes: a palette-mapped additive effect (a spell bolt, a flame) is fire; a light sprite is a sky glow or a soft
	// plain-textured glow. Everything else keeps its own brightness.
	isFire = grayscaleToColor && grayscaleToAlpha;
#				if defined(ILLUMINATION_FIRE)
	isFire = isFire || physicalFlame;
#				endif
#				if defined(SOFT)
	isLightSprite = !isFire && (skyObject || plainTexture);
#				else
	isLightSprite = !isFire && skyObject;
#				endif
#			endif
#		endif
#	endif

#	if defined(EFFECTS11)
#		if !defined(IS_VOLUMETRIC_FOG) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	const bool particleIntensityApplies = SharedData::enbSettings.EnableParticle && !(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject) && !isFire;
	if (particleIntensityApplies)
		propertyColor *= SharedData::enbSettings.ParticleIntensity;
#		endif
#	endif

#	if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	const bool isEnbVolumetricFog = SharedData::enbSettings.Enable && !(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject) &&
	                                (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) && !(Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor);
#	endif

	float alpha = baseColor.w;

#	if defined(BLOOD)
	alpha = baseColor.y;
	float deltaY = saturate(baseColor.y - AlphaTestRef.x);
	float bloodMul = baseColor.z;
#		if defined(VC)
	bloodMul *= input.Color.w;
#		endif
	if (deltaY < AlphaTestRef.y) {
		bloodMul *= (deltaY / AlphaTestRef.y);
	}
	baseColor.xyz = saturate(float3(2, 1, 1) - bloodMul.xxx) * (-bloodMul * AlphaTestRef.z + 1);
#	endif

	alpha *= PropertyColor.w;

	float baseColorScale = BaseColorScale.x;

#	if defined(MEMBRANE)
	baseColor.xyz = (PropertyColor.xyz + baseColor.xyz) * alpha + membraneColor.xyz * membraneColor.w;
	alpha += membraneColor.w;
	baseColorScale = MembraneVars.z;
#	endif

	if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha)
		alpha = TexGrayscaleSampler.Sample(SampGrayscaleSampler, float2(baseTexColor.w, alpha)).w;

	[branch] if (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToColor)
	{
		float2 grayscaleToColorUv = float2(baseTexColor.y, baseColorMul.x);
#	if defined(MEMBRANE)
		grayscaleToColorUv.y = PropertyColor.x;
#	endif
		baseColor.xyz = baseColorScale * TexGrayscaleSampler.Sample(SampGrayscaleSampler, grayscaleToColorUv).xyz;
	}

#	if defined(ILLUMINATION_FIRE)
	[branch] if (physicalFlame)
	{
		const float3 position = input.WorldPosition.xyz + SharedData::WorldEyePosition;
		const float3 view = input.WorldPosition.xyz * rsqrt(max(dot(input.WorldPosition.xyz, input.WorldPosition.xyz), EPSILON_LENGTH_SQ));
		const float height = IlluminationFire::Height(position.z, Permutation::EffectCenterZ, Permutation::EffectRadius);
		IlluminationFire::Apply(baseColor.xyz, alpha, position, view, SharedData::Timer, FireWind(), FireRain(),
			(Permutation::ExtraFeatureDescriptor & kIlluminationCandle) != 0, height);
	}
#	endif

#	if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	[branch] if (isEnbVolumetricFog)
		alpha = saturate(alpha * SharedData::enbSettings.VolumetricFogOpacity);
#	endif

#	if !defined(MOTIONVECTORS_NORMALS)
	if (alpha * fogMul.w - AlphaTestRefRS < 0) {
		discard;
	}

#		if !defined(DEFERRED)
	// Blends to nothing, so skip the lighting. Returning instead of discarding keeps any depth write.
	[branch] if (alpha == 0.0 && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::SourceAlphaBlend))
	{
		return psout;
	}
#		endif
#	endif

	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WorldPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);

	float unlitScale = 1.0;
#	if defined(LIGHTING)
	propertyColor = GetLightingColor(
		input.MSPosition.xyz,
		input.WorldPosition.xyz,
		input.Position.xy,
		eyeIndex,
		lightingInfluence,
		shadowedWeatherReference,
		shadowedInfluencedWeatherReference,
		applyWeatherInfluenceToShadows,
		shadowVariance,
		sampleDistantShadow);

#		if defined(LIGHT_LIMIT_FIX)
	bool inWorld = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld;

	uint numClusteredLights = 0;
	uint lightOffset = 0;
	uint clusterIndex = 0;
	uint numStrictLights = 0;
	if (inWorld) {
		// Gate strict lights behind inWorld too -- they live in
		// LightLimitFix::StrictLights which is populated from world-space
		// CB data. Including them on non-world passes (UI overlays, blood
		// splatter on screen-space surfaces, etc.) leaks world lighting
		// into effects that shouldn't be lit by point/spot lights at all.
		// Clustered lights are already inWorld-gated below; strict needs
		// the same treatment for symmetry.
		numStrictLights = LightLimitFix::NumStrictLights;
#			if defined(NATIVE_LLF)
		[branch] if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, input.WorldPosition.xyz, eyeIndex, clusterIndex))
		{
			LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
#			else
		[branch] if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex))
		{
			LightLimitFix::LightGrid clusterGrid = LightLimitFix::lightGrid[clusterIndex];
#			endif
			numClusteredLights = clusterGrid.lightCount;
			lightOffset = clusterGrid.offset;
		}
	}
	uint totalLightCount = numStrictLights + numClusteredLights;

#			if defined(EFFECTS11)
	float pointLightingScale = SharedData::enbSettings.EnableParticle ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#			else
	float pointLightingScale = 1.0;
#			endif

	[loop] for (uint i = 0; i < totalLightCount; i++)
	{
		LightLimitFix::Light light;
		if (i < numStrictLights) {
			light = LightLimitFix::StrictLights[i];
		} else {
#			if defined(NATIVE_LLF)
			uint clusteredLightIndex = LightLimitFix::GetLightIndex(lightOffset + (i - numStrictLights));
			light = LightLimitFix::LoadClusterLight(clusteredLightIndex, eyeIndex);
#			else
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + (i - numStrictLights)];
			light = LightLimitFix::lights[clusteredLightIndex];
#			endif
			if (LightLimitFix::IsLightIgnored(light))
				continue;
		}

		float3 lightDirection = light.positionWS[eyeIndex].xyz - input.WorldPosition.xyz;
		float lightDist = length(lightDirection);

#			if defined(NATIVE_LLF)
		float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light, lightDirection);
#			else
		float intensityMultiplier = LightLimitFix::GetAttenuation(lightDist, light);
		[branch] if ((light.lightFlags & LightLimitFix::LightFlags::Shadow) && light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots)
			intensityMultiplier *= LightLimitFix::GetShadowLightFootprint(light.shadowMapIndex, input.WorldPosition.xyz + SharedData::GetWorldEyePosition(eyeIndex));
#			endif
		if (intensityMultiplier < 1e-5)
			continue;

		const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
		float3 lightColor = Color::EffectPointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * intensityMultiplier * 0.5 * light.fade;
		propertyColor += lightColor * pointLightingScale;
	}

#		endif
	propertyColor = Color::EffectLightToGamma(propertyColor);
	if (applyWeatherInfluenceToShadows) {
		propertyColor = shadowedInfluencedWeatherReference +
		                lightingInfluence * (propertyColor - shadowedWeatherReference);
		lightingInfluence = 1.0;
	}
	propertyColor = Color::EffectLighting(propertyColor);
	// Membranes may hold unfilled light constants, and a smaller multiply factor darkens the background
#		if !defined(MEMBRANE) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld)
		unlitScale = GetAuthoredColorScale(propertyColor);
#		endif
#	elif defined(MEMBRANE)
	propertyColor *= 0;
	lightingInfluence = 0;
#	endif

#	if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	[branch] if (isEnbVolumetricFog)
	{
		unlitScale = 1.0;
		float volumetricFogShadow = 1.0;
		[branch] if (SharedData::enbSettings.VolumetricFogEnableShadows)
			volumetricFogShadow = GetViewRayShadow(input.WorldPosition.xyz, depth, eyeIndex, screenNoise, sampleDistantShadow);
		float3 volumetricFogScale = SharedData::enbSettings.VolumetricFogIntensity * SharedData::enbSettings.VolumetricFogColorFilter;
		[branch] if (SharedData::enbSettings.VolumetricFogEnableLighting)
		{
			float3 volumetricFogTint = BaseColor.xyz;
			volumetricFogTint /= max(max(max(volumetricFogTint.x, volumetricFogTint.y), volumetricFogTint.z), 1.0);
			float3 volumetricFogLight = ShadowSampling::GetDirectionalLighting() * volumetricFogShadow + ShadowSampling::GetAmbientLighting(input.WorldPosition.xyz);
			baseColor.xyz = pow(max(volumetricFogTint * baseTexColor.xyz, 0.0), SharedData::enbSettings.VolumetricFogCurve) * volumetricFogLight * volumetricFogScale * 0.5;
			lightingInfluence = 0.0;
		}
		else
		{
			float volumetricFogShade = lerp(1.0 - SharedData::enbSettings.VolumetricFogShadowAmount, 1.0, volumetricFogShadow);
			baseColor.xyz = pow(max(baseColor.xyz, 0.0), SharedData::enbSettings.VolumetricFogCurve) * volumetricFogShade * volumetricFogScale;
		}
	}
#	endif

	baseColor.xyz = Color::CompensateGammaInput(baseColor.xyz, Color::GameGamma);
	float3 lightColor = lerp(baseColor.xyz * unlitScale, propertyColor * baseColor.xyz, lightingInfluence);

#	if !defined(LIGHTING) && defined(VC) && defined(TEXCOORD) && defined(NORMALS) && defined(TEXTURE) && defined(FALLOFF) && defined(SOFT)
	const bool isSkyStatic = (Permutation::PixelShaderDescriptor & Permutation::EffectFlags::GrayscaleToAlpha) && lightingInfluence == 1.0;
#	else
	const bool isSkyStatic = false;
#	endif
#	if !defined(LIGHTING) && !defined(MEMBRANE)
	const bool isSkyObject = isSkyStatic || (Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject);
#		if defined(ADDBLEND) || defined(MULTBLEND) || defined(MULTBLEND_DECAL)
	const bool useAmbientLighting = UseAmbientEffectLighting() && isSkyObject;
	const bool useWeatherLighting = false;
#		else
	const bool useAmbientLighting = UseAmbientEffectLighting();
	const bool useWeatherLighting = ENABLE_LL && !SharedData::InInterior && !isSkyObject && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
#		endif
	bool applyLighting = isSkyStatic || (lightingInfluence > 0.0 && (useAmbientLighting || useWeatherLighting));
#		if defined(EFFECTS11) && defined(IS_VOLUMETRIC_FOG)
	applyLighting = applyLighting && !isEnbVolumetricFog;
#		endif
	[branch] if (applyLighting)
	{
		float3 unlitColor = useAmbientLighting || !isSkyObject ? baseColor.xyz : lightColor;
#		if !defined(ADDBLEND) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
		float3 selfLitColor = lightColor;
#			if defined(EFFECTS11) && !defined(IS_VOLUMETRIC_FOG)
		// propertyColor already contains the particle intensity, which ambient lighting applies to the unlit part as well.
		if (useAmbientLighting && particleIntensityApplies)
			selfLitColor = lerp(baseColor.xyz * SharedData::enbSettings.ParticleIntensity, propertyColor * baseColor.xyz, lightingInfluence);
#			endif
		selfLitColor *= isSkyObject ? 0.0 : GetSelfLitAmount(baseColor.xyz);
#		endif
		bool relightSkyStatic = false;
#		if defined(PHYSICAL_SKY)
		relightSkyStatic = isSkyStatic && SharedData::physSkyData.enabled && SharedData::physSkyData.lightSkyStatics;
#		endif
		float3 materialColor = baseColor.xyz * (useAmbientLighting || relightSkyStatic ? 1.0.xxx : propertyColor);
		lightColor = lerp(unlitColor, GetLightingShadow(lightColor, materialColor, input.WorldPosition.xyz, input.Position.xy, depth, eyeIndex, shadowVariance, screenNoise, isSkyObject, sampleDistantShadow, relightSkyStatic), lightingInfluence);
#		if defined(EFFECTS11) && !defined(IS_VOLUMETRIC_FOG) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
		if (useAmbientLighting && !isSkyStatic && particleIntensityApplies)
			lightColor *= SharedData::enbSettings.ParticleIntensity;
#		endif
#		if !defined(ADDBLEND) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
		lightColor = max(lightColor, selfLitColor);
#		endif
	}
#		if defined(ADDBLEND) && defined(PHYSICAL_SKY) && !defined(DEFERRED) && !defined(BLOOD) && !defined(PROJECTED_UV)
	else if ((isFire || grayscaleToColor) && !isSkyObject && SharedData::physSkyData.enabled &&
			 ENABLE_LL && SharedData::linearLightingSettings.isDirLightLinear && !SharedData::InInterior && !SharedData::InMapMenu &&
			 (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			 !(Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::InReflection | Permutation::ExtraFlags::MenuItem)))
	{
		// Authored white sunlight receives the Lambert factor and image-space scale that the physical override bypasses.
		const float authoredSunlight = Math::PI * max(1.0, SharedData::linearLightingSettings.dirLightMult);
		const float physicalSunlight = Color::RGBToLuminance(SharedData::DirLightColor.rgb, Color::kRec709LuminanceWeights);
		lightColor *= Color::LinearToSkyrimGamma(max(1.0, physicalSunlight / authoredSunlight));
	}
#		endif
#		if defined(PARTICLES) && !defined(ADDBLEND) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	else if (!isSkyObject && lightingInfluence > 0.0 && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
	{
		float3 lighting = Color::EffectLightToGamma(Color::WeatherEffect(Color::EffectLight(propertyColor), false, true));
		lighting = Color::EffectLighting(lighting) * SharedData::csUtilitySettings.effectBrightness;
		lightColor = baseColor.xyz * lerp(1.0.xxx, lighting, lightingInfluence);
	}
#		endif
#	endif

	[branch] if (isSkyStatic)
	{
		if (SharedData::csUtilitySettings.skyStaticTransparency == 1.0)
			discard;
#	if !defined(ADDBLEND) && !defined(MULTBLEND)
		alpha *= 1.0 - SharedData::csUtilitySettings.skyStaticTransparency;
#	endif
	}

#	if !defined(DEFERRED) && defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && (Permutation::ExtraShaderDescriptor & (Permutation::ExtraFlags::InWorld | Permutation::ExtraFlags::InReflection))) {
		const float3 physSkyViewDir = normalize(input.WorldPosition.xyz);
		const float physSkyDist = length(input.WorldPosition.xyz);
		if (ViewAtmosphere::ReflectionEnabled()) {
			const ViewAtmosphere::Medium medium = PhysSky::SampleReflectionMedium(physSkyViewDir, physSkyDist, SampBaseSampler, false);
#		if defined(ADDBLEND)
			lightColor = Color::EffectLightToGamma(ColorManagement::SceneColor::ScaleByLinear(Color::EffectLight(lightColor), medium.transmittance));
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
			lightColor = lerp(1.0.xxx, lightColor, medium.transmittance);
#		else
			lightColor = Color::EffectLightToGamma(ColorManagement::SceneColor::ScaleAndAddLinear(Color::EffectLight(lightColor), medium.transmittance, medium.luminance));
#		endif
		} else {
#		if defined(ADDBLEND)
			lightColor = Color::EffectLightToGamma(Color::EffectLight(lightColor) * PhysSky::SampleAp(physSkyViewDir, input.Position.xy, physSkyDist, SampBaseSampler).w);
#		elif !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
			if ((Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) != 0)
				lightColor = Color::EffectLightToGamma(PhysSky::CompositeAerialPerspectiveReflection(Color::EffectLight(lightColor), physSkyViewDir, physSkyDist, SampBaseSampler));
			else
				lightColor = Color::EffectLightToGamma(PhysSky::CompositeAerialPerspective(Color::EffectLight(lightColor), physSkyViewDir, input.Position.xy, Stereo::ConvertToStereoUV(screenUV, eyeIndex), physSkyDist, SampBaseSampler));
#		endif
		}
	}
#	endif

	float3 blendedColor = lightColor;
	bool composeMedium = false;
#	if !defined(DEFERRED) && (defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG))
	composeMedium = SharedData::PostWaterComposite &&
	                (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) != 0 &&
	                (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) == 0;
	if (composeMedium) {
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(input.WorldPosition.xyz, screenUV, eyeIndex, SampBaseSampler);
#		if defined(EXP_HEIGHT_FOG) && !defined(MOTIONVECTORS_NORMALS)
		if (ExponentialHeightFog::ShouldLayerVanillaFog()) {
#			if defined(ADDBLEND)
			blendedColor *= 1.0 - Color::FogAlpha(input.FogParam.w);
#			elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
			lightColor = lerp(lightColor, 1.0.xxx, saturate(1.5 * Color::FogAlpha(input.FogParam.w)));
#			else
		lightColor = Color::EffectLightToGamma(ViewMedium::BlendVanillaFog(Color::EffectLight(lightColor), input.FogParam, input.WorldPosition.xyz, false));
#			endif
		}
#		endif
#		if defined(ADDBLEND)
		blendedColor = ApplyAdditiveCurves(blendedColor, isFire, isLightSprite);
		blendedColor = Color::EffectLightToGamma(ColorManagement::SceneColor::ScaleByLinear(Color::EffectLight(blendedColor), medium.transmittance));
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
		blendedColor = lerp(1.0.xxx, lightColor, medium.transmittance);
#		else
		blendedColor = Color::EffectLightToGamma(ColorManagement::SceneColor::ScaleAndAddLinear(Color::EffectLight(lightColor), medium.transmittance, medium.luminance));
#		endif
		// The shared medium replaces the vanilla fog fade.
		fogMul.xyz = 1.0;
	} else
#	endif
	{
#	if defined(DEFERRED) && defined(MEMBRANE) && !defined(ADDBLEND)
		// ISSAOComposite fogs deferred output only while PostWaterComposite is off; fogging each overlapping
		// membrane on top of it compounds the fog into bright streaks.
		const bool applyFog = SharedData::PostWaterComposite != 0;
		if (!applyFog)
			fogMul.xyz = 1.0;
#	else
		const bool applyFog = true;
#	endif
#	if !defined(MOTIONVECTORS_NORMALS)
		if (applyFog) {
			float fogFactor = Color::FogAlpha(input.FogParam.w);
			float3 fogColor = Color::Fog(input.FogParam.xyz);
#		if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, input.WorldPosition.xyz);
			}
#		endif
#		if defined(EXP_HEIGHT_FOG)
			float vanillaFogFactor = fogFactor;
			float3 vanillaFogColor = fogColor;
			float expFogFactor = 0;
			bool disableVanillaFog = false;
			if (SharedData::exponentialHeightFogSettings.enabled) {
				float4 exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(input.WorldPosition.xyz, SharedData::GetWorldEyePosition(eyeIndex), fogColor, float4(input.Position.xy * FrameBuffer::DynamicResolutionParams2.xy, input.Position.z, 1));
				expFogFactor = exponentialHeightFog.w;
				fogColor = exponentialHeightFog.xyz;
#			if !defined(ADDBLEND) && !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
				// Weather-matched fog changes radiance, not mountain-mist material coverage.
				if (SharedData::exponentialHeightFogSettings.useVanillaFogSettings == 0)
					alpha *= 1 - exponentialHeightFog.w;
#			endif
				disableVanillaFog = ExponentialHeightFog::ShouldDisableVanillaFog();
			}
			vanillaFogColor = Color::EffectLightToGamma(vanillaFogColor);
			if (disableVanillaFog) {
				vanillaFogColor = lightColor;
				vanillaFogFactor = 0;
			}
#		else
			fogColor = Color::EffectLightToGamma(fogColor);
#		endif
#		if defined(ADDBLEND)
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lightColor * (1 - vanillaFogFactor) * (1 - expFogFactor);
#			else
			blendedColor = lightColor * (1 - fogFactor);
#			endif
			blendedColor = ApplyAdditiveCurves(blendedColor, isFire, isLightSprite);
#		elif defined(MULTBLEND) || defined(MULTBLEND_DECAL)
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lerp(lightColor, 1.0.xxx, saturate(1.5 * vanillaFogFactor).xxx);
			blendedColor = lerp(blendedColor, 1.0.xxx, saturate(1.5 * expFogFactor).xxx);
#			else
			blendedColor = lerp(lightColor, 1.0.xxx, saturate(1.5 * fogFactor).xxx);
#			endif
#		else
#			if defined(EXP_HEIGHT_FOG)
			blendedColor = lerp(lightColor, vanillaFogColor, vanillaFogFactor.xxx);
			if (SharedData::exponentialHeightFogSettings.enabled) {
				float fogFade = ExponentialHeightFog::GetLinearVanillaFogFade(input.FogAlpha);
				blendedColor = Color::EffectLightToGamma(fogFade * lerp(Color::EffectLight(blendedColor), fogColor, expFogFactor.xxx));
				fogMul.xyz = 1.0.xxx;
			}
#			else
			blendedColor = lerp(lightColor, fogColor, fogFactor.xxx);
#			endif
#		endif
		}
#	elif defined(ADDBLEND)
		blendedColor = ApplyAdditiveCurves(lightColor, isFire, false);
#	else
		blendedColor = lightColor.xyz;
#	endif
	}

	// Hide vanilla aurora ribbons while the procedural aurora is on, even ones reloaded mid-frame
	[branch] if (SharedData::proceduralAuroraSettings.Enabled && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsAurora))
		discard;

#	if defined(ADDBLEND) || defined(MULTBLEND)
	[branch] if (isSkyStatic)
	{
#		if defined(ADDBLEND)
		blendedColor *= 1.0 - SharedData::csUtilitySettings.skyStaticTransparency;
#		else
		blendedColor = lerp(blendedColor, 1.0.xxx, SharedData::csUtilitySettings.skyStaticTransparency);
#		endif
	}
#	endif

	float4 finalColor = float4(blendedColor, alpha);
#	if defined(MULTBLEND_DECAL)
	finalColor.xyz *= alpha;
#	else
	finalColor *= composeMedium ? 1.0 : fogMul;
#	endif
#	if !defined(DEFERRED)
	const bool inReflection = Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection;
	const bool linearRenderTarget = ENABLE_LL &&
	                                inReflection &&
	                                !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget);
	[branch] if (linearRenderTarget)
	{
		float3 linearDiffuse = Color::SceneGammaToLinear(blendedColor);
#		if defined(MULTBLEND_DECAL)
		linearDiffuse *= alpha;
#		else
		linearDiffuse *= fogMul.xyz;
#		endif
		finalColor.xyz = linearDiffuse;
	}
#	endif
#	if defined(EFFECTS11) && defined(SKY_OBJECT)
	[branch] if (SharedData::enbSettings.Enable && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::IsAurora))
		finalColor.xyz = pow(max(finalColor.xyz, 0.0), SharedData::enbSettings.AuroraCurve) * SharedData::enbSettings.AuroraIntensity;
#	endif
	psout.Diffuse = finalColor;

#	if defined(LIGHTING) && defined(LIGHT_LIMIT_FIX) && defined(LLFDEBUG)
	if (SharedData::lightLimitFixSettings.EnableLightsVisualisation) {
		if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 0) {
			psout.Diffuse.xyz = Color::TurboColormap(0.0);
		} else if (SharedData::lightLimitFixSettings.LightsVisualisationMode == 1) {
			psout.Diffuse.xyz = Color::TurboColormap(0.0);
		} else {
			psout.Diffuse.xyz = Color::TurboColormap((float)numClusteredLights / MAX_CLUSTER_LIGHTS);
		}
	}
#	endif

#	if defined(DEFERRED) || !defined(MOTIONVECTORS_NORMALS)
	float3 auxiliaryColor = ENABLE_LL ? Color::SceneGammaToLinear(blendedColor) : blendedColor;
#		if defined(MULTBLEND_DECAL)
	auxiliaryColor *= alpha;
#		else
	auxiliaryColor *= fogMul.xyz;
#		endif
#	endif

#	if defined(DEFERRED)
#		if defined(MOTIONVECTORS_NORMALS)
#			if (defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
	float3 screenSpaceNormal = normalize(input.TBN0);
#			else
	float3 screenSpaceNormal = normalize(input.ScreenSpaceNormal);
#			endif
	psout.NormalGlossiness = float4(GBuffer::EncodeNormal(screenSpaceNormal), 0.0, psout.Diffuse.w);
	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition, eyeIndex);
	psout.MotionVectors = float4(screenMotionVector, 0.0, psout.Diffuse.w);
#		endif

#		if defined(MULTBLEND) || defined(MULTBLEND_DECAL)
	psout.Specular = float4(auxiliaryColor, finalColor.w);
	psout.Albedo = float4(auxiliaryColor, finalColor.w);
	psout.Reflectance = float4(auxiliaryColor, finalColor.w);
	psout.Masks = float4(Color::RGBToLuminance(auxiliaryColor).xxx, finalColor.w);
	// Masks2.x (1 - AO) and .y (neural category) take the multiplicative blend too: write what leaves each unchanged (1 under
	// src * dst, alpha under the decal's src * dst + dst * (1 - alpha)); a zero in y would clear the category.
#			if defined(MULTBLEND_DECAL)
	psout.Masks2 = float4(finalColor.w, finalColor.w, 0, finalColor.w);
#			else
	psout.Masks2 = float4(1, 1, 0, finalColor.w);
#			endif
#		else
	psout.Albedo = float4(auxiliaryColor * !(Permutation::VertexShaderDescriptor & Permutation::EffectFlags::SkyObject), finalColor.w);
	psout.Specular = float4(0, 0, 0, finalColor.w);
	psout.Reflectance = float4(0, 0, 0, finalColor.w);
	psout.Masks = float4(0, 0, 0, finalColor.w);
	psout.Masks2 = float4(0, NeuralRenderingCategory::Encode(NeuralRenderingCategory::None), 0, finalColor.w);
#		endif

#	elif defined(MOTIONVECTORS_NORMALS)
	float2 screenMotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition, eyeIndex);
	psout.MotionVectors = screenMotionVector;

#		if (defined(MEMBRANE) && defined(SKINNED) && defined(NORMALS))
	float3 screenSpaceNormal = normalize(input.TBN0);
#		else
	float3 screenSpaceNormal = normalize(input.ScreenSpaceNormal);
#		endif

	screenSpaceNormal.z = max(0.001, sqrt(8 + -8 * screenSpaceNormal.z));
	screenSpaceNormal.xy /= screenSpaceNormal.zz;
	psout.ScreenSpaceNormals.xy = screenSpaceNormal.xy + 0.5.xx;
	psout.ScreenSpaceNormals.zw = 0.0.xx;
#	else
	psout.Color2 = float4(auxiliaryColor, finalColor.w);
#	endif

#	if !defined(MULTBLEND) && !defined(MULTBLEND_DECAL)
	psout.Diffuse.rgb = PreExposure::EncodeScene(psout.Diffuse.rgb);
#		if defined(DEFERRED)
	psout.Specular.rgb = PreExposure::EncodeScene(psout.Specular.rgb);
#		elif !defined(MOTIONVECTORS_NORMALS)
	psout.Color2.rgb = PreExposure::EncodeScene(psout.Color2.rgb);
#		endif
#	endif
	return psout;
}
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT output = ShadeEffect(input, true);
#	if defined(IBL) && !defined(DEFERRED)
	output.ReflectionRadiance = output.Diffuse;
	[branch] if (Permutation::IsReflectionRadianceCapture() && ShadowSampling::HasDistantShadows())
		output.ReflectionRadiance = ShadeEffect(input, false).Diffuse;
#	endif
	return output;
}

#endif
