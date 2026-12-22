#ifndef SSPP_PARTICLE_FORCES
#define SSPP_PARTICLE_FORCES
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Fields/WindFieldSampling.hlsli"

float SSPPAerodynamicBeta(SSPPSimulationProfile profile)
{
	return profile.MassPerArea > 0.0f && profile.MaterialDensity > 0.0f ?
	           0.5f * max(SSPPAirDensity, 0.0f) * max(profile.AerodynamicDragCoefficient, 0.0f) /
	               (profile.MassPerArea * max(SSPPUnitsPerMeter, EPSILON_DIVISION)) :
	           0.0f;
}

static const float3 SSPP_HASH_SCALE = float3(13.13f, 37.71f, 71.93f);
static const float3 SSPP_HASH_OFFSET = float3(0.17f, 0.53f, 0.89f);

// Drag integration substeps: at most this many per update, scaled by elapsed time at this rate.
static const uint SSPP_MAXIMUM_SUBSTEPS = 16u;
static const float SSPP_SUBSTEPS_PER_SECOND = 120.0f;
// Per-axis turbulence frequencies; the x axis follows one full period per second.
static const float3 SSPP_TURBULENCE_FREQUENCY = float3(Math::TAU, 7.9168135f, 9.2362824f);
static const float SSPP_MINIMUM_FLUTTER_FREQUENCY = 0.01f;
static const float SSPP_SETTLE_RATE = 6.0f;
static const float SSPP_INVERSE_SQRT3 = 0.57735027f;

// Plate integration tuning: spin is capped so a light flake stays readable, and the per-particle
// flutter frequency, amplitude and aerodynamic damping set how it tumbles and settles.
static const float SSPP_PLATE_MAXIMUM_SPIN = 12.0f;
static const float SSPP_PLATE_FREQUENCY_MIN = 2.5f;
static const float SSPP_PLATE_FREQUENCY_MAX = 4.5f;
static const float SSPP_PLATE_FREQUENCY_SEED = 7.13f;
static const float SSPP_PLATE_FLUTTER_AMPLITUDE = 0.8f;
static const float SSPP_PLATE_MAXIMUM_TORQUE = 150.0f;
static const float SSPP_PLATE_ANGULAR_DAMPING = 2.0f;
static const float SSPP_PLATE_SPEED_DAMPING = 0.15f;
static const float SSPP_PLATE_TANGENT_DAMPING = 0.05f;
static const float SSPP_PLATE_NORMAL_DAMPING = 1.5f;

float3 SSPPVariation(float seed)
{
	return frac(seed * SSPP_HASH_SCALE + SSPP_HASH_OFFSET);
}

uint SSPPSubstepCount(float elapsed)
{
	return min(SSPP_MAXIMUM_SUBSTEPS, max(1u, (uint)ceil(elapsed * SSPP_SUBSTEPS_PER_SECOND)));
}

float3 SSPPSphericalAcceleration(float3 position, SSPPSimulationProfile profile)
{
	float3 acceleration = 0;
	[unroll] for (uint index = 0; index < 2; ++index)
	{
		if (index >= profile.SphericalCount)
			break;
		float3 offset = profile.SphericalCenterStrength[index].xyz - position;
		float lengthSquared = dot(offset, offset);
		float inverseLength = rsqrt(max(lengthSquared, EPSILON_LENGTH_SQ_INVERSE));
		float strength = profile.SphericalCenterStrength[index].w;
		[branch] if (profile.SphericalDecay[index] > 0)
			strength *= exp(-profile.SphericalDecay[index] * lengthSquared * inverseLength);
		acceleration += offset * (inverseLength * strength);
	}
	return acceleration;
}

// diagonal stores (xx, yy, zz) and offDiagonal stores (xy, xz, yz); elapsed is seconds.
float3 SSPPApplyDirectionalDrag(float3 velocity, float3 diagonal, float3 offDiagonal, float elapsed)
{
	float3 d = 1.0f + diagonal * elapsed;
	float3 o = offDiagonal * elapsed;
	float3 row0 = float3(d.y * d.z - o.z * o.z, o.y * o.z - o.x * d.z, o.x * o.z - o.y * d.y);
	float3 row1 = float3(row0.y, d.x * d.z - o.y * o.y, o.x * o.y - d.x * o.z);
	float3 row2 = float3(row0.z, row1.z, d.x * d.y - o.x * o.x);
	float determinant = dot(float3(d.x, o.x, o.y), row0);
	return float3(dot(row0, velocity), dot(row1, velocity), dot(row2, velocity)) / max(determinant, 1.0f);
}

float3 SSPPIntegrateParticleForces(float3 position, float3 velocity, float elapsed, SSPPSimulationProfile profile,
	float age = 0.0f, float seed = 0.0f, float4 transportAir = float4(0, 0, 0, 0))
{
	float3 externalAcceleration = profile.Acceleration;
	[branch] if (profile.SphericalCount != 0)
		externalAcceleration += SSPPSphericalAcceleration(position, profile);
	if (profile.FallSpeed <= 0 && (profile.MaterialDensity <= 0.0f || profile.MassPerArea <= 0.0f)) {
		[branch] if (profile.TurbulenceAcceleration > 0.0f)
		{
			float3 phase = frac(seed * SSPP_HASH_SCALE) * Math::TAU;
			float3 frequency = max(profile.FlutterFrequency, SSPP_MINIMUM_FLUTTER_FREQUENCY) * SSPP_TURBULENCE_FREQUENCY;
			velocity += profile.TurbulenceAcceleration * SSPP_INVERSE_SQRT3 *
			            (cos(age * frequency + phase) - cos((age + elapsed) * frequency + phase)) / frequency;
		}
		velocity = (velocity + externalAcceleration * elapsed) * exp(-max(profile.Drag, 0.0f) * elapsed);
		[branch] if (any(profile.LinearDragDiagonal.xyz > 0.0f))
			velocity = SSPPApplyDirectionalDrag(velocity, profile.LinearDragDiagonal.xyz, profile.LinearDragOffDiagonal.xyz, elapsed);
		return velocity;
	}
	float3 wind = transportAir.xyz;
	[branch] if (transportAir.w == 0) wind = SSPPSampleWindField(position);
	[branch] if (profile.FallSpeed > 0)
	{
		wind *= profile.WindInfluence;
		float3 variation = SSPPVariation(seed);
		float3 target = wind;
		target.z -= profile.FallSpeed * (1 + profile.AerodynamicVariation * (2 * variation.x - 1));
		if (profile.FlutterStrength > 0) {
			float3 phase = Math::TAU * (variation + (age + .5f * elapsed) *
														profile.FlutterFrequency * (.7f + .6f * variation.yzx));
			target += sin(phase) * float3(1, 1, .6f) * profile.FlutterStrength *
			          (.15f * SSPPUnitsPerMeter + .2f * length(wind));
		}
		return lerp(target, velocity, exp(-SSPP_SETTLE_RATE * elapsed));
	}

	float3 acceleration = externalAcceleration * (1.0f - max(SSPPAirDensity, 0.0f) / profile.MaterialDensity);
	float beta = SSPPAerodynamicBeta(profile);
	float3 variation = SSPPVariation(seed);
	beta *= 1.0f + profile.AerodynamicVariation * (2.0f * variation.x - 1.0f);
	[branch] if (profile.FlutterStrength > 0.0f && beta > 0.0f)
	{
		float3 phase = Math::TAU * (variation + (age + 0.5f * elapsed) *
													profile.FlutterFrequency * (0.7f + 0.6f * variation.yzx));
		float amplitude = profile.FlutterStrength * (0.2f * length(wind) +
														0.15f * sqrt(length(acceleration) / beta));
		wind += sin(phase) * float3(1.0f, 1.0f, 0.6f) * amplitude;
	}
	uint steps = SSPPSubstepCount(elapsed);
	float delta = elapsed / (float)steps;
	float3 relative = velocity - wind;
	[loop] for (uint step = 0; step < steps; ++step)
	{
		relative += acceleration * (0.5f * delta);
		relative /= 1.0f + beta * length(relative) * delta;
		relative += acceleration * (0.5f * delta);
	}
	return wind + relative;
}

// orientation stores unit normal in xyz and angular speed in w.
float3 SSPPIntegratePlate(float3 wind, float3 velocity, float elapsed, float radius,
	SSPPSimulationProfile profile, float age, float seed, inout float4 orientation)
{
	float beta = SSPPAerodynamicBeta(profile);
	float3 normal = SSPPSafeNormalize(orientation.xyz, float3(0, 0, 1));
	float omega = clamp(orientation.w, -SSPP_PLATE_MAXIMUM_SPIN, SSPP_PLATE_MAXIMUM_SPIN);
	uint steps = SSPPSubstepCount(elapsed);
	float dt = elapsed / steps;
	float3 relative = velocity - wind;
	float phase = frac(seed) * Math::TAU;
	float axisSine, axisCosine;
	sincos(phase, axisSine, axisCosine);
	float3 axis = float3(axisCosine, axisSine, 0);
	float frequency = lerp(SSPP_PLATE_FREQUENCY_MIN, SSPP_PLATE_FREQUENCY_MAX, frac(seed * SSPP_PLATE_FREQUENCY_SEED));
	float3 acceleration = profile.Acceleration * (1.0f - max(SSPPAirDensity, 0.0f) / max(profile.MaterialDensity, 1.0f));
	[loop] for (uint step = 0; step < steps; ++step)
	{
		relative += acceleration * (0.5f * dt);
		float speed = length(relative);
		float3 air = -relative / max(speed, EPSILON_SPEED);
		float incidence = dot(normal, air);
		float alignment = incidence * dot(cross(normal, air), axis);
		float flutter = SSPP_PLATE_FLUTTER_AMPLITUDE * sin((age + (step + 0.5f) * dt) * frequency + phase);
		float torque = min(beta * speed * speed / max(radius, 1.0f), SSPP_PLATE_MAXIMUM_TORQUE) *
		               (alignment + flutter) * max(profile.PlateResponse, 0.0f);
		omega = clamp((omega + torque * dt) / (1.0f + (SSPP_PLATE_ANGULAR_DAMPING + SSPP_PLATE_SPEED_DAMPING * beta * speed) * dt), -SSPP_PLATE_MAXIMUM_SPIN, SSPP_PLATE_MAXIMUM_SPIN);
		float sine, cosine;
		sincos(omega * dt, sine, cosine);
		normal = normalize(normal * cosine + cross(axis, normal) * sine + axis * dot(axis, normal) * (1.0f - cosine));
		float vn = dot(relative, normal);
		float3 tangent = relative - normal * vn;
		relative = tangent / (1.0f + SSPP_PLATE_TANGENT_DAMPING * beta * speed * dt) +
		           normal * (vn / (1.0f + SSPP_PLATE_NORMAL_DAMPING * beta * abs(vn) * dt));
		relative += acceleration * (0.5f * dt);
	}
	orientation = float4(normal, omega);
	return wind + relative;
}

float SSPPSurfaceAirOffset(float3 position)
{
	float offset = 0.0f;
	[unroll] for (uint cascade = 0; cascade < 3; ++cascade)
	{
		float4 mapping = SSPPForceOriginsCellSizes[cascade];
		float3 dimensions = (float3)SSPPForceDimensions(cascade);
		float3 cell = (position - mapping.xyz) / max(mapping.w, EPSILON_DIVISION);
		float3 margin = min(2.0f, dimensions * 0.25f);
		if (all(cell >= margin) && all(cell < dimensions - margin)) {
			float3 border = min(cell, dimensions - cell);
			offset = min(1.5f, 0.75f * min(border.x, min(border.y, border.z))) * mapping.w;
			break;
		}
	}
	return offset;
}

float3 SSPPSampleSurfaceAir(float3 position, float3 normal)
{
	float offset = SSPPSurfaceAirOffset(position);
	return offset > 0 ? SSPPSampleWindField(position + normal * offset) : 0;
}

bool SSPPClearsSurface(float3 velocity, float3 normal, float radius, SSPPSimulationProfile profile)
{
	float gravity = max(-dot(profile.Acceleration, normal), 0);
	float speed = max(dot(velocity, normal), 0);
	float drag = 1.5f * SSPPAerodynamicBeta(profile);
	float rise = drag > EPSILON_DIVISION ? log(1 + drag * speed * speed / max(gravity, EPSILON_DIVISION_COARSE)) / (2 * drag) :
	                                       speed * speed / max(2 * gravity, EPSILON_DIVISION_COARSE);
	return gravity < EPSILON_DIVISION_COARSE || rise >= max(0.5f * radius, 4.0f);
}

bool SSPPPlateClearsSurface(float3 wind, float3 velocity, float3 normal, float radius,
	SSPPSimulationProfile profile, float4 orientation, float age, float seed)
{
	float rise = 0;
	const float stepTime = 1.0f / 30.0f;
	[loop] for (uint step = 0; step < 4; ++step)
	{
		velocity = SSPPIntegratePlate(wind, velocity, stepTime, radius, profile,
			age + step * stepTime, seed, orientation);
		float outwardSpeed = dot(velocity, normal);
		rise += outwardSpeed * stepTime;
		if (rise >= max(0.5f * radius, 4.0f))
			return true;
		if (outwardSpeed <= 0)
			return false;
	}
	return false;
}

bool SSPPTryWakeFromAir(float3 position, float3 normal, float elapsed, SSPPSimulationProfile profile,
	float minimumSpeed, float lift, inout float3 velocity, float3 plateNormal = 0)
{
	if (elapsed <= 0.0f)
		return false;
	float beta = SSPPAerodynamicBeta(profile);
	float lengthSquared = dot(normal, normal);
	if (SSPPForceEnabled == 0u || beta <= 0.0f || !isfinite(lengthSquared) || lengthSquared < EPSILON_LENGTH_SQ_DEGENERATE) {
		velocity = 0.0f;
		return false;
	}
	normal *= rsqrt(lengthSquared);
	float3 wind = SSPPSampleSurfaceAir(position, normal);
	float normalSpeed = dot(wind, normal);
	float3 tangent = wind - normal * normalSpeed;
	float3 target = tangent + normal * (max(normalSpeed, 0.0f) + length(tangent) * max(lift, 0.0f));
	float gravity = max(-dot(profile.Acceleration, normal), 0.0f) *
	                max(1.0f - max(SSPPAirDensity, 0.0f) / profile.MaterialDensity, 0.0f);
	float3 aerodynamicForce = beta * length(target) * target;
	if (profile.PlateResponse > 0.0f) {
		plateNormal = dot(plateNormal, plateNormal) > EPSILON_LENGTH_SQ_DEGENERATE ? plateNormal : normal;
		float faceSpeed = dot(target, plateNormal);
		aerodynamicForce = beta * (0.05f * length(target) * (target - plateNormal * faceSpeed) +
									  1.5f * abs(faceSpeed) * faceSpeed * plateNormal);
	}
	if (dot(aerodynamicForce, normal) <= gravity) {
		velocity = 0;
		return false;
	}
	if (dot(velocity, velocity) == 0.0f && beta * length(target) * dot(target, normal) <= gravity)
		return false;
	uint steps = SSPPSubstepCount(elapsed);
	float delta = elapsed / steps;
	[loop] for (uint step = 0; step < steps; ++step)
	{
		velocity -= normal * (gravity * 0.5f * delta);
		float3 relative = velocity - target;
		velocity = target + relative / (1.0f + beta * length(relative) * delta);
		velocity -= normal * (gravity * 0.5f * delta);
		velocity -= normal * min(dot(velocity, normal), 0.0f);
	}
	return all(isfinite(velocity)) && dot(velocity, velocity) > max(minimumSpeed * minimumSpeed, 1.0f) &&
	       dot(velocity, normal) > 1.0f;
}
#endif
