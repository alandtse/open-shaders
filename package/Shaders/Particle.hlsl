// SPDX-License-Identifier: MIT AND (LicenseRef-GPL-3.0-with-Modding-Exception WITH GPL-3.0-linking-source-exception)
// Original code Copyright (c) 2022 Ilya Perapechka (MIT), modifications GPL-3.0 with Modding Exception (see EXCEPTIONS.md)

#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"

#if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
cbuffer RainDrawData : register(b7)
{
	float2 RainSourceScale;
	float2 RainRasterSize;
	uint RainTestDepth;
	uint RainSceneAvailable;
	uint RainDropCopy;  // 1 while RealRain::DrawDropCopies draws
	float RainEngineZOffset;
};

float2 GetRainProjectionJitter(uint eyeIndex)
{
	float4 probe = mul(FrameBuffer::CameraProj[eyeIndex], float4(0, 0, 1, 0));
	float4 stableProbe = mul(FrameBuffer::CameraProjUnjittered[eyeIndex], float4(0, 0, 1, 0));
	return probe.xy / probe.w - stableProbe.xy / stableProbe.w;
}
#endif

#if defined(PHYSICAL_SKY) && defined(RAIN)
#	include "Common/ColorManagement.hlsli"
#	include "PhysicalSky/Lightning.hlsli"
#endif

#if !defined(DYNAMIC_CUBEMAPS) && defined(IBL)
#	undef IBL
#endif

#if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
#	define REFRACTIVE_RAIN
#	if defined(VSHADER)
#		include "RealRain/NearDrop.hlsli"
#	endif
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 Position: POSITION0;
#	if !defined(ENVCUBE)
	float4 Normal: NORMAL0;
#	endif
	float4 TexCoord0: TEXCOORD0;
#	if defined(ENVCUBE)
	float4
#	else
	int4
#	endif
		TexCoord1: TEXCOORD1;
#	if defined(VR) || defined(REFRACTIVE_RAIN)
	uint InstanceID: SV_INSTANCEID;
#	endif
};
#endif

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float4 Color: COLOR0;
	float2 TexCoord0: TEXCOORD0;
#if defined(ENVCUBE)
	float4 PrecipitationOcclusionTexCoord: TEXCOORD1;
#endif
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;  // o11
	float CullDistance: SV_CullDistance0;  // p11
	uint EyeIndex: EYEIDX0;
#endif  // VR
#if defined(REFRACTIVE_RAIN)
	float4 RaindropData: TEXCOORD2;  // xy: raindrop texture UV, z: coverage after widening and spreading over the streak, w: share of the refracted scene it resolves
#endif
};

#ifdef VSHADER
cbuffer PerTechnique : register(b0)
{
	float2 ScaleAdjust : packoffset(c0);
};

cbuffer PerGeometry : register(b2)
{
#	if !defined(VR)
	row_major float4x4 WorldViewProj[1];  // 0
	row_major float4x4 WorldView[1];      // 4
#	else
	row_major float4x4 WorldViewProj[2];  // 0
	row_major float4x4 WorldView[2];      // 8
#	endif
#	if defined(ENVCUBE)
	row_major float4x4 PrecipitationOcclusionWorldViewProj;  // 8, 16
#	endif
	float4 fVars0;        // 8, 16 ENVCUBE 12, 20
	float4 fVars1;        // 9, 17 ENVCUBE 13, 21
	float4 fVars2;        // 10, 18 ENVCUBE 14, 22
	float4 fVars3;        // 11, 19 ENVCUBE 15, 23
	float4 fVars4;        // 12, 20 ENVCUBE 16, 24
	float4 Color1;        // 13, 21 ENVCUBE 17, 25
	float4 Color2;        // 14, 22 ENVCUBE 18, 26
	float4 Color3;        // 15, 23 ENVCUBE 19, 27
	float4 Velocity;      // 16, 24 ENVCUBE 20, 28
	float4 Acceleration;  // 17, 25 ENVCUBE 21, 29
	float4 Wind;          // 18, 26 ENVCUBE 22, 30
}

float2x2 GetRotationMatrix(float angle)
{
	float sine, cosine;
	sincos(angle, sine, cosine);

	return float2x2(float2(cosine, -sine), float2(sine, cosine));
}

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	uint eyeIndex = Stereo::GetEyeIndexVS(
#	if defined(VR)
		input.InstanceID
#	endif
	);

#	if defined(ENVCUBE)
#		if defined(RAIN)
	float2 positionOffset = input.TexCoord1.xy;
#		else
	float2x2 rotationMatrix = GetRotationMatrix(fVars0.w);
	float2 positionOffset = mul(rotationMatrix, input.TexCoord1.xy) * ScaleAdjust + mul(rotationMatrix, input.TexCoord1.zw);
#		endif

	float3 volumeOffset = fVars0.xyz;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Each copy of the rain volume adds drops the engine leaves out, shifted by a fixed random offset. In VR a copy takes
	// one instance per eye, so both eyes see the same drops
#			if defined(VR)
	const uint dropCopy = input.InstanceID >> 1;
#			else
	const uint dropCopy = input.InstanceID;
#			endif
	float3 copyOffset = 0.0;
	if (SharedData::realRainSettings.Enable && RainDropCopy)
		copyOffset = ((Random::pcg3d(uint3(dropCopy + 1, 0x5241u, 0x494Eu)) >> 8) / 16777216.0) * fVars2.x;
	const Raindrop::Variant variant = Raindrop::GetVariant(input.Position.xyz + copyOffset);
	if (SharedData::realRainSettings.Enable)
		volumeOffset = Raindrop::GetVolumeOffset(variant, fVars0.xyz, RainEngineZOffset) + copyOffset;
#		endif
	float3 normalizedPosition = (volumeOffset + input.Position.xyz) / fVars2.xxx;
	bool plainWrap = false;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Plain wrap: the fall phase runs negative, and the engine's mirrored wrap would put those drops under the ground
	plainWrap = SharedData::realRainSettings.Enable;
#		endif
	if (plainWrap)
		normalizedPosition = frac(normalizedPosition);
	else
		normalizedPosition = normalizedPosition >= -normalizedPosition ? frac(abs(normalizedPosition)) :
		                                                                 -frac(abs(normalizedPosition));

	float4 msPosition;
	msPosition.xyz = normalizedPosition * fVars2.xxx + (-(fVars2.x * 0.5).xxx + fVars1.xyz);
	msPosition.w = 1;

#		if defined(REFRACTIVE_RAIN)
	vsout.RaindropData.zw = float2(1.0, 0.0);
	if (SharedData::realRainSettings.Enable) {
		float2 renderSize = any(RainRasterSize <= 0.0) ? SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy : RainRasterSize;
#			if defined(VR)
		renderSize.x *= 0.5;
#			endif
		vsout.Position = Raindrop::PlaceDrop(variant, msPosition, sign(input.TexCoord1.xy), WorldViewProj[eyeIndex], Velocity.xyz * abs(input.TexCoord1.y), renderSize, eyeIndex, vsout.RaindropData.z, vsout.RaindropData.w);
	} else
#		endif
	{
		float4 viewPosition = mul(WorldViewProj[eyeIndex], msPosition);
#		if defined(RAIN)
		float4 adjustedMsPosition = msPosition - float4(Velocity.xyz, 0);
		float positionBlendParam = 0.5 * (1 + input.TexCoord1.y);
		float4 adjustedViewPosition = mul(WorldViewProj[eyeIndex], adjustedMsPosition);
		float4 finalViewPosition = lerp(adjustedViewPosition, viewPosition, positionBlendParam);
#		else
		float4 finalViewPosition = viewPosition;
#		endif
		vsout.Position.xy = positionOffset + finalViewPosition.xy;
		vsout.Position.zw = finalViewPosition.zw;
	}
	vsout.Color.xyz = 1.0.xxx;
	vsout.Color.w = fVars1.w;

	vsout.TexCoord0.xy = input.TexCoord0.xy;

	float4 precipitationOcclusionTexCoord = mul(PrecipitationOcclusionWorldViewProj, msPosition);
	precipitationOcclusionTexCoord.y = -precipitationOcclusionTexCoord.y;
	vsout.PrecipitationOcclusionTexCoord = precipitationOcclusionTexCoord;
#	else
	float tmp2 = input.Normal.w * input.Position.w;
	float tmp1 = tmp2 / fVars0.y;

	float uvScale1, uvScale2, tmp3, tmp4;
	if (tmp1 > fVars2.w) {
		uvScale1 = fVars2.y;
		uvScale2 = 0;
		tmp3 = fVars2.w;
		tmp4 = 1;
	} else if (tmp1 > fVars2.z) {
		uvScale1 = fVars2.x;
		uvScale2 = fVars2.y;
		tmp3 = fVars2.z;
		tmp4 = fVars2.w;
	} else {
		uvScale1 = 0;
		uvScale2 = fVars2.x;
		tmp3 = 0;
		tmp4 = fVars2.z;
	}
	float uvScaleParam = (tmp1 - tmp3) / (tmp4 - tmp3);
	float uvScale = lerp(uvScale1, uvScale2, uvScaleParam);

	vsout.TexCoord0.xy = fVars4.xy * input.TexCoord1.xy;

	float2 uv1 = (input.TexCoord1.zw * 2.0.xx - 1.0.xx) * uvScale;
	float uvAngle = input.TexCoord0.y * input.Position.w + input.TexCoord0.x;
	float2x2 rotationMatrix = GetRotationMatrix(uvAngle);
	float2 positionOffset = mul(rotationMatrix, uv1);

	float4 msPosition;
	msPosition.xyz = -fVars3.xyz +
	                 (((input.Normal.xyz * fVars0.www + Acceleration.xyz) * (tmp2 * tmp2)) * 0.5 +
						 (((fVars0.zzz * input.Normal.xyz) * input.TexCoord0.zzz +
							  (normalize(-Wind.xyz + input.Position.xyz) * Wind.www + Velocity.xyz)) *
								 tmp2 +
							 input.Position.xyz));
	msPosition.w = 1;

	float4 viewPosition = mul(WorldViewProj[eyeIndex], msPosition);
	vsout.Position.xy = positionOffset * ScaleAdjust + viewPosition.xy;
	vsout.Position.zw = viewPosition.zw;

	float4 color1, color2;
	float colorTmp1, colorTmp2;
	if (tmp1 > fVars1.z) {
		color1 = Color3.xyzw;
		color2 = float4(Color3.xyz, 0);
		colorTmp1 = fVars1.z;
		colorTmp2 = 1;
	} else if (tmp1 > fVars1.y) {
		color1 = Color2.xyzw;
		color2 = Color3.xyzw;
		colorTmp1 = fVars1.y;
		colorTmp2 = fVars1.z;
	} else if (tmp1 > fVars1.x) {
		color1 = Color1.xyzw;
		color2 = Color2.xyzw;
		colorTmp1 = fVars1.x;
		colorTmp2 = fVars1.y;
	} else {
		color1 = float4(Color1.xyz, 0);
		color2 = Color1.xyzw;
		colorTmp1 = 0;
		colorTmp2 = fVars1.x;
	}
	float colorParam = (tmp1 - colorTmp1) / (colorTmp2 - colorTmp1);
	float4 color = lerp(color1, color2, colorParam);

	vsout.Color.w = fVars3.w * color.w;
	vsout.Color.xyz = color.xyz;
#	endif

#	if defined(REFRACTIVE_RAIN)
	// Corner offsets are +-particle size; their sign picks the corner of the drop's covered area in the raindrop texture, so one drop fills each particle
	vsout.RaindropData.xy = lerp(SharedData::realRainSettings.TextureBounds.xy, SharedData::realRainSettings.TextureBounds.zw, step(0, input.TexCoord1.xy));
#	endif
#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
	if (RainTestDepth)
		vsout.Position.xy -= GetRainProjectionJitter(eyeIndex) * vsout.Position.w;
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

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

#ifdef PSHADER

SamplerState SampSourceTexture : register(s0);
#	if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
SamplerState SampGrayscaleTexture : register(s1);
#	endif
#	if defined(ENVCUBE)
SamplerState SampPrecipitationOcclusionTexture : register(s2);
SamplerState SampUnderwaterMask : register(s3);
#	endif

Texture2D<float4> TexSourceTexture : register(t0);
#	if defined(GRAYSCALE_TO_COLOR) || defined(GRAYSCALE_TO_ALPHA)
Texture2D<float4> TexGrayscaleTexture : register(t1);
#	endif
#	if defined(ENVCUBE)
Texture2D<float4> TexPrecipitationOcclusionTexture : register(t2);
Texture2D<float4> TexUnderwaterMask : register(t3);
#	endif
#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
Texture2D<float4> TexRaindropNormals : register(t80);
Texture2D<float4> TexRainScene : register(t81);
Texture2D<float> TexRainDepth : register(t82);
#	endif

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};

#	define LinearSampler SampSourceTexture

#	include "Common/ShadowSampling.hlsli"
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
#		include "LightLimitFix/LightLimitFix.hlsli"
#	endif

#	include "Common/DirectionalShadow.hlsli"

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(DYNAMIC_CUBEMAPS)
#		define SampColorSampler SampSourceTexture
#		include "DynamicCubemaps/DynamicCubemaps.hlsli"
#	endif

#	if defined(LIGHT_LIMIT_FIX)
static const float ParticleLightDirectionEpsilon = 1e-5;
static const float ParticleLightIntensityCutoff = 1e-5;

bool GetLightCluster(float3 positionWS, uint eyeIndex, out uint lightOffset, out uint lightCount)
{
	lightOffset = 0;
	lightCount = 0;

	float3 viewPosition = FrameBuffer::WorldToView(positionWS, true, eyeIndex);
	uint clusterIndex = 0;
	if (!LightLimitFix::GetClusterIndex(FrameBuffer::ViewToUV(viewPosition, true, eyeIndex), viewPosition.z, positionWS, eyeIndex, clusterIndex))
		return false;

	const LightLimitFix::LightGrid clusterGrid = LightLimitFix::GetLightGrid(clusterIndex);
	lightOffset = clusterGrid.offset;
	lightCount = clusterGrid.lightCount;
	return true;
}

float GetPointLightIntensity(LightLimitFix::Light light, float3 positionWS, uint eyeIndex, out float3 lightDirection)
{
	lightDirection = light.positionWS[eyeIndex].xyz - positionWS;
	float lightDist = length(lightDirection);
	lightDirection /= max(lightDist, ParticleLightDirectionEpsilon);

	float intensity = LightLimitFix::GetAttenuation(lightDist, light, lightDirection);
	intensity *= light.fade;
	if (intensity < ParticleLightIntensityCutoff)
		return 0.0;

#		if !defined(NATIVE_LLF)
	[branch] if ((light.lightFlags & LightLimitFix::LightFlags::Shadow) && light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots)
	{
		bool shadowCoverage;
		float3 worldPositionWS = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		intensity *= LightLimitFix::GetShadowLightShadow(light.shadowMapIndex, worldPositionWS, float2x2(1, 0, 0, 1), 8u, sqrt(light.sizeBias), shadowCoverage);
	}
#		endif

	return intensity;
}
#	endif

#	if defined(REFRACTIVE_RAIN)
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#			if defined(EXP_HEIGHT_FOG)
#				include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#			endif
#			include "Common/ViewMedium.hlsli"
#		endif
#		include "RealRain/NearDrop.hlsli"

/**
 * @brief The scene a drop at positionWS refracts along refractDir, from the copy taken before the rain.
 * @param uv Mono UV of the drop in its eye; screenPosition its scene pixel.
 * @return rgb: linear radiance; a: 1, or 0 when the ray leaves the screen.
 */
float4 SampleRefractedScene(float3 positionWS, float3 refractDir, float2 uv, float2 screenPosition, float rasterDepth, uint eyeIndex)
{
	const float3 positionVS = FrameBuffer::WorldToView(positionWS, true, eyeIndex);
	const float3 refractVS = FrameBuffer::WorldToView(refractDir, false, eyeIndex);
	const float rayDistance = max(SharedData::GetScreenDepth(uv, eyeIndex) - positionVS.z, 0.0) / max(refractVS.z, EPSILON_DIVISION);
	const float2 refractedUV = FrameBuffer::ViewToUV(positionVS + refractVS * rayDistance, true, eyeIndex);
	const bool onScreen = refractVS.z > 0.0 && !FrameBuffer::IsOutsideFrame(refractedUV);
	float2 sampleUV = SharedData::ConvertUVToSampleUV(onScreen ? refractedUV : uv, eyeIndex);
	// Something in front of the drop can't be seen through it
	if (FrameBuffer::IsNearerDepth(SharedData::DepthTexture.Load(int3(sampleUV * SharedData::BufferDim.xy, 0)).x, rasterDepth))
		sampleUV = screenPosition * SharedData::BufferDim.zw;
	float3 scene = TexRainScene.SampleLevel(SampSourceTexture, sampleUV, 0).rgb;
	if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
		scene = Color::SceneGammaToLinear(scene);
	return float4(ColorManagement::SceneToLinear(scene), onScreen ? 1.0 : 0.0);
}
#	endif

/** @brief Sun color at positionWS after the world shadow; shadow is the directional and cloud shadow term still to apply. */
float3 GetDirLightColor(float3 positionWS, float2 screenPosition, uint eyeIndex, out float shadow)
{
	float screenNoise = Random::InterleavedGradientNoise(Stereo::EyeStableNoiseCoord(screenPosition, SharedData::BufferDim.xy), SharedData::FrameCount);

	float3 worldPositionWS = positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;

	float dirSoftShadow = 1.0;
	float dirDetailedShadow = 1.0;

	float3 dirLightColor = Color::GamutTransform(SharedData::DirLightColor.xyz);
	dirLightColor = Color::AdjustUtilityColor(dirLightColor, SharedData::csUtilitySettings.directionalLightColor);
	if (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld)
		dirLightColor *= ShadowSampling::GetWorldShadow(positionWS, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, eyeIndex);
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
		dirLightColor *= PhysSky::GetDirlightTransmittance(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, LinearSampler, true);
#	endif

	// HasDirectionalShadows() admits Interior Sun cells to the directional shadow
	// sampling path (matching Lighting.hlsl).
	if (ShadowSampling::HasDirectionalShadows()) {
		// Use the cheaper VSM shadows if available; otherwise route through the
		// shared SLF-vs-vanilla helper (LLF cascades under SLF, else lit).
#	if defined(VOLUMETRIC_SHADOWS)
		dirSoftShadow = VolumetricShadows::GetVSMShadow2D(positionWS, worldPositionWS, eyeIndex, dirDetailedShadow);
#	else
		dirDetailedShadow = DirectionalShadow::GetSceneDirectionalShadow(positionWS, worldPositionWS, eyeIndex, screenNoise, 1.0);
#	endif
	}

	// Exactly one of dirSoftShadow / dirDetailedShadow is < 1.0 (the two paths
	// above are mutually exclusive); the other stays at its default 1.0.
	shadow = dirSoftShadow * dirDetailedShadow;
	return dirLightColor;
}

/** @brief Adds the clustered point lights at positionWS to lighting in light order. */
void AddPointLighting(float3 positionWS, uint eyeIndex, inout float3 lighting)
{
#	if defined(LIGHT_LIMIT_FIX)
	uint lightOffset, lightCount;
	[branch] if (GetLightCluster(positionWS, eyeIndex, lightOffset, lightCount))
	{
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			LightLimitFix::Light light = LightLimitFix::LoadClusterLight(LightLimitFix::GetLightIndex(lightOffset + i), eyeIndex);
#		if defined(PHYSICAL_SKY) && defined(RAIN)
			// Rain uses the luminous cloud's finite solid angle below.
			if (light.lightFlags & LightLimitFix::LightFlags::Lightning)
				continue;
#		endif
#		if !defined(NATIVE_LLF)
			if (LightLimitFix::IsLightIgnored(light))
#		else
			if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
#		endif
				continue;

			float3 lightDirection;
			float intensity = GetPointLightIntensity(light, positionWS, eyeIndex, lightDirection);
			const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
			lighting += Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags) * intensity;
		}
	}
#	endif
}

PS_OUTPUT main(PS_INPUT input, bool frontFace : SV_IsFrontFace)
{
	PS_OUTPUT psout;

#	if !defined(VR)
	uint eyeIndex = 0;
#	else
	uint eyeIndex = input.EyeIndex;
#	endif  // !VR
	float2 screenPosition = input.Position.xy;
#	if defined(ENVCUBE) && defined(RAIN) && defined(REAL_RAIN)
	screenPosition *= any(RainRasterSize <= 0.0) ? 1.0 : RainSourceScale;
	if (RainTestDepth) {
		float2 eyeSize = RainRasterSize * RainSourceScale;
#		if defined(VR)
		eyeSize.x *= 0.5;
#		endif
		screenPosition += GetRainProjectionJitter(eyeIndex) * float2(1, -1) * eyeSize * 0.5;
	}
	if (RainTestDepth && FrameBuffer::IsNearerDepth(TexRainDepth.Load(int3(screenPosition, 0)), input.Position.z))
		discard;
#	endif

#	if defined(ENVCUBE)
	float2 precipitationOcclusionUV = (input.PrecipitationOcclusionTexCoord.xy * 0.5 + 0.5) * TextureSize.x;
#		ifdef VR
	precipitationOcclusionUV *= FrameBuffer::DynamicResolutionParams1.x;  // only difference in VR
#		endif
	float precipitationOcclusion = -input.PrecipitationOcclusionTexCoord.z + TexPrecipitationOcclusionTexture.Load(float3(precipitationOcclusionUV, 0)).x;
	float2 underwaterMaskUv = TextureSize.yz * screenPosition;
	float underwaterMask = TexUnderwaterMask.Sample(SampUnderwaterMask, underwaterMaskUv).x;
	if (precipitationOcclusion - underwaterMask < 0) {
		discard;
	}
#	endif

#	if defined(REFRACTIVE_RAIN)
	if (SharedData::realRainSettings.Enable) {
		float4 raindropNormal = TexRaindropNormals.Sample(SampSourceTexture, input.RaindropData.xy);
		// Reconstruct camera-relative worldspace position (camera at origin).
		float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(screenPosition * SharedData::BufferDim.zw);
		uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);
		float4 posCS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, input.Position.z, 1.0);
		float4 posWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], posCS);
		posWS.xyz /= posWS.w;

		const Raindrop::NearDrop drop = Raindrop::GetNearDrop(raindropNormal, input.RaindropData.xyz, posWS.xyz, frontFace, eyeIndex);

		// Without Dynamic Cubemaps the drops reflect the weather's sky and ground, as they refract it below
#		if defined(DYNAMIC_CUBEMAPS)
		float3 reflectColor = ColorManagement::SceneToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(SampSourceTexture, drop.reflectDir, 0).xyz);
#		else
		float3 reflectColor = Raindrop::BackgroundLight(drop.reflectDir, SampSourceTexture, SharedData::realRainSettings.RainContrast);
#		endif
		// The env cubemap doesn't follow the weather, so the view through the drop is built from the weather's light: sky
		// through the haze, and ground at the distance a ray from eye height reaches it. Steep rays hit ground a few metres
		// away with almost no haze, which gives drops their dark band; shallow rays hit it far off and take the haze's light.
		const float contrast = SharedData::realRainSettings.RainContrast;
		float3 refractColor = Raindrop::BackgroundLight(drop.refractDir, SampSourceTexture, contrast);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium backdrop = ViewMedium::SampleViewMedium(posWS.xyz, uv, eyeIndex, SampSourceTexture, true, true);
			const float backdropDistance = ViewAtmosphere::Enabled() ? ViewAtmosphere::Data[0].grids[2].depth.y : length(posWS.xyz);
			const float skyShare = smoothstep(-Raindrop::HorizonBlend, Raindrop::HorizonBlend, drop.refractDir.z);
			const float3 skyBehind = Raindrop::BackgroundLight(Raindrop::Zenith, SampSourceTexture) * backdrop.transmittance + backdrop.luminance;
			// Haze taken as uniform along the backdrop ray: the ground ray gets its length's share of the transmittance and in-scatter
			const float groundShare = saturate(Raindrop::GroundViewHeight / (max(-drop.refractDir.z, 0.01) * max(backdropDistance, 1.0)));
			const float3 groundTransmittance = exp2(log2(max(backdrop.transmittance, 1e-4)) * groundShare);
			const float3 groundHaze = saturate((1.0 - groundTransmittance) / max(1.0 - backdrop.transmittance, 1e-4));
			const float3 groundBehind = Raindrop::BackgroundLight(Raindrop::Nadir, SampSourceTexture) * groundTransmittance + backdrop.luminance * groundHaze;
			refractColor = max(lerp(groundBehind, skyBehind, Raindrop::ContrastShare(skyShare, contrast)), 0.0);
		}
#		endif
		// A drop wide enough to resolve shows the scene it refracts; a smaller one averages its whole view, as above
		[branch] if (RainSceneAvailable && input.RaindropData.w > 0.0)
		{
			const float4 scene = SampleRefractedScene(posWS.xyz, drop.refractDir, uv, screenPosition, input.Position.z, eyeIndex);
			refractColor = lerp(refractColor, scene.rgb, scene.a * input.RaindropData.w);
		}

		// The env cubemap only carries faint bounce light, so lights are shaded on the drop directly
		// Sun reflection only, no transmission: the cloud shadow volume is too soft to block the sun's glow through drops under overcast
		float dirShadow;
		float3 dirLightColor = GetDirLightColor(posWS.xyz, screenPosition, eyeIndex, dirShadow);
		float3 directLighting = Raindrop::ShadeDrop(drop, ColorManagement::SceneToLinear(dirLightColor) * dirShadow, SharedData::DirLightDirection.xyz, LightDisk::DirectionalSource(), 0.0);
#		if defined(EFFECTS11)
		float pointLightingScale = SharedData::enbSettings.EnableParticle ? SharedData::enbSettings.ParticlePointLightingInfluence : 1.0;
#		else
		float pointLightingScale = 1.0;
#		endif
#		if defined(PHYSICAL_SKY) && defined(RAIN)
		const float3 lightningPosition = posWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		[unroll] for (uint emitter = 0u; emitter < 2u; ++emitter)
		{
			const float3 lightningDirection = normalize(Lightning::Emitter(emitter).xyz - lightningPosition);
			directLighting += Raindrop::ShadeDrop(drop, Lightning::IncidentFrom(emitter, lightningPosition), lightningDirection);
		}
#		endif
		directLighting += Raindrop::ListedLighting(drop, posWS.xyz, eyeIndex) * pointLightingScale;

		psout.Color.xyz = ColorManagement::LinearToScene(refractColor * drop.transmittance + reflectColor * drop.fresnel + directLighting);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		// Rain draws after the view medium composite, so apply the fog and cloud in front of each drop, as Effect.hlsl does
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(posWS.xyz, uv, eyeIndex, SampSourceTexture);
			psout.Color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(psout.Color.xyz, medium.transmittance, medium.luminance);
		}
#		endif
		psout.Color.w = drop.alpha;
		psout.Normal = float4(0, 1, 0, drop.alpha);
		if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
			psout.Color.xyz = Color::SceneLinearToGamma(psout.Color.xyz);
		psout.Color.rgb = PreExposure::EncodeScene(psout.Color.rgb);
		return psout;
	}
#	endif

	float4 sourceColor = TexSourceTexture.Sample(SampSourceTexture, input.TexCoord0);
	float4 baseColor = input.Color * sourceColor;
#	if defined(GRAYSCALE_TO_COLOR)
	float3 grayScaleColor =
		TexGrayscaleTexture.Sample(SampGrayscaleTexture, float2(sourceColor.y, input.Color.x)).xyz;
	baseColor.xyz = Color::TextureToWorking(grayScaleColor);
#	else
	baseColor.xyz = Color::EnbColorPow(Color::TextureToWorking(sourceColor.xyz, input.Color.xyz));
#	endif
#	if defined(GRAYSCALE_TO_ALPHA)
	float grayScaleAlpha =
		TexGrayscaleTexture.Sample(SampGrayscaleTexture, float2(sourceColor.w, input.Color.w)).w;
	baseColor.w = grayScaleAlpha;
#	endif

#	if defined(ENVCUBE)
	float3 propertyColor = 0.0;

	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(screenPosition * SharedData::BufferDim.zw);
	uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);

	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, input.Position.z, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	float dirShadow;
	float3 dirLightColor = GetDirLightColor(positionWS.xyz, screenPosition, eyeIndex, dirShadow);
	dirLightColor *= dirShadow;
#		if defined(PHYSICAL_SKY) && defined(RAIN)
	dirLightColor = ColorManagement::SceneColor::ScaleAndAddLinear(dirLightColor, 1.0, Lightning::Incident(positionWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz) * (1.0 / 3.14159265));
#		endif
	float3 ambientColor = Color::Ambient(max(0, SharedData::GetAmbient(float3(0, 0, 1))));
#		if defined(IBL)
	if (SharedData::iblSettings.EnableIBL) {
		ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, float3(0, 0, -1), positionWS.xyz);
	}
#		endif

	propertyColor += dirLightColor;
	propertyColor += ambientColor;
	AddPointLighting(positionWS.xyz, eyeIndex, propertyColor);
#	else
	float3 propertyColor = ColorScale;
#	endif

	psout.Color.xyz = propertyColor * baseColor.xyz;
	psout.Color.w = baseColor.w;
	psout.Normal.w = baseColor.w;
	psout.Normal.xyz = float3(0, 1, 0);
	if (ENABLE_LL && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget))
		psout.Color.xyz = Color::SceneLinearToGamma(psout.Color.xyz);

	psout.Color.rgb = PreExposure::EncodeScene(psout.Color.rgb);
	return psout;
}
#endif
