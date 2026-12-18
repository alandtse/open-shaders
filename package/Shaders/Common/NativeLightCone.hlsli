#ifndef NATIVE_LIGHT_CONE_HLSLI
#define NATIVE_LIGHT_CONE_HLSLI
// xyz is the unit forward axis and w the squared cotangent of half angle; nonpositive w means a point light.
float NativeConeFalloff(float4 cone, float3 directionToLight)
{
	if (cone.w <= 0.0f)
		return 1.0f;
	float d2 = dot(directionToLight, directionToLight);
	if (d2 <= 1e-8f)
		return 0.0f;
	float c = -dot(cone.xyz, directionToLight) * rsqrt(d2);
	if (c <= 0.0f)
		return 0.0f;
	float c2 = min(c * c, 1.0f);
	return saturate(1.0f - (1.0f - c2) * cone.w / max(c2, 1e-6f));
}
#endif
