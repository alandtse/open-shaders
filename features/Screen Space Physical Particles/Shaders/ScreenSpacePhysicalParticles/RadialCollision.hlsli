#ifndef SSPP_RADIAL_COLLISION_INCLUDED
#define SSPP_RADIAL_COLLISION_INCLUDED

#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/RadialCubeFaces.hlsli"

// Consumers supply RadialDepth (world-unit first-hit distance), RadialDepthAvailable, RadialOrigin, and RadialRange.

float3 RadialPosition(uint3 pixel, uint dimension, float depth)
{
	float2 xy = (float2(pixel.xy) + 0.5f) / dimension * float2(2, -2) + float2(-1, 1);
	return RadialOrigin + normalize(RadialForward[pixel.z] +
									RadialRight[pixel.z] * xy.x + RadialUp[pixel.z] * xy.y) *
	                          depth;
}

bool RadialSurface(float3 position, out uint3 pixel, out float3 surface)
{
	pixel = 0;
	surface = 0;
	float3 ray = position - RadialOrigin;
	float distanceSquared = dot(ray, ray);
	if (RadialDepthAvailable == 0 || distanceSquared < EPSILON_DIVISION_FINE ||
		distanceSquared > RadialRange * RadialRange)
		return false;
	float3 magnitude = abs(ray);
	uint face = magnitude.x >= magnitude.y && magnitude.x >= magnitude.z ? (ray.x >= 0 ? 0 : 1) :
	                                                                       (magnitude.y >= magnitude.z ? (ray.y >= 0 ? 2 : 3) : (ray.z >= 0 ? 4 : 5));
	float major = dot(ray, RadialForward[face]);
	float2 uv = float2(dot(ray, RadialRight[face]), -dot(ray, RadialUp[face])) / major * 0.5f + 0.5f;
	uint width, height, faces;
	RadialDepth.GetDimensions(width, height, faces);
	if (width < 2 || faces != 6)
		return false;
	pixel = uint3(min(uint2(saturate(uv) * width), width - 1), face);
	float depth = RadialDepth.Load(int4(pixel, 0));
	if (!(depth > 0 && depth <= RadialRange))
		return false;
	surface = RadialPosition(pixel, width, depth);
	return true;
}

bool RadialNormal(uint3 pixel, float3 surface, uint dimension, out float3 normal, out float footprint,
	out int2 tangentSides)
{
	normal = 0;
	tangentSides = 0;
	footprint = max(2.0f * length(surface - RadialOrigin) / dimension, EPSILON_CONTACT_THICKNESS);
	float3 tangents[2];
	[unroll] for (uint axis = 0; axis < 2; ++axis)
	{
		float best = 1e30f;
		float3 tangent = 0;
		[unroll] for (int side = -1; side <= 1; side += 2)
		{
			int3 neighbor = int3(pixel);
			neighbor[axis] += side;
			if (neighbor[axis] < 0 || neighbor[axis] >= int(dimension))
				continue;
			float depth = RadialDepth.Load(int4(neighbor, 0));
			if (depth <= 0 || depth > RadialRange)
				continue;
			float3 delta = RadialPosition(uint3(neighbor), dimension, depth) - surface;
			float square = dot(delta, delta);
			if (square < best) {
				best = square;
				tangent = delta * side;
				tangentSides[axis] = side;
			}
		}
		if (best > 64.0f * footprint * footprint)
			return false;
		tangents[axis] = tangent;
	}
	float3 crossValue = cross(tangents[0], tangents[1]);
	float square = dot(crossValue, crossValue);
	if (square < EPSILON_LENGTH_SQ_INVERSE)
		return false;
	normal = crossValue * rsqrt(square);
	if (dot(normal, surface - RadialOrigin) > 0)
		normal = -normal;
	return true;
}

bool RadialPlaneSupported(uint3 pixel, float3 surface, float3 normal, uint dimension,
	float footprint, int2 tangentSides)
{
	float tolerance = max(EPSILON_CONTACT_PLANE, footprint * 0.25f);
	[unroll] for (uint axis = 0; axis < 2; ++axis)
	{
		bool supported = false;
		[unroll] for (uint sample = 0; sample < 2; ++sample)
		{
			int3 neighbor = int3(pixel);
			neighbor[axis] += sample == 0 ? tangentSides[axis] * 2 : -tangentSides[axis];
			if (neighbor[axis] < 0 || neighbor[axis] >= int(dimension))
				continue;
			float depth = RadialDepth.Load(int4(neighbor, 0));
			if (!(depth > 0 && depth <= RadialRange))
				continue;
			float3 delta = RadialPosition(uint3(neighbor), dimension, depth) - surface;
			if (abs(dot(delta, normal)) <= tolerance) {
				supported = true;
				break;
			}
		}
		if (!supported)
			return false;
	}
	return true;
}

// True only when every captured texel around the position clears its support; blocked or empty views keep it.
bool RadialSupportMissing(float3 a_position, float3 a_normal, float a_contactOffset)
{
	uint3 pixel;
	float3 surface;
	if (!RadialSurface(a_position, pixel, surface))
		return false;
	uint dimension, height, faces;
	RadialDepth.GetDimensions(dimension, height, faces);
	float tolerance = a_contactOffset + 3.0f * distance(a_position, RadialOrigin) / dimension;
	[loop] for (int y = -1; y <= 1; ++y)
	{
		[loop] for (int x = -1; x <= 1; ++x)
		{
			int3 neighbor = int3(pixel) + int3(x, y, 0);
			if (any(neighbor.xy < 0) || any(neighbor.xy >= int(dimension)))
				continue;
			float depth = RadialDepth.Load(int4(neighbor, 0));
			if (!(depth > 0 && depth <= RadialRange))
				continue;
			float3 sampled = RadialPosition(uint3(neighbor), dimension, depth);
			bool pastPosition = depth > distance(a_position, RadialOrigin);
			if (!pastPosition || dot(a_position - sampled, a_normal) <= tolerance)
				return false;
		}
	}
	return true;
}

bool SweepRadial(float3 startPosition, float3 endPosition, float contactOffset,
	out float hitTime, out float3 hitPosition, out float3 hitNormal)
{
	hitTime = 1;
	hitPosition = endPosition;
	hitNormal = float3(0, 0, 1);
	if (RadialDepthAvailable == 0)
		return false;
	float3 movement = endPosition - startPosition;
	float travel = length(movement);
	if (travel < EPSILON_SWEEP_DISTANCE)
		return false;
	float3 radialStart = startPosition - RadialOrigin;
	float reach = RadialRange + travel + 1.0f;
	if (dot(radialStart, radialStart) > reach * reach)
		return false;
	uint dimension, height, faces;
	RadialDepth.GetDimensions(dimension, height, faces);
	uint steps = clamp((uint)ceil(travel / 16.0f), 2u, 16u);
	bool found = false;
	uint3 evaluatedPixel = ~uint3(0u, 0u, 0u);
	[loop] for (uint i = 0; i <= steps; ++i)
	{
		float3 probe = lerp(startPosition, endPosition, float(i) / steps);
		uint3 pixel;
		float3 surface;
		if (!RadialSurface(probe, pixel, surface))
			continue;
		float tolerance = contactOffset + 3.0f * length(surface - RadialOrigin) / dimension;
		float3 delta = probe - surface;
		if (dot(delta, delta) > (travel / steps + tolerance) * (travel / steps + tolerance))
			continue;
		if (all(pixel == evaluatedPixel))
			continue;
		evaluatedPixel = pixel;
		float3 normal;
		float footprint;
		int2 tangentSides;
		if (!RadialNormal(pixel, surface, dimension, normal, footprint, tangentSides))
			continue;
		if (dot(movement, normal) > 0)
			normal = -normal;
		float approach = -dot(movement, normal);
		float startDistance = dot(startPosition - surface, normal) - max(contactOffset, 0);
		if (approach < EPSILON_SWEEP_DISTANCE || startDistance < -EPSILON_CONTACT_PLANE || startDistance > approach)
			continue;
		float t = max(startDistance, 0) / approach;
		float3 contact = lerp(startPosition, endPosition, t) - normal * max(contactOffset, 0);
		float3 tangent = contact - surface;
		if (dot(tangent, tangent) > 4.0f * footprint * footprint || t > hitTime)
			continue;
		if (!RadialPlaneSupported(pixel, surface, normal, dimension, footprint, tangentSides))
			continue;
		hitTime = t;
		hitPosition = contact;
		hitNormal = normal;
		found = true;
	}
	return found;
}
#endif
