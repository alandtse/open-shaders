#ifndef VANILLA_CLOUD_LIGHTING_HLSLI
#define VANILLA_CLOUD_LIGHTING_HLSLI

namespace VanillaCloudLighting
{
	static const float kMinimumTransmittance = 1e-3;
	static const float kSilverScatterScale = 1.35;
	static const float kEdgeFadeInStart = 0.08;
	static const float kEdgeFadeInEnd = 0.35;
	static const float kEdgeFadeOutStart = 0.45;
	static const float kEdgeFadeOutEnd = 0.85;
	static const float kSilverExtinction = 0.5;
	static const float kRayStep = 1.0 / 32.0;
	static const float kRayJitter = 0.01;
	static const float3 kPoissonDisc[4] = {
		float3(0.460921f, 0.615192f, 0.887539f),
		float3(0.757347f, 0.911008f, 0.189581f),
		float3(0.548753f, 0.145482f, 0.0548723f),
		float3(0.90051f, 0.157048f, 0.623493f)
	};

	float GetOpticalDepth(float cloudDensity)
	{
		return -log(max(1.0 - saturate(cloudDensity), kMinimumTransmittance));
	}

	float GetDirectSingleScatter(float opticalDepth)
	{
		static const float kDirectScatterScale = 0.9;
		static const float kDirectExtinction = 0.75;
		return kDirectScatterScale * opticalDepth * exp(-kDirectExtinction * opticalDepth);
	}

	float GetSilverSingleScatter(float opticalDepth, float cloudDensity, float silverDensity)
	{
		float edgeMask = smoothstep(kEdgeFadeInStart, kEdgeFadeInEnd, cloudDensity) *
		                 (1.0 - smoothstep(kEdgeFadeOutStart, kEdgeFadeOutEnd, silverDensity));
		return kSilverScatterScale * edgeMask * (1.0 - exp(-opticalDepth)) * exp(-kSilverExtinction * opticalDepth);
	}

	float3 GetShadowRaySample(float3 viewDir, float3 lightDir, int index)
	{
		float rayPos = (index + 0.5) * kRayStep;
		return normalize(lerp(viewDir, lightDir, rayPos)) + (kPoissonDisc[index] * 2.0 - 1.0) * kRayJitter;
	}
}
#endif
