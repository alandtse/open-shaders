#ifndef SSPP_ACTOR_COLLISION_INCLUDED
#define SSPP_ACTOR_COLLISION_INCLUDED
#include "Common/Math.hlsli"
#include "ScreenSpacePhysicalParticles/Core/Collision/ActorCollisionLimits.hlsli"
struct SSPPActorCapsule
{
	float3 PointA;
	float Radius;
	float3 PointB;
	float InverseDelta;
	float3 PreviousA;
	float ForwardX;
	float3 PreviousB;
	float ForwardY;
	float4 FrameReference;
};
struct SSPPActor
{
	float3 Minimum;
	uint Identity;
	float3 Maximum;
	uint CapsuleCount;
};
struct SSPPActorHit
{
	uint Valid;
	float Time;
	float3 Position;
	float3 CurrentPosition;
	float3 Normal;
	float3 Velocity;
	uint Identity;
	uint Capsule;
};
#ifndef SSPP_ACTOR_RESOURCE_SLOT
#	define SSPP_ACTOR_RESOURCE_SLOT t6
#endif
StructuredBuffer<float4> ActorVolumeData : register(SSPP_ACTOR_RESOURCE_SLOT);
SSPPActor SSPPLoadActor(uint actor)
{
	uint offset = actor * (2 + 5 * SSPP_ACTOR_CAPSULES);
	float4 minimum = ActorVolumeData[offset], maximum = ActorVolumeData[offset + 1];
	SSPPActor result;
	result.Minimum = minimum.xyz;
	result.Identity = asuint(minimum.w);
	result.Maximum = maximum.xyz;
	result.CapsuleCount = asuint(maximum.w);
	return result;
}
SSPPActorCapsule SSPPLoadCapsule(uint actor, uint capsule)
{
	uint offset = actor * (2 + 5 * SSPP_ACTOR_CAPSULES) + 2 + capsule * 5;
	float4 a = ActorVolumeData[offset], b = ActorVolumeData[offset + 1];
	float4 previousA = ActorVolumeData[offset + 2], previousB = ActorVolumeData[offset + 3];
	SSPPActorCapsule result;
	result.PointA = a.xyz;
	result.Radius = a.w;
	result.PointB = b.xyz;
	result.InverseDelta = b.w;
	result.PreviousA = previousA.xyz;
	result.ForwardX = previousA.w;
	result.PreviousB = previousB.xyz;
	result.ForwardY = previousB.w;
	result.FrameReference = ActorVolumeData[offset + 4];
	return result;
}

SSPPActorHit SSPPSweepActorCapsule(float3 start, float3 end, float separation, SSPPActorCapsule capsule)
{
	SSPPActorHit hit = (SSPPActorHit)0;
	hit.Time = 1;
	if (capsule.Radius <= 0)
		return hit;
	float3 ray = end - start;
	float3 da = capsule.PointA - capsule.PreviousA, db = capsule.PointB - capsule.PreviousB;
	float speed = length(ray) + max(length(da), length(db));
	float radius = capsule.Radius + separation;
	float t = 0;
	[loop] for (uint step = 0; step < 32; ++step)
	{
		float3 a = lerp(capsule.PreviousA, capsule.PointA, t), b = lerp(capsule.PreviousB, capsule.PointB, t);
		float3 particleCenter = lerp(start, end, t), axis = b - a;
		float along = saturate(dot(particleCenter - a, axis) / max(dot(axis, axis), EPSILON_DIVISION_FINE));
		float3 center = a + axis * along, delta = particleCenter - center;
		float distance = length(delta);
		if (distance <= radius + 0.01f) {
			hit.Valid = 1;
			hit.Time = t;
			hit.Normal = distance > EPSILON_SWEEP_DISTANCE ? delta / distance : float3(0, 0, 1);
			hit.Position = center + hit.Normal * capsule.Radius;
			hit.CurrentPosition = lerp(capsule.PointA, capsule.PointB, along) + hit.Normal * capsule.Radius;
			hit.Velocity = lerp(da, db, along) * capsule.InverseDelta;
			return hit;
		}
		if (speed < EPSILON_DIVISION)
			break;
		t += (distance - radius) / speed;
		if (t > 1)
			break;
	}
	return hit;
}
bool SSPPWithinActorCollisionRange(float3 start, float3 end, float separation, float4 sphere)
{
	float3 move = end - start;
	float t = saturate(dot(sphere.xyz - start, move) / max(dot(move, move), EPSILON_LENGTH_SQ_INVERSE));
	float3 offset = lerp(start, end, t) - sphere.xyz;
	float radius = sphere.w + separation;
	return sphere.w > 0 && dot(offset, offset) <= radius * radius;
}
SSPPActorHit SSPPQueryActorVolumes(float3 start, float3 end, float separation, uint count, bool freezePose)
{
	SSPPActorHit best = (SSPPActorHit)0;
	best.Time = 1;
	float3 lo = min(start, end) - separation, hi = max(start, end) + separation;
	uint candidates = 0;
	[loop] for (uint i = 0; i < min(count, (uint)SSPP_ACTOR_COLLISION_ACTORS); ++i)
	{
		SSPPActor actor = SSPPLoadActor(i);
		if (actor.CapsuleCount && !any(hi < actor.Minimum) && !any(lo > actor.Maximum))
			candidates |= 1u << i;
	}
	[loop] while (candidates)
	{
		uint i = firstbitlow(candidates);
		candidates &= candidates - 1;
		SSPPActor actor = SSPPLoadActor(i);
		[loop] for (uint j = 0; j < min(actor.CapsuleCount, (uint)SSPP_ACTOR_CAPSULES); ++j)
		{
			SSPPActorCapsule c = SSPPLoadCapsule(i, j);
			if (freezePose) {
				c.PreviousA = c.PointA;
				c.PreviousB = c.PointB;
				c.InverseDelta = 0;
			}
			float3 capLo = min(min(c.PointA, c.PointB), min(c.PreviousA, c.PreviousB)) - c.Radius;
			float3 capHi = max(max(c.PointA, c.PointB), max(c.PreviousA, c.PreviousB)) + c.Radius;
			if (c.Radius <= 0 || any(hi < capLo) || any(lo > capHi))
				continue;
			SSPPActorHit hit = SSPPSweepActorCapsule(start, end, separation, c);
			if (hit.Valid != 0 && (hit.Time > 0 || dot(end - start - hit.Velocity / max(c.InverseDelta, EPSILON_DIVISION), hit.Normal) < 0) && (best.Valid == 0 || hit.Time < best.Time)) {
				best = hit;
				best.Identity = actor.Identity;
				best.Capsule = j;
			}
		}
	}
	return best;
}
SSPPActorHit SSPPQueryActorVolumes(float3 start, float3 end, float separation, uint count)
{
	return SSPPQueryActorVolumes(start, end, separation, count, false);
}
#endif
