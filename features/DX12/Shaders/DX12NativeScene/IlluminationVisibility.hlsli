#ifndef ILLUMINATION_VISIBILITY_HLSLI
#define ILLUMINATION_VISIBILITY_HLSLI

struct VisibilityPayload
{
	float distance;
	uint2 surface;
};

[shader("miss")] void IlluminationMiss(inout VisibilityPayload hit) {
	hit.distance = -1.0f;
}

	[shader("closesthit")] void IlluminationClosestHit(inout VisibilityPayload hit, BuiltInTriangleIntersectionAttributes attributes)
{
	hit.distance = RayTCurrent();
	hit.surface = uint2(InstanceIndex(), GeometryIndex());
}

VisibilityPayload ClosestVisibility(RaytracingAccelerationStructure scene, RayDesc ray, uint mask)
{
	VisibilityPayload hit = (VisibilityPayload)0;
	hit.surface = 0xffffffffu;
	// Supplemental foliage needs texture alpha that only the material pass has. Baked cutouts remain opaque triangles.
	TraceRay(scene, RAY_FLAG_CULL_NON_OPAQUE, mask, 0, 0, 0, ray, hit);
	return hit;
}

bool IlluminationOccluder(RaytracingAccelerationStructure scene, RayDesc ray, uint mask)
{
	VisibilityPayload hit = (VisibilityPayload)0;
	TraceRay(scene, RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
		mask, 0, 0, 0, ray, hit);
	return hit.distance >= 0.0f;
}
#endif
