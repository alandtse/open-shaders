#ifndef SSPP_PARTICLE_POINT_LIGHTS_INCLUDED
#define SSPP_PARTICLE_POINT_LIGHTS_INCLUDED

#if defined(LIGHT_LIMIT_FIX)

#	include "Common/Color.hlsli"
#	include "Common/FrameBuffer.hlsli"
#	include "Common/Math.hlsli"
#	include "Common/Random.hlsli"
#	include "Common/ShadowSampling.hlsli"
#	include "LightLimitFix/LightLimitFix.hlsli"

namespace ParticlePointLights
{
	// GetClusterIndex rejects a UV of 1.
	static const float kClusterUVMaximum = 1.0f - EPSILON_DIVISION_COARSE;

	static const float kEffectPointLightScale = 0.5f;

	float3 Accumulate(float3 cameraRelativePosition, bool nativeEffect, bool applyShadowFootprint)
	{
		float3 viewPosition = FrameBuffer::WorldToView(cameraRelativePosition, true, 0);
		viewPosition.z = max(viewPosition.z, SharedData::CameraData.y);
		const float2 uv = clamp(FrameBuffer::ViewToUV(viewPosition, true, 0), 0.0f, kClusterUVMaximum);

		uint clusterIndex = 0;
		if (!LightLimitFix::GetClusterIndex(uv, viewPosition.z, cameraRelativePosition, 0, clusterIndex))
			return 0.0f.xxx;

		const LightLimitFix::LightGrid grid = LightLimitFix::GetLightGrid(clusterIndex);
		const uint lightCount = min(grid.lightCount, (uint)MAX_CLUSTER_LIGHTS);

		float3 lighting = 0.0f.xxx;
		[loop] for (uint lightIndex = 0; lightIndex < lightCount; lightIndex++)
		{
			const uint clusteredLightIndex = LightLimitFix::GetLightIndex(grid.offset + lightIndex);
			const LightLimitFix::Light light = LightLimitFix::LoadClusterLight(clusteredLightIndex, 0);
			if (LightLimitFix::IsLightIgnoredWithoutRoom(light))
				continue;

			if (light.lightFlags & (LightLimitFix::LightFlags::Disabled | LightLimitFix::LightFlags::Lightning))
				continue;

			const float3 toLight = light.positionWS[0].xyz - cameraRelativePosition;
			const float distanceSquared = dot(toLight, toLight);
			if (distanceSquared < EPSILON_DIVISION_FINE)
				continue;

			float attenuation = LightLimitFix::GetAttenuation(sqrt(distanceSquared), light, toLight);
#	if !defined(NATIVE_LLF)
			[branch] if (applyShadowFootprint && (light.lightFlags & LightLimitFix::LightFlags::Shadow) && light.shadowMapIndex < SharedData::lightLimitFixSettings.ShadowMapSlots)
				attenuation *= LightLimitFix::GetShadowLightFootprint(light.shadowMapIndex, cameraRelativePosition + FrameBuffer::CameraPosAdjust[0].xyz);
#	endif
			if (attenuation < EPSILON_DOT_CLAMP)
				continue;

			const bool isLinear = (light.lightFlags & LightLimitFix::LightFlags::Linear) != 0;
			const float3 lightColor = nativeEffect ?
			                              Color::EffectPointLight(light.color.xyz, isLinear, light.lightFlags) * kEffectPointLightScale :
			                              Color::PointLight(light.color.xyz, isLinear, light.lightFlags);
			lighting += lightColor * attenuation * light.fade;
		}

#	if defined(EFFECTS11)
		if (nativeEffect && SharedData::enbSettings.EnableParticle)
			lighting *= SharedData::enbSettings.ParticlePointLightingInfluence;
#	endif

		return lighting * DirectLighting::LampVisibility(cameraRelativePosition + FrameBuffer::CameraPosAdjust[0].xyz);
	}
}

#else

namespace ParticlePointLights
{
	float3 Accumulate(float3 cameraRelativePosition, bool nativeEffect, bool applyShadowFootprint)
	{
		return 0.0f.xxx;
	}
}

#endif

#endif
