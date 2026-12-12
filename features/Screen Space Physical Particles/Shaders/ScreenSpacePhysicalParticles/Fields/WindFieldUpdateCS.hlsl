#include "ScreenSpacePhysicalParticles/Fields/WindFieldSolver.hlsli"

#include "ScreenSpacePhysicalParticles/Fields/WindFieldLattice.hlsli"

#include "Common/Math.hlsli"

Texture3D<float4> PreviousVelocity0 : register(t0);
Texture3D<float4> PreviousVelocity1 : register(t1);
Texture3D<float4> PreviousVelocity2 : register(t2);
Texture3D<float4> PreviousVelocity3 : register(t3);
Texture3D<uint> Occupancy0 : register(t4);
Texture3D<uint> Occupancy1 : register(t5);
Texture3D<uint> Occupancy2 : register(t6);
Texture3D<uint> Occupancy3 : register(t7);

struct ForceSource
{
	float3 Position;
	float Radius;
	float3 Force;
	float Impulse;  // 0: directional acceleration, 1: directional impulse, 2: radial impulse.
};
StructuredBuffer<ForceSource> Sources : register(t8);
SamplerState LinearClamp : register(s0);
RWTexture3D<float4> OutputVelocity : register(u0);

static uint3 Dimensions;
static uint3 PreviousDimensions[4];
groupshared uint LocalSourceCount;
// Matches WindField::kMaximumSources: 64 impulses, 32 emitters, four weather gusts.
groupshared ForceSource LocalSources[100];

void ReadDimensions()
{
	if (ActiveCascade == 0)
		Occupancy0.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else if (ActiveCascade == 1)
		Occupancy1.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else if (ActiveCascade == 2)
		Occupancy2.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else
		Occupancy3.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	PreviousVelocity0.GetDimensions(PreviousDimensions[0].x, PreviousDimensions[0].y, PreviousDimensions[0].z);
	PreviousVelocity1.GetDimensions(PreviousDimensions[1].x, PreviousDimensions[1].y, PreviousDimensions[1].z);
	PreviousVelocity2.GetDimensions(PreviousDimensions[2].x, PreviousDimensions[2].y, PreviousDimensions[2].z);
	PreviousVelocity3.GetDimensions(PreviousDimensions[3].x, PreviousDimensions[3].y, PreviousDimensions[3].z);
}

bool Solid(int3 cell)
{
	if (any(cell < 0) || any(cell >= (int3)Dimensions))
		return false;
	if (ActiveCascade == 0)
		return Occupancy0.Load(int4(cell, 0)) != 0;
	if (ActiveCascade == 1)
		return Occupancy1.Load(int4(cell, 0)) != 0;
	if (ActiveCascade == 2)
		return Occupancy2.Load(int4(cell, 0)) != 0;
	return Occupancy3.Load(int4(cell, 0)) != 0;
}

#if defined(SSPP_CORE_WIND)
#	include "Common/WindField.hlsli"
#	include "Common/WindUnits.hlsli"

// AmbientGusts.z and .w scale core Wind's ambient and transient components.
float3 SampleAmbientWind(float3 position)
{
	WindField::Components components = WindField::SampleCurrentComponents(position);
	float3 transient = WindField::SampleCurrentTransientImpulses(position).velocity;
	return ((components.baseAmbientVelocity + components.gustVelocity) * AmbientGusts.z + transient * AmbientGusts.w) *
	       WindField::UnitsPerSecondPerFieldSpeed;
}
#else
// position is absolute world space; AmbientVelocity.w is a periodic simulation clock.
float3 SampleAmbientWind(float3 position)
{
	float3 mean = AmbientVelocity.xyz;
	if (AmbientGusts.x == 0.0f || dot(mean, mean) < EPSILON_DIVISION_FINE)
		return mean;
	float2 forward = mean.xy * rsqrt(max(dot(mean.xy, mean.xy), EPSILON_DIVISION_FINE));
	float2 sideways = float2(-forward.y, forward.x);
	float2 q = float2(dot(position.xy, forward), dot(position.xy, sideways)) * AmbientGusts.y;
	float t = AmbientVelocity.w;
	float3 waves = sin(Math::TAU * float3(
									   q.y + 137.0f * t,
									   0.43f * q.y + 0.11f * position.z * AmbientGusts.y + 223.0f * t + 0.37f,
									   0.71f * q.x - 397.0f * t + 0.61f));
	float3 crosswind = float3(-mean.y, mean.x, 0.0f);
	return mean * (1.0f + AmbientGusts.x * (0.55f * waves.x + 0.25f * waves.y)) +
	       crosswind * (AmbientGusts.x * 0.35f * waves.z);
}
#endif

float3 SamplePrevious(float3 position, float3 ambient)
{
	if (PreviousValid == 0)
		return ambient;
	float3 velocity = 0.0f;
	float remaining = 1.0f;
	[unroll] for (uint cascade = 0; cascade < 4; ++cascade)
	{
		float4 mapping = PreviousOrigins[cascade];
		float3 cells = (position - mapping.xyz) / mapping.w;
		float weight = WindFieldBlendWeight(cells, PreviousDimensions[cascade]);
		if (weight > 0.0f) {
			float3 uvw = cells / (float3)PreviousDimensions[cascade];
			float4 sample;
			if (cascade == 0)
				sample = PreviousVelocity0.SampleLevel(LinearClamp, uvw, 0);
			else if (cascade == 1)
				sample = PreviousVelocity1.SampleLevel(LinearClamp, uvw, 0);
			else if (cascade == 2)
				sample = PreviousVelocity2.SampleLevel(LinearClamp, uvw, 0);
			else
				sample = PreviousVelocity3.SampleLevel(LinearClamp, uvw, 0);
			float fluidWeight = 1.0f - saturate(sample.w);
			float3 localVelocity = fluidWeight > EPSILON_FLUID_WEIGHT ? sample.xyz / max(fluidWeight, EPSILON_FLUID_WEIGHT) : 0.0f;
			velocity += localVelocity * (remaining * weight);
			remaining *= 1.0f - weight;
			if (remaining <= 0.0f)
				return velocity;
		}
	}
	return velocity + remaining * ambient;
}

bool SegmentBlocked(float3 start, float3 destination)
{
	float3 delta = destination - start;
	int3 cell = (int3)floor(start);
	int3 endCell = (int3)floor(destination);
	int3 step = int3(delta.x >= 0.0f ? 1 : -1, delta.y >= 0.0f ? 1 : -1, delta.z >= 0.0f ? 1 : -1);
	float3 inverseDelta = rcp(max(abs(delta), EPSILON_DIVISION_FINE));
	float3 boundary = (float3)cell + float3(step.x > 0, step.y > 0, step.z > 0);
	float3 next = abs(boundary - start) * inverseDelta;
	[loop] for (uint index = 0; index < Dimensions.x + Dimensions.y + Dimensions.z; ++index)
	{
		if (all(cell == endCell))
			return false;
		if (next.x <= next.y && next.x <= next.z) {
			cell.x += step.x;
			next.x += inverseDelta.x;
		} else if (next.y <= next.z) {
			cell.y += step.y;
			next.y += inverseDelta.y;
		} else {
			cell.z += step.z;
			next.z += inverseDelta.z;
		}
		if (any(cell < 0) || any(cell >= (int3)Dimensions))
			return false;
		if (Solid(cell))
			return true;
	}
	return true;
}

float3 ClampSpeed(float3 velocity)
{
	float speedSquared = dot(velocity, velocity);
	return velocity * min(1.0f, MaximumSpeed * rsqrt(max(speedSquared, EPSILON_LENGTH_SQ_INVERSE)));
}

bool ResolveSurfaceSource(inout ForceSource source)
{
	float4 mapping = CurrentOrigins[ActiveCascade];
	float3 position = (source.Position - mapping.xyz) / mapping.w;
	int3 cell = (int3)floor(position);
	if (!Solid(cell))
		return true;
	const int3 directions[6] = {
		int3(1, 0, 0), int3(-1, 0, 0), int3(0, 1, 0),
		int3(0, -1, 0), int3(0, 0, 1), int3(0, 0, -1)
	};
	float nearest = 1.0e10f;
	float3 resolved = position;
	[unroll] for (uint face = 0; face < 6; ++face)
	{
		int3 neighbor = cell + directions[face];
		if (any(neighbor < 0) || any(neighbor >= (int3)Dimensions) || Solid(neighbor))
			continue;
		float3 candidate = clamp(position, (float3)neighbor + 0.01f, (float3)neighbor + 0.99f);
		float distanceSquared = dot(candidate - position, candidate - position);
		if (distanceSquared < nearest) {
			nearest = distanceSquared;
			resolved = candidate;
		}
	}
	if (nearest == 1.0e10f)
		return false;
	source.Position = mapping.xyz + resolved * mapping.w;
	return true;
}

void GatherSources(uint3 groupID, uint groupIndex, bool impulses)
{
	float4 mapping = CurrentOrigins[ActiveCascade];
	float3 tileMinimum = mapping.xyz + (float3)(groupID * 4) * mapping.w;
	float3 tileMaximum = tileMinimum + 4.0f * mapping.w;
	if (groupIndex == 0)
		LocalSourceCount = 0;
	GroupMemoryBarrierWithGroupSync();
	[loop] for (uint sourceIndex = groupIndex; sourceIndex < SourceCount; sourceIndex += 64)
	{
		ForceSource source = Sources[sourceIndex];
		if ((source.Impulse > 0.5f) != impulses)
			continue;
		float radius = max(source.Radius, mapping.w);
		float3 offset = source.Position - clamp(source.Position, tileMinimum, tileMaximum);
		float candidateRadius = radius + mapping.w;
		if (dot(offset, offset) >= candidateRadius * candidateRadius || !ResolveSurfaceSource(source))
			continue;
		offset = source.Position - clamp(source.Position, tileMinimum, tileMaximum);
		if (dot(offset, offset) < radius * radius) {
			uint localIndex;
			InterlockedAdd(LocalSourceCount, 1, localIndex);
			LocalSources[localIndex] = source;
		}
	}
	GroupMemoryBarrierWithGroupSync();
}

float3 ApplySources(float3 cellCenter, float3 position, float3 velocity)
{
	float4 mapping = CurrentOrigins[ActiveCascade];
	[loop] for (uint localSource = 0; localSource < LocalSourceCount; ++localSource)
	{
		ForceSource source = LocalSources[localSource];
		float radius = max(source.Radius, mapping.w);
		float3 offset = position - source.Position;
		float distanceSquared = dot(offset, offset);
		if (distanceSquared >= radius * radius)
			continue;
		float3 sourceCell = (source.Position - mapping.xyz) / mapping.w;
		if (SegmentBlocked(cellCenter, sourceCell))
			continue;
		float falloff = 1.0f - distanceSquared / (radius * radius);
		float sourceTime = source.Impulse > 0.5f ? ImpulseScale : DeltaTime;
		float3 force = source.Impulse > 1.5f ?
		                   offset * (source.Force.x * rsqrt(max(distanceSquared, EPSILON_DIVISION_FINE))) :
		                   source.Force;
		velocity += force * (falloff * falloff * sourceTime);
	}
	velocity = ClampSpeed(velocity);
	int3 cell = (int3)floor(cellCenter);
	if (Solid(cell + int3(velocity.x >= 0.0f ? 1 : -1, 0, 0)))
		velocity.x = 0.0f;
	if (Solid(cell + int3(0, velocity.y >= 0.0f ? 1 : -1, 0)))
		velocity.y = 0.0f;
	if (Solid(cell + int3(0, 0, velocity.z >= 0.0f ? 1 : -1)))
		velocity.z = 0.0f;
	return velocity;
}

[numthreads(4, 4, 4)] void Main(uint3 groupThreadID : SV_GroupThreadID, uint3 groupID : SV_GroupID, uint groupIndex : SV_GroupIndex) {
	ReadDimensions();
	uint3 tile = groupID;
	uint3 dispatchID = tile * 4 + groupThreadID;
	float4 mapping = CurrentOrigins[ActiveCascade];
	GatherSources(tile, groupIndex, false);
	if (any(dispatchID >= Dimensions))
		return;
	int3 cell = (int3)dispatchID;
	if (Solid(cell)) {
		OutputVelocity[dispatchID] = float4(0, 0, 0, 1);
		return;
	}
	float3 cellCenter = (float3)dispatchID + 0.5f;
	float3 position = mapping.xyz + cellCenter * mapping.w;
	float3 ambient = SampleAmbientWind(position);
	float3 initial = ClampSpeed(SamplePrevious(position, ambient));
	float3 departureCell = cellCenter - initial * (DeltaTime / mapping.w);
	float3 velocity = SegmentBlocked(cellCenter, departureCell) ?
	                      initial :
	                      SamplePrevious(mapping.xyz + departureCell * mapping.w, ambient);
	[branch] if (Diffusion > 0.0f)
	{
		float3 neighbors = 0.0f;
		uint neighborCount = 0;
		const int3 offsets[6] = {
			int3(1, 0, 0), int3(-1, 0, 0), int3(0, 1, 0),
			int3(0, -1, 0), int3(0, 0, 1), int3(0, 0, -1)
		};
		[unroll] for (uint neighbor = 0; neighbor < 6; ++neighbor)
		{
			if (!Solid(cell + offsets[neighbor])) {
				neighbors += SamplePrevious(position + (float3)offsets[neighbor] * mapping.w, ambient);
				++neighborCount;
			}
		}
		velocity += Diffusion * (neighbors - (float)neighborCount * initial);
	}
	[branch] if (Damping < 1.0f)
	{
		velocity = ambient + (velocity - ambient) * Damping;
	}
	OutputVelocity[dispatchID] = float4(ApplySources(cellCenter, position, velocity), 0.0f);
}

	[numthreads(4, 4, 4)] void InjectMain(uint3 groupThreadID : SV_GroupThreadID, uint3 groupID : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
	ReadDimensions();
	uint3 tile = groupID;
	uint3 dispatchID = tile * 4 + groupThreadID;
	GatherSources(tile, groupIndex, true);
	if (any(dispatchID >= Dimensions))
		return;
	if (Solid((int3)dispatchID)) {
		OutputVelocity[dispatchID] = float4(0, 0, 0, 1);
		return;
	}
	float3 velocity;
	if (ActiveCascade == 0)
		velocity = PreviousVelocity0.Load(int4(dispatchID, 0)).xyz;
	else if (ActiveCascade == 1)
		velocity = PreviousVelocity1.Load(int4(dispatchID, 0)).xyz;
	else if (ActiveCascade == 2)
		velocity = PreviousVelocity2.Load(int4(dispatchID, 0)).xyz;
	else
		velocity = PreviousVelocity3.Load(int4(dispatchID, 0)).xyz;
	float3 cellCenter = (float3)dispatchID + 0.5f;
	float4 mapping = CurrentOrigins[ActiveCascade];
	OutputVelocity[dispatchID] = float4(ApplySources(cellCenter, mapping.xyz + cellCenter * mapping.w, velocity), 0.0f);
}
