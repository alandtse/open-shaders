#ifndef NATIVE_RAY_VISIBILITY_HLSLI
#define NATIVE_RAY_VISIBILITY_HLSLI
#include "Common/NativeGeometryMasks.hlsli"

static const float kNativeRayMinDistance = 0.5;
static const float kNativeRayMaxDistance = 60000.0;

bool IntersectsNativeScene(RaytracingAccelerationStructure scene, RayDesc ray, bool moving = false)
{
#if defined(RTI_PIPELINE)
	return IlluminationOccluder(scene, ray, moving ? kMovingGeometry : kIlluminationGeometry);
#else
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, kAllCasters, ray);
	while (query.Proceed()) {}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#endif
}

bool NativeRayMayIntersectBounds(RayDesc ray, float4 lower, float4 upper)
{
	if (lower.w == 0.0f || !all(isfinite(ray.Origin)) || !all(isfinite(ray.Direction)))
		return true;
	float nearT = ray.TMin, farT = ray.TMax;
	[unroll] for (uint axis = 0u; axis < 3u; ++axis)
	{
		const float d = ray.Direction[axis];
		if (d == 0.0f) {
			if (ray.Origin[axis] < lower[axis] || ray.Origin[axis] > upper[axis])
				return false;
			continue;
		}
		// Near-parallel/overflowing axes cannot safely exclude a caster.
		if (abs(d) < 1e-8f)
			continue;
		const float a = (lower[axis] - ray.Origin[axis]) / d;
		const float b = (upper[axis] - ray.Origin[axis]) / d;
		if (!isfinite(a) || !isfinite(b))
			continue;
		const float margin = 1e-4f * max(1.0f, max(abs(a), abs(b)));
		nearT = max(nearT, min(a, b) - margin);
		farT = min(farT, max(a, b) + margin);
		if (nearT > farT)
			return false;
	}
	return true;
}

bool NativeEmitterOccludedBounded(RaytracingAccelerationStructure scene, RaytracingAccelerationStructure characterScene,
	bool hasCharacters, float3 receiver, float3 direction, float distance, float exclusionRadius, float4 dynamicMin, float4 dynamicMax)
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
	return hasCharacters && ray.TMax > ray.TMin && NativeRayMayIntersectBounds(ray, dynamicMin, dynamicMax) && IntersectsNativeScene(characterScene, ray, true);
}

bool NativeEmitterOccluded(RaytracingAccelerationStructure scene, RaytracingAccelerationStructure characterScene,
	bool hasCharacters, float3 receiver, float3 direction, float distance, float exclusionRadius)
{
	return NativeEmitterOccludedBounded(scene, characterScene, hasCharacters, receiver, direction, distance, exclusionRadius, 0.0f, 0.0f);
}
#endif
