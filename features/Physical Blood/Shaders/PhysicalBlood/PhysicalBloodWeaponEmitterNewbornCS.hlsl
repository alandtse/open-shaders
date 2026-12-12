#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"

#include "ScreenSpacePhysicalParticles/Core/ParticleNewborn.hlsli"

cbuffer PhysicalBloodWeaponEmitterNewborn : register(b4)
{
	uint ExpectedInitializer;
	float VelocityInheritance;
	float BladeBias;
	float RibbonBreakTime;
	SSPPScalarDistribution RibbonLifetime;
};

#define SSPP_ACTOR_RESOURCE_SLOT t10
#include "ScreenSpacePhysicalParticles/Core/Collision/ActorCollision.hlsli"
struct TrailCurve
{
	float4 Base[4], Tip[4];
	float4 Timing;
	float4 Arc[9];
	uint4 Identity;
};
StructuredBuffer<TrailCurve> TrailCurves : register(t9);
float3 CurvePosition(float4 p[4], float u)
{
	float u2 = u * u, u3 = u2 * u;
	return p[0].xyz * (2 * u3 - 3 * u2 + 1) + p[2].xyz * (u3 - 2 * u2 + u) + p[1].xyz * (-2 * u3 + 3 * u2) + p[3].xyz * (u3 - u2);
}
float3 CurveDerivative(float4 p[4], float u)
{
	return p[0].xyz * (6 * u * u - 6 * u) + p[2].xyz * (3 * u * u - 4 * u + 1) + p[1].xyz * (-6 * u * u + 6 * u) + p[3].xyz * (3 * u * u - 2 * u);
}
float CurveCoordinate(TrailCurve curve, float fraction)
{
	float distance = saturate(fraction) * curve.Arc[8].x;
	float previous = 0;
	for (uint i = 1; i <= 32; ++i) {
		float next = curve.Arc[i / 4][i % 4];
		if (next >= distance) {
			float local = (i - 1 + saturate((distance - previous) / max(next - previous, EPSILON_DIVISION_FINE))) / 32.0f;
			return lerp(curve.Timing.x, curve.Timing.y, local);
		}
		previous = next;
	}
	return curve.Timing.y;
}

static const float PHYSICAL_BLOOD_MAX_INHERITED_WEAPON_SPEED = 12000.0f;

float SampleBladeCoordinate(float sampleValue, float bladeBias)
{
	float bias = clamp(bladeBias, -1.0f, 1.0f);
	float sample = saturate(sampleValue);
	float result = sample;
	[branch] if (abs(bias) >= EPSILON_DIVISION_COARSE)
	{
		float exponent = 1.0f + 3.0f * abs(bias);
		result = bias < 0.0f ?
		             pow(sample, exponent) :
		             1.0f - pow(1.0f - sample, exponent);
	}
	return result;
}

void AdvanceHistoricalDroplet(
	float duration,
	float3 acceleration,
	float drag,
	inout float3 position,
	inout float3 velocity)
{
	float k = max(drag, 0.0f);
	float kt = k * duration;
	float decay = exp(-kt);
	float velocityIntegral;
	float accelerationIntegral;
	if (kt < 0.01f) {
		velocityIntegral = duration * (1.0f - kt * 0.5f + kt * kt / 6.0f);
		accelerationIntegral = duration * duration *
		                       (0.5f - kt / 6.0f + kt * kt / 24.0f);
	} else {
		velocityIntegral = (1.0f - decay) / k;
		accelerationIntegral = (duration - velocityIntegral) / k;
	}
	position += velocity * velocityIntegral + acceleration * accelerationIntegral;
	velocity = velocity * decay + acceleration * velocityIntegral;
}

// Delayed births stop before first contact so the normal simulation resolves events next frame.
void CatchUpDroplet(float age, float radius, SSPPSimulationProfile profile, inout float3 position, inout float3 velocity)
{
	uint steps = max(1u, (uint)ceil(age * 120));
	float dt = age / steps;
	for (uint step = 0; step < steps; ++step) {
		float3 end = position, endVelocity = velocity;
		AdvanceHistoricalDroplet(dt, profile.Acceleration, profile.Drag, end, endVelocity);
		float best = 2, t;
		float3 hit, normal;
		float separation = max(radius + profile.SurfaceOffset, 0);
		if ((profile.CollisionMask & SSPP_COLLISION_WORLD_SOLID) != 0) {
			if ((profile.QueryPolicy & SSPP_QUERY_RADIAL_DEPTH) != 0 && SweepRadial(position, end, separation, t, hit, normal))
				best = min(best, t);
			if ((profile.QueryPolicy & SSPP_QUERY_SOLID_HEIGHT) != 0 && SSPP_SweepHeightField(SSPPNewbornSolidHeight, SolidHeightAvailable, SolidHeightCenter, SolidHeightHalfExtent, SolidHeightTexelSize, -1, separation, position, end, hit, normal)) {
				float3 move = end - position;
				t = saturate(dot(hit + float3(0, 0, separation) - position, move) / max(dot(move, move), EPSILON_DIVISION_FINE));
				best = min(best, t);
			}
		}
		if ((profile.CollisionMask & SSPP_COLLISION_WATER) != 0 && (profile.QueryPolicy & SSPP_QUERY_WATER_HEIGHT) != 0 &&
			SSPP_SweepHeightField(SSPPNewbornWaterHeight, WaterHeightAvailable, WaterHeightCenter, WaterHeightHalfExtent, WaterHeightTexelSize, 0, separation, position, end, hit, normal)) {
			float3 move = end - position;
			t = saturate(dot(hit + float3(0, 0, separation) - position, move) / max(dot(move, move), EPSILON_DIVISION_FINE));
			best = min(best, t);
		}
		if ((profile.CollisionMask & SSPP_COLLISION_PLAYER) != 0 && (profile.QueryPolicy & SSPP_QUERY_ACTOR_CAPSULES) != 0) {
			// Freeze the current actor pose so historical substeps do not replay last-frame capsule motion repeatedly.
			if (ActorCount && SSPPWithinActorCollisionRange(position, end, separation, ActorCollisionSphere)) {
				SSPPActorHit hitActor = SSPPQueryActorVolumes(position, end, separation, ActorCount, true);
				if (hitActor.Valid)
					best = min(best, hitActor.Time);
			}
		}
		if (best <= 1) {
			float safe = max(best - .01f / max(length(end - position), .01f), 0);
			float3 stopped = lerp(position, end, safe);
			AdvanceHistoricalDroplet(dt * safe, profile.Acceleration, profile.Drag, position, velocity);
			position = stopped;
			return;
		}
		position = end;
		velocity = endVelocity;
	}
}

float3 StrandVelocity(float3 velocity, uint seed, uint strand, float along)
{
	float speed = length(velocity);
	if (speed < EPSILON_DIVISION_COARSE)
		return velocity;
	float3 forward = velocity / speed;
	float3 right = normalize(cross(abs(forward.z) < .9f ? float3(0, 0, 1) : float3(0, 1, 0), forward));
	float3 up = cross(forward, right);
	float phase = SSPPRandom01(seed, strand, 0u, 91u) * Math::TAU;
	float bend = lerp(.04f, .10f, SSPPRandom01(seed, strand, 0u, 92u));
	float t = along * Math::TAU;
	float2 wave = float2(sin(t + phase), .6f * sin(t * 1.5f + phase * 2));
	return normalize(forward + bend * (right * wave.x + up * wave.y)) * speed;
}

bool InitializeDroplet(uint chunkIndex, uint localOrdinal, out SSPPEmissionChunk chunk, out SSPPParticleReference reference)
{
	SSPPBurstRequest request;
	SSPPParticleTemplate particleTemplate;
	if (!SSPPLoadNewborn(
			chunkIndex,
			localOrdinal,
			ExpectedInitializer,
			chunk,
			request,
			particleTemplate,
			reference))
		return false;

	uint ordinal = chunk.FirstOrdinal + localOrdinal;
	uint strandID = ordinal / 8u;
	bool strand = (request.PayloadID & 0x40000000u) != 0u;
	uint payload = request.PayloadID & 0x3fffffffu;
	if (strand) {
		float4 state = SSPPNewbornVelocityLifetime[reference.ParticleID];
		state.w = max(SSPPSampleDistribution(RibbonLifetime, request.Seed, strandID, 89u, 0u), .1f);
		SSPPNewbornVelocityLifetime[reference.ParticleID] = state;
	}
	if ((request.PayloadID & 0x80000000u) != 0u) {
		if (particleTemplate.SimulationProfile >= SSPPSimulationProfileCount) {
			SSPPRejectNewborn(reference);
			return false;
		}
		float3 position = request.Origin;
		float4 state = SSPPNewbornVelocityLifetime[reference.ParticleID];
		float age = 0;
		if (strand) {
			float h = radians(SSPPSampleDistribution(request.HorizontalAngleDegrees, request.Seed, strandID, 81u, 0u));
			float v = radians(SSPPSampleDistribution(request.VerticalAngleDegrees, request.Seed, strandID, 82u, 0u));
			float speed = max(SSPPSampleDistribution(request.InitialSpeed, request.Seed, strandID, 83u, 0u), 0);
			state.xyz = normalize(request.Forward + request.Right * tan(h) + request.Vertical * tan(v)) * speed;
			float along = float(ordinal % 8u) / 7.0f;
			state.xyz = StrandVelocity(state.xyz, request.Seed, strandID, along);
			float duration = lerp(.045f, .09f, SSPPRandom01(request.Seed, strandID, 0u, 84u));
			age = lerp(.002f, duration, along);
			CatchUpDroplet(age, SSPPNewbornAppearance[reference.ParticleID].x,
				SSPPNewbornSimulationProfiles[particleTemplate.SimulationProfile], position, state.xyz);
		} else {
			float4 drop = SSPPNewbornAppearance[reference.ParticleID];
			drop.x *= lerp(.45f, .95f, SSPPRandom01(request.Seed, ordinal, 0u, 85u));
			SSPPNewbornAppearance[reference.ParticleID] = drop;
		}
		SSPPNewbornPositionAge[reference.ParticleID] = float4(position, age);
		SSPPNewbornVelocityLifetime[reference.ParticleID] = state;
		SSPPNewbornContactData[reference.ParticleID] = 0;
		return true;
	}
	float bladeSample = SSPPRandom01(
		request.Seed, strand ? strandID : ordinal, payload, strand ? 41u : 42u);
	if (strand)
		bladeSample = (strandID % 3u + bladeSample) / 3.0f;
	float bladeU = SampleBladeCoordinate(bladeSample, BladeBias);
	TrailCurve curve = TrailCurves[payload % 256u];
	if (curve.Identity.x != payload || curve.Timing.z <= 0) {
		SSPPRejectNewborn(reference);
		return false;
	}
	float crossing = 1 - saturate(request.EmissionStartPhase) + float(ordinal);
	float fraction = crossing / max(request.EmissionSpan, EPSILON_DIVISION_FINE);
	if (strand) {
		float start = .22f * SSPPRandom01(request.Seed, strandID, 0u, 61u);
		float duration = lerp(.60f, .78f, SSPPRandom01(request.Seed, strandID, 0u, 62u));
		fraction = start + duration * float(ordinal % 8u) / 7.0f;
	}
	uint curveCount = clamp(curve.Identity.y, 1u, 8u);
	float totalDistance = asfloat(curve.Identity.z);
	float remaining = saturate(fraction) * totalDistance;
	for (uint j = 0; j < curveCount; ++j) {
		curve = TrailCurves[(payload + j) % 256u];
		if (curve.Identity.x != payload || curve.Timing.z <= 0) {
			SSPPRejectNewborn(reference);
			return false;
		}
		if (remaining <= curve.Arc[8].x || j + 1u == curveCount)
			break;
		remaining -= curve.Arc[8].x;
	}
	float sweepU = CurveCoordinate(curve, remaining / max(curve.Arc[8].x, EPSILON_DIVISION_FINE));
	float3 spawnPosition = lerp(CurvePosition(curve.Base, sweepU), CurvePosition(curve.Tip, sweepU), bladeU);
	float3 inheritedVelocity = lerp(CurveDerivative(curve.Base, sweepU), CurveDerivative(curve.Tip, sweepU), bladeU) / curve.Timing.z * clamp(VelocityInheritance, 0, .3f);
	if (strand)
		inheritedVelocity = StrandVelocity(inheritedVelocity, request.Seed, strandID,
			float(ordinal % 8u) / 7.0f);
	float inheritedSpeedSquared = dot(inheritedVelocity, inheritedVelocity);
	if (inheritedSpeedSquared >
		PHYSICAL_BLOOD_MAX_INHERITED_WEAPON_SPEED *
			PHYSICAL_BLOOD_MAX_INHERITED_WEAPON_SPEED) {
		inheritedVelocity *= PHYSICAL_BLOOD_MAX_INHERITED_WEAPON_SPEED *
		                     rsqrt(inheritedSpeedSquared);
	}

	float4 positionAge = SSPPNewbornPositionAge[reference.ParticleID];
	float4 velocityLifetime =
		SSPPNewbornVelocityLifetime[reference.ParticleID];
	float age = max(curve.Timing.w - sweepU * curve.Timing.z, 0);
	if (!isfinite(age) || !all(isfinite(spawnPosition)) || !all(isfinite(inheritedVelocity)) || age > 1 || age >= velocityLifetime.w ||
		particleTemplate.SimulationProfile >= SSPPSimulationProfileCount) {
		SSPPRejectNewborn(reference);
		return false;
	}
	SSPPSimulationProfile profile =
		SSPPNewbornSimulationProfiles[particleTemplate.SimulationProfile];
	// SSPP simulates existing particles before initializing newborns, so catch-up is their only integration this frame.
	CatchUpDroplet(age, max(SSPPNewbornAppearance[reference.ParticleID].x, 0), profile, spawnPosition, inheritedVelocity);
	if (!all(isfinite(spawnPosition)) || !all(isfinite(inheritedVelocity))) {
		SSPPRejectNewborn(reference);
		return false;
	}
	positionAge.xyz = spawnPosition;
	positionAge.w = age;
	velocityLifetime.xyz = inheritedVelocity;
	SSPPNewbornPositionAge[reference.ParticleID] = positionAge;
	SSPPNewbornVelocityLifetime[reference.ParticleID] = velocityLifetime;
	SSPPNewbornContactData[reference.ParticleID] = 0.0f;
	if (!strand) {
		float4 drop = SSPPNewbornAppearance[reference.ParticleID];
		drop.x *= lerp(.45f, .95f, SSPPRandom01(request.Seed, ordinal, 0u, 85u));
		SSPPNewbornAppearance[reference.ParticleID] = drop;
	}
	return true;
}

groupshared uint BirthMask, BirthBlock, BirthGeneration;
groupshared float3 BirthPoints[32];
groupshared float2 BirthSizes[32];
[numthreads(32, 1, 1)] void InitializeMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	for (uint first = 0u; first < SSPPEmissionChunkSize; first += 32u) {
		if (lane == 0u) {
			BirthMask = 0u;
			BirthBlock = SSPP_INVALID_ID;
		}
		GroupMemoryBarrierWithGroupSync();
		SSPPEmissionChunk chunk;
		SSPPParticleReference source;
		bool valid = InitializeDroplet(group.x, first + lane, chunk, source);
		bool strand = valid && (SSPPNewbornRequests[chunk.RequestIndex].PayloadID & 0x40000000u) != 0u;
		if (valid && strand)
			InterlockedOr(BirthMask, 1u << lane);
		if (valid && strand) {
			BirthPoints[lane] = SSPPNewbornPositionAge[source.ParticleID].xyz;
			BirthSizes[lane] = SSPPNewbornAppearance[source.ParticleID].xw;
		}
		GroupMemoryBarrierWithGroupSync();
		if (lane == 0u && BirthMask != 0u) {
			uint start = (group.x * 8u + first / 32u) % SSPP_RIBBON_COUNT;
			for (uint probe = 0u; probe < SSPP_RIBBON_COUNT; ++probe) {
				uint block = (start + probe) % SSPP_RIBBON_COUNT, prior;
				InterlockedCompareExchange(Counters[RibbonMeta(block)], 0u, 0xffffffffu, prior);
				if (prior == 0u) {
					BirthBlock = block;
					BirthGeneration = max(Counters[RibbonMeta(block) + 2u] + 1u, 1u);
					break;
				}
			}
		}
		GroupMemoryBarrierWithGroupSync();
		if (valid) {
			if (!strand || BirthBlock == SSPP_INVALID_ID)
				SSPPCompleteNewborn(chunk, source);
			else {
				uint dst = RibbonParticleBase + BirthBlock * 32u + lane;
				SSPPNewbornPositionAge[dst] = SSPPNewbornPositionAge[source.ParticleID];
				SSPPNewbornVelocityLifetime[dst] = SSPPNewbornVelocityLifetime[source.ParticleID];
				SSPPNewbornAppearance[dst] = SSPPNewbornAppearance[source.ParticleID];
				float distance = 0;
				for (uint i = (lane / 8u) * 8u; i < lane; ++i)
					if ((BirthMask & (3u << i)) == (3u << i))
						distance += length(BirthPoints[i + 1u] - BirthPoints[i]);
				float4 appearance = SSPPNewbornAppearance[dst];
				appearance.x = BirthSizes[firstbitlow(BirthMask & (0xffu << ((lane / 8u) * 8u)))].x;
				appearance.z = SSPPRandom01(BirthBlock, BirthGeneration, lane / 8u, 93u);
				appearance.w = distance;
				SSPPNewbornAppearance[dst] = appearance;
				uint4 meta = SSPPNewbornMetadata[source.ParticleID];
				meta.w = BirthGeneration;
				SSPPNewbornMetadata[dst] = meta;
				SSPPNewbornContactData[dst] = float4(0, 0, 0,
					RibbonBreakTime * lerp(.75f, 1.25f, SSPPRandom01(BirthBlock, BirthGeneration, lane, 73u)));
				SSPPParticleAuxState aux = SSPPNewbornAuxiliaryState[source.ParticleID];
				aux.LifecyclePhase = SSPP_LIFECYCLE_DYNAMIC;
				SSPPNewbornAuxiliaryState[dst] = aux;
				InterlockedAdd(Counters[SSPPAllocatedCounter], 1u);
				if (aux.OwnerFeature < SSPPRegisteredFeatureCount)
					InterlockedAdd(Counters[SSPPFeatureLiveCounterBase + aux.OwnerFeature], 1u);
				SSPPRejectNewborn(source);
			}
		}
		DeviceMemoryBarrierWithGroupSync();
		if (lane == 0u && BirthBlock != SSPP_INVALID_ID) {
			Counters[RibbonMeta(BirthBlock) + 1u] = RibbonBrokenLinks(BirthMask, 0x80808080u, 0u);
			Counters[RibbonMeta(BirthBlock) + 2u] = BirthGeneration;
			Counters[RibbonMeta(BirthBlock) + 3u] = asuint(BirthSizes[firstbitlow(BirthMask)].y);
			Counters[RibbonMeta(BirthBlock)] = BirthMask;
		}
		GroupMemoryBarrierWithGroupSync();
	}
}
