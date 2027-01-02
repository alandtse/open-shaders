#ifndef RAY_SPHERE_HLSLI
#define RAY_SPHERE_HLSLI
// Distance at which a unit-length ray leaves a sphere, negative when it never enters it. Stays accurate far from the origin.
float RaySphereExit(float3 origin, float3 direction, float3 center, float radius)
{
	const float3 toCenter = center - origin;
	const float along = dot(toCenter, direction);
	const float3 across = toCenter - along * direction;
	const float halfChordSquared = radius * radius - dot(across, across);
	return halfChordSquared >= 0.0f ? along + sqrt(halfChordSquared) : -1.0f;
}
#endif
