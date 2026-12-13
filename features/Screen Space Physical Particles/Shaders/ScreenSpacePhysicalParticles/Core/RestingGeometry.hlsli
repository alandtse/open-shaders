#ifndef SSPP_RESTING_GEOMETRY
#define SSPP_RESTING_GEOMETRY
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleMarkers.hlsli"

static const float SSPP_RESTING_HASH_SCALE = 127.1f;
static const float SSPP_RESTING_HASH_OFFSET = 311.7f;
static const float SSPP_RESTING_HASH_MULTIPLIER = 43758.5453f;
// Largest tilt off the surface normal a resting particle settles at, about 8 degrees.
static const float SSPP_RESTING_MAXIMUM_TILT = 0.13962634f;

float SSPPRestingTilt(float seed)
{
	return (frac(sin(seed * SSPP_RESTING_HASH_SCALE + SSPP_RESTING_HASH_OFFSET) * SSPP_RESTING_HASH_MULTIPLIER) * 2.0f - 1.0f) *
	       SSPP_RESTING_MAXIMUM_TILT;
}

// Tangent frame of the rotation about a surface normal: the normal it settled on and the rotated right/up axes.
void SSPPRestingBasis(float3 normal, float seed, out float3 basisNormal, out float3 basisRight, out float3 basisUp)
{
	basisNormal = all(isfinite(normal)) && dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE ? normalize(normal) : float3(0, 0, 1);
	float3 axis = abs(basisNormal.z) < SSPP_VERTICAL_REFERENCE ? float3(0, 0, 1) : float3(0, 1, 0);
	float3 right = normalize(cross(axis, basisNormal));
	float sine, cosine;
	sincos(seed * Math::TAU, sine, cosine);
	basisRight = right * cosine + cross(basisNormal, right) * sine;
	basisUp = -right * sine + cross(basisNormal, right) * cosine;
}

// Sine and cosine of the tilt off the surface normal.
float2 SSPPRestingTiltSinCos(float seed, bool water)
{
	float sine, cosine;
	sincos(water ? 0 : SSPPRestingTilt(seed), sine, cosine);
	return float2(sine, cosine);
}

float3 SSPPRestingNormal(float3 normal, float seed, bool water)
{
	float3 basisNormal, basisRight, basisUp;
	SSPPRestingBasis(normal, seed, basisNormal, basisRight, basisUp);
	float2 tilt = SSPPRestingTiltSinCos(seed, water);
	return normalize(basisNormal * tilt.y - basisUp * tilt.x);
}
#endif
