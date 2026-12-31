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
#	include "RealRain/Raindrop.hlsli"

namespace Raindrop
{
	static const float MinimumRadiusPixels = 1.0;   // Smaller drops widen to this and fade by the area they gained
	static const float ResolvedRadiusPixels = 3.0;  // Drops this wide show the scene behind them rather than the mean of their view
	// Share of the camera's velocity in the streaks, so running at the rain streaks it towards you. Below 1, because at
	// full share drops right in front of the camera smear into long bright streaks
	static const float CameraStreakShare = 0.33;

	/** @brief A drop's size and fall speed relative to the reference drop. */
	struct Variant
	{
		float radius;      ///< True radius in game units
		float speedScale;  ///< Fall speed relative to the reference drop, in steps of 1 / SpeedSteps
	};

	/** @brief Size and speed of the drop at seed (the position its four corners share), drawn by cross-section. */
	Variant GetVariant(float3 seed)
	{
		const float diameter = SampleVisibleDiameter(asuint(seed), MinimumDiameter, MaximumDiameter);
		Variant variant;
		variant.radius = 0.5e-3 * diameter / GAME_UNIT_TO_M;
		variant.speedScale = SpeedScale(diameter);
		return variant;
	}
}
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

	float3 dropOffset = 0.0;
#		if defined(RAIN) && defined(REAL_RAIN)
	// Each copy of the rain volume adds drops the engine leaves out, shifted by a fixed random offset. In VR a copy takes
	// one instance per eye, so both eyes see the same drops
#			if defined(VR)
	const uint dropCopy = input.InstanceID >> 1;
#			else
	const uint dropCopy = input.InstanceID;
#			endif
	if (SharedData::realRainSettings.Enable && RainDropCopy)
		dropOffset = ((Random::pcg3d(uint3(dropCopy + 1, 0x5241u, 0x494Eu)) >> 8) / 16777216.0) * fVars2.x;
	const Raindrop::Variant variant = Raindrop::GetVariant(input.Position.xyz + dropOffset);
	// Each drop falls at its own terminal velocity: replace the engine's vertical offset with this drop's share of the fall phase
	if (SharedData::realRainSettings.Enable) {
		dropOffset.z += variant.speedScale * SharedData::realRainSettings.FallPhase - RainEngineZOffset;
		// Wind drift beyond the engine's, plus gust push
		dropOffset.xy += SharedData::realRainSettings.GustPush.xy;
	}
#		endif
	float3 normalizedPosition = (fVars0.xyz + dropOffset + input.Position.xyz) / fVars2.xxx;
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
		// Physically sized drop, centered on the vanilla streak and stretched along its motion
		float2 corner = sign(input.TexCoord1.xy);
		// Streak along the measured motion once it exists; the engine's Velocity is a fixed vector
		const float4 dropVelocity = SharedData::realRainSettings.DropVelocity;
		const float2 relativeDrift = dropVelocity.xy + SharedData::realRainSettings.GustPush.zw - Raindrop::CameraStreakShare * SharedData::realRainSettings.CameraVelocity.xy;
		const float3 velocity = float3(relativeDrift, dropVelocity.z * variant.speedScale);
		float3 motion = dropVelocity.w > 0.0 ? velocity * Raindrop::ShutterTime * SharedData::realRainSettings.MotionStretch :
		                                       Velocity.xyz * abs(input.TexCoord1.y) * SharedData::realRainSettings.MotionStretch;
		// The streak trails behind the drop
		float4 center = msPosition - float4(motion * 0.5, 0);
		float4 leading = mul(WorldViewProj[eyeIndex], center + float4(motion * 0.5, 0));
		float4 trailing = mul(WorldViewProj[eyeIndex], center - float4(motion * 0.5, 0));
		float4 dropPosition = lerp(trailing, leading, corner.y * 0.5 + 0.5);

		float2 renderSize = any(RainRasterSize <= 0.0) ? SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy : RainRasterSize;
#			if defined(VR)
		renderSize.x *= 0.5;
#			endif
		const float dropRadius = variant.radius;
		float2 radiusClip = dropRadius * SharedData::realRainSettings.TextureRadiusScale * abs(float2(FrameBuffer::CameraProj[eyeIndex][0][0], FrameBuffer::CameraProj[eyeIndex][1][1]));
		float2 radiusPixels = radiusClip * renderSize * 0.5 / max(abs(dropPosition.w), EPSILON_DIVISION);
		float rasterScale = max(1.0, Raindrop::MinimumRadiusPixels / max(min(radiusPixels.x, radiusPixels.y), EPSILON_DIVISION));
		float2 motionPixels = (leading.xy / max(abs(leading.w), EPSILON_DIVISION) - trailing.xy / max(abs(trailing.w), EPSILON_DIVISION)) * renderSize * 0.5;

		// The drop covers its own area once per exposure, spread over its streak at the width the eye resolves. Drawn at
		// least a pixel wide with that coverage, times Rain Visibility (1 is physical)
		float radius = sqrt(radiusPixels.x * radiusPixels.y);
		float eyeRadius = max(radius, 0.25 * Raindrop::EyeAcuity * abs(FrameBuffer::CameraProj[eyeIndex][1][1]) * renderSize.y);
		float motionLength = length(motionPixels);
		float eyeArea = Math::PI * eyeRadius * eyeRadius + 2.0 * eyeRadius * motionLength;
		vsout.RaindropData.z = saturate(SharedData::realRainSettings.RainVisibility * Math::PI * radius * radius / max(eyeArea, EPSILON_DIVISION));
		vsout.RaindropData.w = smoothstep(Raindrop::MinimumRadiusPixels, Raindrop::ResolvedRadiusPixels, radius);

		vsout.Position = dropPosition;
		vsout.Position.xy += corner * radiusClip * rasterScale;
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
#	define SampColorSampler SampSourceTexture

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
#		include "Common/BRDF.hlsli"
#		include "Common/LightDisk.hlsli"
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#			if defined(EXP_HEIGHT_FOG)
#				include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#			endif
#			include "Common/ViewMedium.hlsli"
#		endif
#		include "RealRain/DropLight.hlsli"

namespace Raindrop
{
	static const float WaterF0 = 0.02;
	static const float Roughness = 0.3;              // Perceptual roughness of the drop's surface highlight
	static const float TransmissionExponent = 32.0;  // Tightness of the glow of a light seen through a drop
	static const float HalfVectorEpsilon = 1e-8;     // Keeps the half vector finite when the light is opposite the view
	static const float IOR = 1.333;

	/**
	 * @brief Direction a view ray leaves a water sphere after refracting in and out. A ray entering at impact parameter b
	 * (sine of the entry angle) turns 2 (thetaI - thetaT) towards the centre line, giving an inverted ~165 degree view:
	 * sky in the drop's lower half, ground in its upper half.
	 * @param V Direction to the camera.
	 * @param N Front surface normal.
	 * @param transmittance Share of the light the two interfaces let through.
	 */
	float3 BallLensDirection(float3 V, float3 N, out float transmittance)
	{
		const float3 lateral = N - dot(N, V) * V;  // From the centre line towards the entry point
		const float b = saturate(length(lateral));
		const float deviation = 2.0 * (asin(b) - asin(b / IOR));
		// Both interfaces have the same angles, so the Schlick loss applies twice
		const float fresnel = 0.02 + 0.98 * pow(1.0 - sqrt(1.0 - b * b), 5.0);
		transmittance = (1.0 - fresnel) * (1.0 - fresnel);
		const float3 axis = b > 1e-4 ? lateral / b : 0.0;
		return cos(deviation) * -V - sin(deviation) * axis;
	}
}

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

/** @brief What a light shades: an unlit particle that takes light as-is, or a raindrop surface. */
struct ParticleSurface
{
	bool isRaindrop;
	float3 normal;
	float3 view;
	float3 refractDir;  ///< View ray continued through the drop
};

/** @brief Light a particle sends toward the viewer from lightColor scaled by intensity, arriving along L (toward the light). */
float3 ShadeLight(ParticleSurface surface, float3 lightColor, float intensity, float3 L, float2 disk = float2(0.0, 1.0), float transmissionScale = 1.0)
{
#	if defined(REFRACTIVE_RAIN)
	if (surface.isRaindrop) {
		if (intensity <= 0.0)
			return 0.0;

		const float3 specularLight = LightDisk::SpecularDirection(surface.normal, surface.view, L, disk);
		float3 H = (surface.view + specularLight) * rsqrt(max(dot(surface.view + specularLight, surface.view + specularLight), Raindrop::HalfVectorEpsilon));
		float NdotL = saturate(dot(surface.normal, specularLight));
		float NdotV = saturate(dot(surface.normal, surface.view));
		float NdotH = saturate(dot(surface.normal, H));
		float VdotH = saturate(dot(surface.view, H));
		float3 specular = BRDF::D_GGX(Raindrop::Roughness, NdotH) * BRDF::Vis_SmithJointApprox(Raindrop::Roughness, NdotV, NdotL) *
		                  BRDF::F_Schlick(Raindrop::WaterF0, VdotH) * NdotL * LightDisk::GGXNormalization(Raindrop::Roughness, disk);

		// A light behind the drop is seen through it along the refracted view ray; normalized Phong lobe
		float transmissionLobe = LightDisk::PhongCosine(surface.refractDir, L, Raindrop::TransmissionExponent, disk) * (Raindrop::TransmissionExponent + 2.0) / Math::TAU;
		float3 transmission = transmissionLobe * (1.0 - BRDF::F_Schlick(Raindrop::WaterF0, NdotV)) * transmissionScale;

		return Color::IrradianceToLinear(lightColor) * intensity * (specular + transmission);
	}
#	endif
	return lightColor * intensity;
}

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
		[branch] if (DirectLighting::IsActive())
		{
			dirDetailedShadow = DirectLighting::SampleVolume(worldPositionWS).a;
			dirLightColor *= DirectLighting::SunTint(worldPositionWS);
		}
		else dirSoftShadow = VolumetricShadows::GetVSMShadow2D(positionWS, worldPositionWS, eyeIndex, dirDetailedShadow);
#	else
		dirDetailedShadow = DirectionalShadow::GetSceneDirectionalShadow(positionWS, worldPositionWS, eyeIndex, screenNoise, 1.0);
#	endif
	}

	// Exactly one of dirSoftShadow / dirDetailedShadow is < 1.0 (the two paths
	// above are mutually exclusive); the other stays at its default 1.0.
	shadow = dirSoftShadow * dirDetailedShadow;
	return dirLightColor;
}

/** @brief Adds the clustered point lights at positionWS, each shaded by ShadeLight, to lighting in light order. */
void AddPointLighting(float3 positionWS, uint eyeIndex, ParticleSurface surface, float scale, inout float3 lighting)
{
#	if defined(LIGHT_LIMIT_FIX)
	uint lightOffset, lightCount;
	[branch] if (scale > 0.0 && GetLightCluster(positionWS, eyeIndex, lightOffset, lightCount))
	{
		const float3 lampVisibility = DirectLighting::LampVisibility(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, lightCount != 0);
#		if defined(RAYTRACED_ILLUMINATION)
		if (!any(lampVisibility))
			return;
#		endif
		float3 pointLighting = 0.0;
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
			pointLighting += ShadeLight(surface, Color::PointLight(light.color.xyz, isPointLightLinear, light.lightFlags), intensity, lightDirection);
		}
		lighting += pointLighting * scale * lampVisibility;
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
		float alpha = saturate(raindropNormal.w * input.RaindropData.z * (1.0 - SharedData::realRainSettings.MotionTransparency));
		raindropNormal.y = 1.0 - raindropNormal.y;

		// Reconstruct camera-relative worldspace position (camera at origin).
		float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(screenPosition * SharedData::BufferDim.zw);
		uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);
		float4 posCS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, input.Position.z, 1.0);
		float4 posWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], posCS);
		posWS.xyz /= posWS.w;

		// Build worldspace TBN from screen-space derivatives. The billboard is camera-aligned,
		// so dPdx/dPdy lie in the billboard plane along screen X/Y.
		float3 T = normalize(ddx(posWS.xyz));
		float3 N = normalize(cross(T, -ddy(posWS.xyz)));
		float3 B = cross(N, T);
		float3x3 TBN = float3x3(T, B, N);

		float3 normalTS = normalize(raindropNormal.xyz * 2.0 - 1.0);
		float3 normalWS = normalize(mul(normalTS, TBN));

		// Antialias the edges of the drop's covered area, which the billboard now ends at
		float2 dropUV = (input.RaindropData.xy - SharedData::realRainSettings.TextureBounds.xy) /
		                (SharedData::realRainSettings.TextureBounds.zw - SharedData::realRainSettings.TextureBounds.xy);
		float2 edgeCoverage = saturate(min(dropUV, 1.0 - dropUV) / max(fwidth(dropUV), EPSILON_DIVISION));
		alpha *= edgeCoverage.x * edgeCoverage.y;
		// Near rain thickens in a gust and thins between them
		alpha = saturate(alpha * clamp(Raindrop::Gust(posWS.xyz, eyeIndex), 0.0, Raindrop::DropBurst));
		if (alpha <= 0.0)
			discard;

		if (frontFace)
			normalWS = -normalWS;

		float3 V = normalize(-posWS.xyz);
		float NdotV = saturate(dot(normalWS, V));
		float fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);

		float3 reflectDir = reflect(-V, normalWS);
		float ballTransmittance;
		float3 refractDir = Raindrop::BallLensDirection(V, normalWS, ballTransmittance);

		// Without Dynamic Cubemaps the drops reflect the weather's sky and ground, as they refract it below
#		if defined(DYNAMIC_CUBEMAPS)
		float3 reflectColor = ColorManagement::SceneToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(SampSourceTexture, reflectDir, 0).xyz);
#		else
		float3 reflectColor = Raindrop::BackgroundLight(reflectDir, SampSourceTexture, SharedData::realRainSettings.RainContrast);
#		endif
		// The env cubemap doesn't follow the weather, so the view through the drop is built from the weather's light: sky
		// through the haze, and ground at the distance a ray from eye height reaches it. Steep rays hit ground a few metres
		// away with almost no haze, which gives drops their dark band; shallow rays hit it far off and take the haze's light.
		const float contrast = SharedData::realRainSettings.RainContrast;
		float3 refractColor = Raindrop::BackgroundLight(refractDir, SampSourceTexture, contrast);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium backdrop = ViewMedium::SampleViewMedium(posWS.xyz, uv, eyeIndex, SampSourceTexture, true, true);
			const float backdropDistance = ViewAtmosphere::Enabled() ? ViewAtmosphere::Data[0].grids[2].depth.y : length(posWS.xyz);
			const float skyShare = smoothstep(-Raindrop::HorizonBlend, Raindrop::HorizonBlend, refractDir.z);
			const float3 skyBehind = Raindrop::BackgroundLight(Raindrop::Zenith, SampSourceTexture) * backdrop.transmittance + backdrop.luminance;
			// Haze taken as uniform along the backdrop ray: the ground ray gets its length's share of the transmittance and in-scatter
			const float groundShare = saturate(Raindrop::GroundViewHeight / (max(-refractDir.z, 0.01) * max(backdropDistance, 1.0)));
			const float3 groundTransmittance = exp2(log2(max(backdrop.transmittance, 1e-4)) * groundShare);
			const float3 groundHaze = saturate((1.0 - groundTransmittance) / max(1.0 - backdrop.transmittance, 1e-4));
			const float3 groundBehind = Raindrop::BackgroundLight(Raindrop::Nadir, SampSourceTexture) * groundTransmittance + backdrop.luminance * groundHaze;
			refractColor = max(lerp(groundBehind, skyBehind, Raindrop::ContrastShare(skyShare, contrast)), 0.0);
		}
#		endif
		// A drop wide enough to resolve shows the scene it refracts; a smaller one averages its whole view, as above
		[branch] if (RainSceneAvailable && input.RaindropData.w > 0.0)
		{
			const float4 scene = SampleRefractedScene(posWS.xyz, refractDir, uv, screenPosition, input.Position.z, eyeIndex);
			refractColor = lerp(refractColor, scene.rgb, scene.a * input.RaindropData.w);
		}

		// The env cubemap only carries faint bounce light, so lights are shaded on the drop directly
		ParticleSurface drop = { true, normalWS, V, refractDir };
		// Sun reflection only, no transmission: the cloud shadow volume is too soft to block the sun's glow through drops under overcast
		float dirShadow;
		float3 dirLightColor = GetDirLightColor(posWS.xyz, screenPosition, eyeIndex, dirShadow);
		float3 directLighting = ShadeLight(drop, dirLightColor, dirShadow, SharedData::DirLightDirection.xyz, LightDisk::DirectionalSource(), 0.0);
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
			directLighting += ShadeLight(drop, ColorManagement::LinearToScene(Lightning::IncidentFrom(emitter, lightningPosition)), 1.0, lightningDirection);
		}
#		endif
		// Lamps and fires from the rain's own light list, as the shells take them, so drops are lit without Light Limit Fix
		const uint lightCount = min(SharedData::realRainSettings.LightCount, Raindrop::MaxLights);
		[loop] for (uint lightIndex = 0; lightIndex < lightCount; ++lightIndex)
		{
			const Raindrop::DropLightSource light = Raindrop::GetLight(lightIndex, eyeIndex);
			const float3 toLight = light.position - posWS.xyz;
			const float distanceSq = dot(toLight, toLight);
			directLighting += ShadeLight(drop, ColorManagement::LinearToScene(light.color), Raindrop::DropAttenuation(light, distanceSq) * pointLightingScale, toLight * rsqrt(max(distanceSq, 1e-6)));
		}

		psout.Color.xyz = ColorManagement::LinearToScene(refractColor * ballTransmittance + reflectColor * fresnel + directLighting);
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		// Rain draws after the view medium composite, so apply the fog and cloud in front of each drop, as Effect.hlsl does
		if (SharedData::PostWaterComposite && (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) &&
			!(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection)) {
			const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(posWS.xyz, uv, eyeIndex, SampSourceTexture);
			psout.Color.xyz = ColorManagement::SceneColor::ScaleAndAddLinear(psout.Color.xyz, medium.transmittance, medium.luminance);
		}
#		endif
		psout.Color.w = alpha;
		psout.Normal = float4(0, 1, 0, alpha);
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

	const ParticleSurface unlit = (ParticleSurface)0;
	propertyColor += dirLightColor;
	propertyColor += ambientColor;
	AddPointLighting(positionWS.xyz, eyeIndex, unlit, 1.0, propertyColor);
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
