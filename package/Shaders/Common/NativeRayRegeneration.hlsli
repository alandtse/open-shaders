#ifndef NATIVE_RAY_REGENERATION_HLSLI
#define NATIVE_RAY_REGENERATION_HLSLI

#include "Common/Math.hlsli"

float2 RROctNormal(float3 normal)
{
	const float lengthSq = dot(normal, normal);
	normal = all(isfinite(normal)) && lengthSq > EPSILON_LENGTH_SQ_INVERSE ? normal * rsqrt(lengthSq) : float3(0, 0, 1);
	float2 oct = normal.xy / max(dot(abs(normal), 1.0f.xxx), EPSILON_DIVISION);
	if (normal.z < 0.0f)
		oct = (1.0f - abs(oct.yx)) * float2(oct.x >= 0.0f ? 1.0f : -1.0f, oct.y >= 0.0f ? 1.0f : -1.0f);
	return oct * 0.5f + 0.5f;
}

#endif
