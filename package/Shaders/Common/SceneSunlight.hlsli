#ifndef __SCENE_SUNLIGHT_HLSLI__
#define __SCENE_SUNLIGHT_HLSLI__

#include "Common/ShadowSampling.hlsli"

#if defined(SCENE_SUNLIGHT_SAMPLER) && (defined(EXP_HEIGHT_FOG) || defined(PHYSICAL_SKY))
#	if !defined(SampColorSampler)
#		define SampColorSampler SCENE_SUNLIGHT_SAMPLER
#	endif
#endif

#ifndef SCENE_SUNLIGHT_HEADERS_INCLUDED
#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#endif

namespace SceneSunlight
{
	/** @brief Height fog and sky transmittance of the directional light at positionWS, which is relative to cameraWS. */
	float3 GetAtmosphereAttenuation(float3 positionWS, float3 cameraWS, SamplerState samp)
	{
		float3 attenuation = 1.0;
#if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			attenuation *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS, cameraWS);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled) {
			attenuation *= PhysSky::SampleDirLightTr(samp);
			attenuation *= PhysSky::GetDirlightTransmittance(positionWS + cameraWS, samp, true);
		}
#endif
		return attenuation;
	}

	/** @brief Applies height fog and sky transmittance to a directional light colour at a camera-relative position, matching the deferred lighting path. */
	float3 ApplyAtmosphere(float3 sunColor, float3 positionWS, uint eyeIndex, SamplerState samp)
	{
		return sunColor * GetAtmosphereAttenuation(positionWS, SharedData::GetWorldEyePosition(eyeIndex), samp);
	}

#if defined(SCENE_SUNLIGHT_SAMPLER)
	/** @brief Sun colour at a camera-relative position after height fog and sky transmittance, tinted by traced glass and matching the deferred lighting path. */
	float3 GetDirectionalLighting(float3 positionWS, uint eyeIndex)
	{
		return ApplyAtmosphere(ShadowSampling::GetDirectionalLighting(), positionWS, eyeIndex, SCENE_SUNLIGHT_SAMPLER) *
		       DirectLighting::SunTint(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
	}
#endif
}

#endif
