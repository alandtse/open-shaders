#ifndef SSPP_CAPSULE_COORDINATES_INCLUDED
#define SSPP_CAPSULE_COORDINATES_INCLUDED
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Actors/ActorCoatingLimits.hlsli"
#include "ScreenSpacePhysicalParticles/Core/Collision/ActorCollision.hlsli"
static const float CoatingCapsuleReferencePad = 12;
static const float CoatingCapsuleFallbackPad = 32;
float3 Extent(SSPPActorCapsule c)
{
	float pad = c.FrameReference.w > 0 ? CoatingCapsuleReferencePad : CoatingCapsuleFallbackPad;
	return float3(c.Radius + pad, c.Radius + pad, length(c.PointB - c.PointA) * .5 + c.Radius + pad);
}
float3x3 Basis(SSPPActorCapsule c)
{
	float3 z = c.PointB - c.PointA;
	z = dot(z, z) > EPSILON_DIVISION_FINE ? normalize(z) : float3(0, 0, 1);
	float3 forward = abs(z.z) > .8 ? float3(c.ForwardX, c.ForwardY, 0) : float3(0, 0, 1);
	if (c.FrameReference.w > 0)
		forward = c.FrameReference.xyz;
	float3 x = cross(forward, z);
	if (dot(x, x) < EPSILON_LENGTH_SQ_DEGENERATE)
		x = cross(abs(z.z) < .9 ? float3(0, 0, 1) : float3(0, 1, 0), z);
	x = normalize(x);
	return float3x3(x, cross(z, x), z);
}
float3 CapsulePoint(float3 p, SSPPActorCapsule c) { return mul(Basis(c), p - (c.PointA + c.PointB) * .5) / Extent(c); }
// Local positions are in bone-oriented capsule space, in world units.
float2 CapsuleUV(float3 p, float halfLength, float radius)
{
	float z = clamp(p.z, -halfLength, halfLength);
	float3 d = p - float3(0, 0, z);
	float nz = d.z * rsqrt(max(dot(d, d), EPSILON_LENGTH_SQ_INVERSE));
	float u = dot(d.xy, d.xy) > EPSILON_LENGTH_SQ_INVERSE ? atan2(d.y, d.x) / 6.28318530718 + .5 : .5;
	return float2(frac(u), saturate((z + radius * nz + halfLength + radius) / (2 * (halfLength + radius))));
}
void CapsuleRay(float2 uv, float halfLength, float radius, out float3 origin, out float3 direction)
{
	float z = uv.y * (2 * (halfLength + radius)) - halfLength - radius;
	origin = float3(0, 0, clamp(z, -halfLength, halfLength));
	float nz = clamp((z - origin.z) / radius, -1, 1);
	float angle = (uv.x - .5) * 6.28318530718;
	float sn, cs;
	sincos(angle, sn, cs);
	direction = float3(float2(cs, sn) * sqrt(saturate(1 - nz * nz)), nz);
}
uint2 CapsulePixel(float3 p, SSPPActorCapsule capsule)
{
	float2 uv = CapsuleUV(p, length(capsule.PointB - capsule.PointA) * .5, capsule.Radius);
	return uint2(min((uint)(uv.x * SSPP_LOOKUP_WIDTH), SSPP_LOOKUP_WIDTH - 1), (uint)round(uv.y * (SSPP_LOOKUP_HEIGHT - 1)));
}
float2 CapsulePixelUV(uint2 pixel) { return float2((pixel.x + .5) / SSPP_LOOKUP_WIDTH, pixel.y / (float)(SSPP_LOOKUP_HEIGHT - 1)); }
// Zero is invalid; nonzero 11-bit coordinates leave 10 bits for shared mesh IDs.
uint PackPaintLocation(float2 uv, uint mesh)
{
	uint2 q = (uint2)1 + round(saturate(uv) * 2046);
	return q.x | (q.y << 11) | (mesh << 22);
}
float2 PaintUV(uint entry) { return (float2(entry & 2047, (entry >> 11) & 2047) - 1) / 2046.0; }
uint PaintMesh(uint entry) { return entry >> 22; }
#endif
