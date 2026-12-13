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

float3 SSPPRestingNormal(float3 normal, float seed, bool water)
{
	float3 n = dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE ? normalize(normal) : float3(0, 0, 1);
	float3 axis = abs(n.z) < SSPP_VERTICAL_REFERENCE ? float3(0, 0, 1) : float3(0, 1, 0);
	float3 right = normalize(cross(axis, n));
	float sine, cosine;
	sincos(seed * Math::TAU, sine, cosine);
	float3 up = -right * sine + cross(n, right) * cosine;
	float tiltSine, tiltCosine;
	sincos(water ? 0 : SSPPRestingTilt(seed), tiltSine, tiltCosine);
	return normalize(n * tiltCosine - up * tiltSine);
}
#endif
