#ifndef NATIVE_WATER_WAVES_HLSLI
#define NATIVE_WATER_WAVES_HLSLI

float2 NativeWaveSlope(float2 p, float2 direction, float frequency, float amplitude, float phase)
{
	return direction * (amplitude * frequency * cos(dot(p, direction) * frequency + phase));
}

static const float2 NativeWaveDetailRange = float2(1000.0f, 9000.0f);
static const float4 NativeWaveFrequency = float4(0.018f, 0.043f, 0.16f, 0.31f);
static const float4 NativeWaveAmplitude = float4(1.35f, 0.65f, 0.14f, 0.045f);
static const float4 NativeWaveRate = float4(1.0f, -2.0f, 3.0f, -4.0f);

// Keeping these terms inline avoids extra stores in the Full Native ray generation shader.
#define NATIVE_WATER_SLOPES(XY, DISTANCE, TIME, FADE, SLOPE)                                                                                  \
	const float FADE = 1.0f - smoothstep(NativeWaveDetailRange.x, NativeWaveDetailRange.y, (DISTANCE));                                       \
	float2 SLOPE = NativeWaveSlope((XY), float2(0.8944f, 0.4472f), NativeWaveFrequency.x, NativeWaveAmplitude.x, NativeWaveRate.x * (TIME)) + \
	               NativeWaveSlope((XY), float2(-0.3162f, 0.9487f), NativeWaveFrequency.y, NativeWaveAmplitude.y, NativeWaveRate.y * (TIME)); \
	SLOPE += FADE * (NativeWaveSlope((XY), float2(0.6f, -0.8f), NativeWaveFrequency.z, NativeWaveAmplitude.z, NativeWaveRate.z * (TIME)) +    \
						NativeWaveSlope((XY), float2(-0.8f, -0.6f), NativeWaveFrequency.w, NativeWaveAmplitude.w, NativeWaveRate.w * (TIME)))

float3 NativeWaterNormal(float2 worldXY, float distanceToCamera, float time)
{
	NATIVE_WATER_SLOPES(worldXY, distanceToCamera, time, fade, slope);
	return normalize(float3(-slope, 1.0f));
}

static const float2 NativeWaveRoughnessRange = float2(0.045f, 0.075f);
static const float NativeWaveRoughnessScale = 5.0f;
#define NATIVE_WATER_ROUGHNESS(SLOPE) lerp(NativeWaveRoughnessRange.x, NativeWaveRoughnessRange.y, saturate(length(SLOPE) * NativeWaveRoughnessScale))

#endif
