#ifndef NATIVE_WATER_WAVES_HLSLI
#define NATIVE_WATER_WAVES_HLSLI

static const float2 NativeWaveDetailRange = float2(1000.0f, 9000.0f);
static const float4 NativeWaveFrequency = float4(0.018f, 0.043f, 0.16f, 0.31f);
static const float4 NativeWaveAmplitude = float4(2.55f, 1.15f, 0.17f, 0.05f);
static const float4 NativeWaveRate = float4(1.25f, -2.35f, 3.4f, -4.3f);
static const float2x2 NativeSwellAxes = float2x2(0.8944f, 0.4472f, -0.3162f, 0.9487f);
static const float2x2 NativeRippleAxes = float2x2(0.6f, -0.8f, -0.8f, -0.6f);

// A global initializer for this product adds a constructor table to the shared DXR library.
#define NATIVE_WAVE_STEEPNESS (NativeWaveAmplitude * NativeWaveFrequency)

float2 NativeSwellPhase(float2 worldXY, float time)
{
	return mul(NativeSwellAxes, worldXY) * NativeWaveFrequency.xy + time * NativeWaveRate.xy;
}

float3 NativeWaterNormal(float2 worldXY, float distanceToCamera, float time, float amplitude = 1.0f)
{
	const float fade = 1.0f - smoothstep(NativeWaveDetailRange.x, NativeWaveDetailRange.y, distanceToCamera);
	const float2 ripples = mul(NativeRippleAxes, worldXY) * NativeWaveFrequency.zw + time * NativeWaveRate.zw;
	const float2 swell = mul(cos(NativeSwellPhase(worldXY, time)) * NATIVE_WAVE_STEEPNESS.xy, NativeSwellAxes);
	const float2 detail = mul(cos(ripples) * NATIVE_WAVE_STEEPNESS.zw, NativeRippleAxes);
	return normalize(float3(-amplitude * (swell + fade * detail), 1.0f));
}

static const float2 NativeWaveRoughnessRange = float2(0.045f, 0.075f);
static const float NativeWaveRoughnessScale = 5.0f;
#define NATIVE_WATER_ROUGHNESS(SLOPE) lerp(NativeWaveRoughnessRange.x, NativeWaveRoughnessRange.y, saturate(length(SLOPE) * NativeWaveRoughnessScale))

#endif
