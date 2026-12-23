#ifndef __LLF_ATTENUATION_DEPENDENCY_HLSL__
#define __LLF_ATTENUATION_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/Game.hlsli"
#if defined(NATIVE_LLF)
#	include "Common/NativeLightCone.hlsli"
#endif

namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

	static const float SCALE = 0.8f;
	static const float METRES_TO_UNITS_SQ = METRES_TO_UNITS * METRES_TO_UNITS;
	static const float SCALED_UNITS_SQ = SCALE * METRES_TO_UNITS_SQ;

	float GetAttenuation(float distance, Light light)
	{
		if (light.lightFlags & LightFlags::Lightning)
			return (light.lightFlags & LightFlags::Disabled) ? 0.0 : 3.14159265 * light.sizeBias / max(distance * distance + light.sizeBias, 1e-6);
		float isEnabled = 1.0f - float((light.lightFlags & LightFlags::Disabled) != 0);
		bool isInvSq = (light.lightFlags & LightFlags::InverseSquare) != 0;

		float invSq = SCALED_UNITS_SQ * rcp(distance * distance + light.sizeBias);
		float t = saturate((light.radius - distance) * light.fadeZone);
		float fastSmoothstep = t * t * (3.0f - 2.0f * t);
		invSq *= fastSmoothstep;

		float intensityFactor = saturate(distance * light.invRadius);
		float reg = 1.0f - intensityFactor * intensityFactor;
		if (light.lightFlags & LightFlags::Particle) {
			float squared = reg * reg;
			return squared * squared * isEnabled;
		}

		return (isInvSq ? invSq : Color::LegacyLightFalloff(reg)) * isEnabled;
	}
	float GetAttenuation(float distance, Light light, float3 directionToLight)
	{
#if defined(NATIVE_LLF)
		return GetAttenuation(distance, light) * NativeConeFalloff(light.nativeSpot, directionToLight);
#else
		return GetAttenuation(distance, light);
#endif
	}
}

#endif  //__LLF_ATTENUATION_DEPENDENCY_HLSL__
