#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/Permutation.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/ReverseZ.hlsli"
#include "Common/SharedData.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
SamplerState sourceSampler : register(s0);
SamplerState SAOSampler : register(s1);
SamplerState depthSampler : register(s2);
SamplerState NormalsSSRMaskSampler : register(s3);
SamplerState SSRSourceSampler : register(s6);

Texture2D<float4> sourceTex : register(t0);
Texture2D<float4> SAOTex : register(t1);
Texture2D<float4> depthTex : register(t2);
Texture2D<float4> NormalsSSRMaskTex : register(t3);
Texture2D<float4> SSRSourceTex : register(t6);

// Mirrors the vanilla constant layout. The snow specular and sparkle terms (EyePosition.w and the Sparkles
// parameters) are not read: CS forces bEnableImprovedSnow off and strips the Lighting SNOW permutation, so
// nothing writes the snow specular/alpha target this pass used to composite.
cbuffer PerGeometry : register(b2)
{
	float4 FogParam : packoffset(c0);
	float4 FogNearColor : packoffset(c1);
	float4 FogFarColor : packoffset(c2);
	float4 CameraNearFar : packoffset(c3);
	float4 LightDirection : packoffset(c4);
	float4 EyePosition : packoffset(c5);          // bEnableImprovedSnow in w
	float4 SparklesParameters1 : packoffset(c6);  // fSparklesIntensity in x, fSpecularSparklesIntensity in y, fSparklesSpecularPower in z, fSparklesDensity or fSparklesDensity - 0.5 if bUsePrecomputedNoise in w
	float4 SparklesParameters2 : packoffset(c7);  // fSparklesSize or fSparklesSize + 1 if bUsePrecomputedNoise in x, fNonSpecularSparklesIntensity in y, bToggleSparkles in z, bSparklesOnly in w
	float4 SparklesParameters3 : packoffset(c8);  // bDeactivateAOOnSnow in x, fSparklesMaxDistance in y, bUsePrecomputedNoise in z
	float4 SparklesParameters4 : packoffset(c9);  // fShadowSparkleIntensity in x, fSnowSparklesColorR in y, fSnowSparklesColorG in z, fSnowSparklesColorB in w
	float4 SSRParams : packoffset(c10);
};

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG) && defined(APPLY_FOG)
SamplerState SampColorSampler : register(s9);
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float ao = SAOTex.Sample(SAOSampler, screenPosition).x;
	float4 sourceColor = sourceTex.SampleLevel(sourceSampler, screenPosition, 0);
	const bool gammaRenderTarget = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::GammaRenderTarget) != 0;
	if (ENABLE_LL && gammaRenderTarget)
		sourceColor.xyz = Color::SceneGammaToLinear(sourceColor.xyz);

	float4 composedColor = sourceColor;

	if (0.5 < SSRParams.z) {
		float2 ssrMask = NormalsSSRMaskTex.SampleLevel(NormalsSSRMaskSampler, screenPosition, 0).zw;
		float4 ssr = SSRSourceTex.Sample(SSRSourceSampler, screenPosition);

		float3 ssrInput = 0;
		if (1e-5 >= ssrMask.x && 1e-5 < ssrMask.y) {
			ssrInput = min(SSRParams.y * sourceColor.xyz, max(0, SSRParams.x * (ssr.xyz * ssr.w)));
		}
		composedColor.xyz += ssrInput;
	}

#	if defined(APPLY_SAO)
	composedColor.xyz = Color::IrradianceToLinear(composedColor.xyz);
	composedColor.xyz *= Color::IrradianceToLinear(ao);
	composedColor.xyz = Color::IrradianceToGamma(composedColor.xyz);
#	endif

#	if defined(APPLY_FOG)
	float nativeDepth = depthTex.SampleLevel(depthSampler, screenPosition, 0).x;
	float depth = FrameBuffer::ToStandardDepth(nativeDepth);
	static const float GeometryDepthMax = 1.0f - EPSILON_DIVISION;
	bool isGeometryDepth = depth < GeometryDepthMax;

	bool applyFog = !SharedData::PostWaterComposite;
#		if defined(EXP_HEIGHT_FOG)
	applyFog = applyFog || (isGeometryDepth && ExponentialHeightFog::ShouldLayerVanillaFog());
#		endif
	if (applyFog) {
		// Fog colours are linear radiance, matching the forward Lighting path which fogs before encoding.
		composedColor.xyz = PreExposure::Decode(composedColor.xyz);
		float fogDistanceFactor = (2 * CameraNearFar.x * CameraNearFar.y) / ((CameraNearFar.y + CameraNearFar.x) - (2 * (1.01 * depth - 0.01) - 1) * (CameraNearFar.y - CameraNearFar.x));
		float fogFactor = min(FogParam.w, pow(saturate(fogDistanceFactor * FogParam.y - FogParam.x), FogParam.z));
		float3 fogColor = Color::Fog(lerp(FogNearColor.xyz, FogFarColor.xyz, fogFactor));
#		if defined(IBL) || defined(EXP_HEIGHT_FOG)
		uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(input.TexCoord.xy);
		float2 monoUV = Stereo::ConvertFromStereoUV(input.TexCoord.xy, eyeIndex);
		float4 positionWS = float4(2 * float2(monoUV.x, -monoUV.y + 1) - 1, nativeDepth, 1);
		positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
		positionWS.xyz = positionWS.xyz / positionWS.w;
#		endif
#		if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, positionWS.xyz);
		}
#		endif
#		if defined(EXP_HEIGHT_FOG)
		bool exponentialHeightFogEnabled = SharedData::exponentialHeightFogSettings.enabled && !SharedData::InMapMenu;
		float4 exponentialHeightFog = (float4)0;
		if (exponentialHeightFogEnabled && !SharedData::PostWaterComposite) {
#			if defined(HORIZON_FIX)
			// The HorizonFix plugin's far water meets the sky at its own horizon, far beyond the far
			// plane, so the sky is fogged out to that distance to match the water it sits on.
			if (!isGeometryDepth) {
				float skyRayLength = length(positionWS.xyz);
				positionWS.xyz *= max(skyRayLength, SharedData::horizonFixSettings.farWaterDistance) / max(skyRayLength, 1e-4);
			}
#			endif
			float4 fogScreenPosition = float4(Stereo::ConvertToStereoUV(monoUV, eyeIndex) * SharedData::BufferDim.xy, nativeDepth, 1.0f);
			exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(positionWS.xyz, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, fogColor, fogScreenPosition);
		}
		if (SharedData::PostWaterComposite) {
			composedColor.xyz = Color::BlendFog(composedColor.xyz, fogColor, fogFactor);
		} else if (isGeometryDepth || exponentialHeightFogEnabled) {
			float fogFade = exponentialHeightFogEnabled ? ExponentialHeightFog::GetVanillaFogFade(FogNearColor.w) : FogNearColor.w;
			float linearFogFade = exponentialHeightFogEnabled ? ExponentialHeightFog::GetLinearVanillaFogFade(FogNearColor.w) : fogFade;
			float fogSourceScale = exponentialHeightFogEnabled && !isGeometryDepth ? 1.0 : linearFogFade;
			if (exponentialHeightFogEnabled && isGeometryDepth && !ExponentialHeightFog::ShouldDisableVanillaFog()) {
				// Apply vanilla fog first, then exp fog on top
				composedColor.xyz = Color::BlendFog(composedColor.xyz, fogColor, fogFactor, fogFade, fogFade);
				composedColor.xyz = lerp(composedColor.xyz, linearFogFade * exponentialHeightFog.xyz, exponentialHeightFog.w);
			} else if (exponentialHeightFogEnabled) {
				// Disable vanilla fog, only apply exp height fog
				float3 fogSource = fogSourceScale * composedColor.xyz;
				composedColor.xyz = lerp(fogSource, linearFogFade * exponentialHeightFog.xyz, exponentialHeightFog.w);
			} else {
				composedColor.xyz = Color::BlendFog(composedColor.xyz, fogColor, fogFactor, fogFade, fogFade);
			}
		}
#		else
		if (isGeometryDepth) {
			composedColor.xyz = Color::BlendFog(composedColor.xyz, fogColor, fogFactor, FogNearColor.w, FogNearColor.w);
		}
#		endif
		composedColor.xyz = PreExposure::Encode(composedColor.xyz);
	}
#	endif

	if (ENABLE_LL && gammaRenderTarget)
		composedColor.xyz = Color::SceneLinearToGamma(composedColor.xyz);

	psout.Color = composedColor;

	return psout;
}
#endif
