#ifndef SSPP_WATER_RIPPLES
#define SSPP_WATER_RIPPLES

#include "Common/Math.hlsli"

Texture2D<float4> WaterRipples : register(t6);
SamplerState WaterRippleSampler : register(s1);

static const float SSPP_RIPPLE_HEIGHT_BAND = 4.0f;
static const float SSPP_RIPPLE_MAXIMUM_SPEED = 70.0f;
static const float SSPP_RIPPLE_SPEED_SCALE = 1000.0f;

float2 SSPPWaterRippleVelocity(float3 position, float4 mapping)
{
	if (mapping.z <= 0 || abs(position.z - mapping.w) > SSPP_RIPPLE_HEIGHT_BAND)
		return 0;
	float2 uv = (position.xy - mapping.xy) * float2(mapping.z, -mapping.z) + 0.5f;
	if (any(uv <= 0) || any(uv >= 1))
		return 0;
	float4 wave = WaterRipples.SampleLevel(WaterRippleSampler, uv, 0);
	if (all(wave == 0) || !all(isfinite(wave)))
		return 0;
	wave -= 0.5f;
	// Engine ripple texture encodes height, vertical velocity, and negative UV height gradients.
	float2 flux = wave.y * float2(wave.z, -wave.w);
	float magnitude = length(flux);
	return flux * (min(SSPP_RIPPLE_MAXIMUM_SPEED, SSPP_RIPPLE_SPEED_SCALE * sqrt(magnitude)) / max(magnitude, EPSILON_DIVISION));
}
#endif
