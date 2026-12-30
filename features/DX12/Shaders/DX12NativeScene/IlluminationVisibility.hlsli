#ifndef ILLUMINATION_VISIBILITY_HLSLI
#define ILLUMINATION_VISIBILITY_HLSLI

#include "Common/IlluminationHit.hlsli"
ByteAddressBuffer StaticDirectory : register(t0, space2);
ByteAddressBuffer MovingDirectory : register(t1, space2);
cbuffer DirectorySize : register(b0, space2)
{
	uint StaticCount;
	uint MovingCount;
};
#include "IlluminationCutout.hlsli"

struct VisibilityPayload
{
	float distance;
	uint2 surface;
#if defined(RTI_MATERIAL_HITS)
	uint3 material;
#endif
};

[shader("miss")] void IlluminationMiss(inout VisibilityPayload hit) {
	hit.distance = -1.0f;
}

	[shader("anyhit")] void IlluminationAnyHit(inout VisibilityPayload hit, BuiltInTriangleIntersectionAttributes attributes)
{
	if (!AcceptCutout(hit.surface.x != 0u, PrimitiveIndex(), attributes.barycentrics))
		IgnoreHit();
}

[shader("closesthit")] void IlluminationClosestHit(inout VisibilityPayload hit, BuiltInTriangleIntersectionAttributes attributes) {
	hit.distance = RayTCurrent();
	#if defined(RTI_MATERIAL_HITS)
	const uint material = hit.surface.x != 0 ? (InstanceIndex() | kPrimaryMoving) : InstanceID();
	const uint2 b = uint2(round(saturate(attributes.barycentrics) * kPrimaryBaryMax));
	hit.material = uint3(material, PrimitiveIndex(), b.x | (b.y << 16));
#endif
	hit.surface = uint2(InstanceIndex(), GeometryIndex());
}

VisibilityPayload ClosestVisibility(RaytracingAccelerationStructure scene, RayDesc ray, uint mask)
{
	VisibilityPayload hit = (VisibilityPayload)0;
	hit.surface.x = mask & kMovingGeometry;
	TraceRay(scene, RAY_FLAG_NONE, mask, 0, 0, 0, ray, hit);
	return hit;
}

bool IlluminationOccluder(RaytracingAccelerationStructure scene, RayDesc ray, uint mask)
{
	VisibilityPayload hit = (VisibilityPayload)0;
	hit.surface.x = mask & kMovingGeometry;
	TraceRay(scene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
		mask, 0, 0, 0, ray, hit);
	return hit.distance >= 0.0f;
}
#endif
