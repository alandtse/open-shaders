#ifndef COMMON_DIRECTIONAL_IRRADIANCE_HLSLI
#define COMMON_DIRECTIONAL_IRRADIANCE_HLSLI

#include "Common/Color.hlsli"
#include "Common/SharedData.hlsli"

namespace Color
{
	/** @brief Directional light as working-space irradiance for participating media, without the surface BRDF scale. */
	float3 DirectionalIrradiance()
	{
		if (!ENABLE_LL)
			return SharedData::DirLightColor.xyz;

		const float lightScale = SharedData::linearLightingSettings.dirLightMult;
		const float3 lightColor = lightScale > 0.0f ? SharedData::DirLightColor.xyz / lightScale : 0.0f.xxx;
		return (SharedData::linearLightingSettings.isDirLightLinear ? GamutTransform(lightColor) : AuthoredColor(lightColor)) * lightScale;
	}
}

#endif
