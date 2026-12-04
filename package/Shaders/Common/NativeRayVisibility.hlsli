#ifndef NATIVE_RAY_VISIBILITY_HLSLI
#define NATIVE_RAY_VISIBILITY_HLSLI

static const float kNativeRayMinDistance = 0.5;
static const float kNativeRayMaxDistance = 60000.0;

bool IntersectsNativeScene(RaytracingAccelerationStructure scene, RayDesc ray)
{
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	// Preserve fog's opaque world-caster domain; first-person receivers never cast into fog.
	query.TraceRayInline(scene, RAY_FLAG_NONE, 4u, ray);
	while (query.Proceed()) {}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

bool NativeEmitterOccluded(RaytracingAccelerationStructure scene, RaytracingAccelerationStructure characterScene,
	bool hasCharacters, float3 receiver, float3 direction, float distance, float exclusionRadius)
{
	RayDesc ray;
	ray.Origin = receiver + direction * kNativeRayMinDistance;
	ray.Direction = direction;
	ray.TMin = kNativeRayMinDistance;
	const float fullTMax = min(distance - kNativeRayMinDistance, kNativeRayMaxDistance);
	ray.TMax = min(fullTMax, distance - exclusionRadius - kNativeRayMinDistance);
	if (ray.TMax > ray.TMin && IntersectsNativeScene(scene, ray))
		return true;

	ray.TMax = fullTMax;
	return hasCharacters && ray.TMax > ray.TMin && IntersectsNativeScene(characterScene, ray);
}
#endif
