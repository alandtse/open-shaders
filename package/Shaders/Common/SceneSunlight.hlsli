#ifndef __SCENE_SUNLIGHT_HLSLI__
#define __SCENE_SUNLIGHT_HLSLI__

#include "Common/ShadowSampling.hlsli"

#if defined(SCENE_SUNLIGHT_SAMPLER) && (defined(EXP_HEIGHT_FOG) || defined(PHYSICAL_SKY))
#	if !defined(SampColorSampler)
#		define SampColorSampler SCENE_SUNLIGHT_SAMPLER
#	endif
#endif

#ifndef SCENE_SUNLIGHT_HEADERS_INCLUDED
#	if defined(EXP_HEIGHT_FOG) && !defined(SCENE_SUNLIGHT_SKIP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#endif

namespace SceneSunlight
{
	/** @brief Applies height fog and sky transmittance to a directional light colour at a camera-relative position, matching the deferred lighting path. */
	float3 ApplyAtmosphere(float3 sunColor, float3 positionWS, uint eyeIndex, SamplerState samp)
	{
		float3 dirLightColor = sunColor;
#if defined(EXP_HEIGHT_FOG) && !defined(SCENE_SUNLIGHT_SKIP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			dirLightColor *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS, FrameBuffer::CameraPosAdjust[eyeIndex].xyz);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled) {
			dirLightColor *= PhysSky::SampleDirLightTr(samp);
			dirLightColor *= PhysSky::GetDirlightTransmittance(positionWS + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, samp, true);
		}
#endif
		return dirLightColor;
	}

#if defined(SCENE_SUNLIGHT_SAMPLER)
	/** @brief Sun colour at a camera-relative position after height fog and sky transmittance, matching the deferred lighting path. */
	float3 GetDirectionalLighting(float3 positionWS, uint eyeIndex)
	{
		return ApplyAtmosphere(ShadowSampling::GetDirectionalLighting(), positionWS, eyeIndex, SCENE_SUNLIGHT_SAMPLER);
	}
#endif
}

#endif
