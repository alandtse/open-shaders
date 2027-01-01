#ifndef SSPP_PARTICLE_LIGHTING_INCLUDED
#define SSPP_PARTICLE_LIGHTING_INCLUDED

#if defined(SKYLIGHTING)
#	include "Skylighting/Skylighting.hlsli"
#endif

// Requires Common/ShadowSampling.hlsli and Common/SceneSunlight.hlsli to be included first.
namespace SSPPParticleLighting
{
	float SkylightVisibility(float3 positionWS, float3 normal)
	{
#if defined(SKYLIGHTING)
		sh2 sky = Skylighting::Sample(positionWS, normal);
		return Skylighting::GetSkylightingDiffuse(sky, Skylighting::GetFadeOutFactor(positionWS), normal);
#else
		return 1.0f;
#endif
	}

	float DirectionalShadow(float3 positionWS, uint eye)
	{
		float detailedShadow = 1.0f;
		float shadow = ShadowSampling::GetLightingShadow(positionWS, eye, detailedShadow);
		shadow = min(shadow, detailedShadow);
		shadow *= ShadowSampling::GetWorldShadow(positionWS, FrameBuffer::CameraPosAdjust[eye].xyz, eye);
		return shadow;
	}
}

#endif
