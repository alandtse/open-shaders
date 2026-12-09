#ifndef ATMOSPHERE_TRANSMITTANCE_HLSLI
#define ATMOSPHERE_TRANSMITTANCE_HLSLI
#include "Common/SharedData.hlsli"

// Shared atmosphere LUT sampling. The caller supplies its own resource binding.
namespace AtmosphereTransmittance
{
	// Bruneton's transmittance parameterization (256x64 LUT).
	// https://ebruneton.github.io/precomputed_atmospheric_scattering/atmosphere/functions.glsl.html
	float2 TrLutUv(float r, float cosSunZenith)
	{
		const SharedData::PhysSkyData data = SharedData::physSkyData;
		r = clamp(r, data.rPlanet, data.rAtmosphere);
		const float atmosphereHorizon = sqrt((data.rAtmosphere - data.rPlanet) * (data.rAtmosphere + data.rPlanet));
		const float localHorizon = sqrt(max(0.0, (r - data.rPlanet) * (r + data.rPlanet)));
		const float mu = max(cosSunZenith, -localHorizon / r);
		const float rMu = r * mu;
		const float distance = max(0.0, sqrt(max(0.0, rMu * rMu + (data.rAtmosphere - r) * (data.rAtmosphere + r))) - rMu);
		const float nearest = data.rAtmosphere - r;
		const float farthest = localHorizon + atmosphereHorizon;
		const float2 unitUv = saturate(float2((distance - nearest) / max(farthest - nearest, 1.0), localHorizon / atmosphereHorizon));
		const float2 texel = 1.0 / float2(256, 64);
		return 0.5 * texel + unitUv * (1.0 - texel);
	}

	float3 SampleAtmosphereLightTr(Texture2D<float4> transmittance, SamplerState samp, float3 planetPos, float3 lightDir, float angularRadius = 0.0)
	{
		const float radius = length(planetPos);
		const float sinHorizon = saturate(SharedData::physSkyData.rPlanet / max(radius, 1.0));
		const float cosHorizon = -sqrt(max(0.0, 1.0 - sinHorizon * sinHorizon));
		const float mu = dot(planetPos, lightDir) / max(radius, 1.0);
		// Approximate the visible fraction of the emitter disc at the planet horizon.
		// Keep planet visibility separate from the smooth, unoccluded LUT.
		const float discWidth = max(sin(angularRadius) * sinHorizon, 1e-6);
		const float visibility = smoothstep(-discWidth, discWidth, mu - cosHorizon);
		float3 tr = 0.0;
		[branch] if (visibility > 0.0 && radius >= SharedData::physSkyData.rPlanet)
			tr = transmittance.SampleLevel(samp, TrLutUv(radius, mu), 0).rgb * visibility;
		return tr;
	}

	float3 SampleTr(Texture2D<float4> transmittance, float3 lightDir, SamplerState sampSv, float angularRadius = 0.0)
	{
		SharedData::PhysSkyData data = SharedData::physSkyData;

		if (data.trMix < 1e-8)
			return 1;

		float3 tr = SampleAtmosphereLightTr(transmittance, sampSv, float3(0, 0, max(data.zCameraPlanet, data.rPlanet)), lightDir, angularRadius);
		tr = lerp(1, tr, data.trMix);

		return tr;
	}

	float3 GetDirLightBodyDir()
	{
		const float3 bodyDir = SharedData::physSkyData.dirLightBodyDir;
		return dot(bodyDir, bodyDir) > 1e-6 ? bodyDir : normalize(SharedData::DirLightDirection.xyz);
	}

	float3 SampleDirectional(Texture2D<float4> transmittance, SamplerState samp)
	{
		return SampleTr(transmittance, GetDirLightBodyDir(), samp, SharedData::physSkyData.diskAngularRadius.w);
	}
}
#endif
