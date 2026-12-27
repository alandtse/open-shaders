#ifndef NATIVE_ICE_HLSLI
#define NATIVE_ICE_HLSLI
#include "DX12NativeScene/NativeSnowMaterial.hlsli"

static const float kIceTintStrength = 0.35f;

float3 NativeIceReflectance(inout float3 normal, float3 position, float distanceToCamera, float coverage, out float noise)
{
	const float noiseFrequency = 0.018f;
	const float3 grainFrequency = float3(0.21f, 0.19f, 0.17f);
	const float2 grainRange = float2(1200.0f, 6000.0f);
	const float grainStrength = 0.035f;
	const float3 clearIce = float3(0.38f, 0.56f, 0.68f);
	const float3 frostedIce = float3(0.74f, 0.83f, 0.89f);
	noise = NativeMaterialNoise(position * noiseFrequency);
	const float3 phase = position * grainFrequency;
	const float3 gradient = float3(cos(phase.x + noise), cos(phase.y - noise), sin(phase.z));
	const float detail = 1.0f - smoothstep(grainRange.x, grainRange.y, distanceToCamera);
	normal = NativeProceduralNormal(normal, gradient, grainStrength * coverage * detail);
	return lerp(clearIce, frostedIce, noise);
}
#endif
