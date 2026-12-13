#include "ScreenSpacePhysicalParticles/Fields/WindFieldSolver.hlsli"

#include "ScreenSpacePhysicalParticles/Fields/WindFieldCascade.hlsli"
#include "ScreenSpacePhysicalParticles/Fields/WindFieldLattice.hlsli"

#include "Common/Math.hlsli"

struct ForceSource
{
	float3 Position;
	float Radius;
	float3 Force;
	float Impulse;  // 0: directional acceleration, 1: directional impulse.
};
StructuredBuffer<ForceSource> Sources : register(t8);
SamplerState LinearClamp : register(s0);
RWTexture3D<float4> OutputVelocity : register(u0);

static uint3 Dimensions;
static uint3 PreviousDimensions[4];
groupshared uint LocalSourceCount;
// Matches WindField::kMaximumSources: 64 impulses and 32 emitters.
groupshared ForceSource LocalSources[96];

void ReadDimensions()
{
	Dimensions = CascadeOccupancyDimensions(ActiveCascade);
	PreviousDimensions[0] = CascadeVelocityDimensions(0);
	PreviousDimensions[1] = CascadeVelocityDimensions(1);
	PreviousDimensions[2] = CascadeVelocityDimensions(2);
	PreviousDimensions[3] = CascadeVelocityDimensions(3);
}

bool Solid(int3 cell)
{
	if (any(cell < 0) || any(cell >= (int3)Dimensions))
		return false;
	return LoadCascadeSolid(ActiveCascade, cell);
}

#if defined(SSPP_CORE_WIND)
#	include "Common/WindField.hlsli"
#	include "Common/WindUnits.hlsli"

// CoreWindScales.x and .y scale core Wind's ambient and transient components.
float3 SampleAmbientWind(float3 position)
{
	WindField::Components components = WindField::SampleCurrentComponents(position);
	float3 transient = WindField::SampleCurrentTransientImpulses(position).velocity;
	return ((components.baseAmbientVelocity + components.gustVelocity) * CoreWindScales.x + transient * CoreWindScales.y) *
	       WindField::UnitsPerSecondPerFieldSpeed;
}
#else
float3 SampleAmbientWind(float3)
{
	return AmbientVelocity.xyz;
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
			float4 sample = SampleCascadeVelocity(cascade, LinearClamp, uvw);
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
		float sourceTime = source.Impulse > 0.5f ? 1.0f : DeltaTime;
		velocity += source.Force * (falloff * falloff * sourceTime);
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
	float3 velocity = LoadCascadeVelocity(ActiveCascade, dispatchID);
	float3 cellCenter = (float3)dispatchID + 0.5f;
	float4 mapping = CurrentOrigins[ActiveCascade];
	OutputVelocity[dispatchID] = float4(ApplySources(cellCenter, mapping.xyz + cellCenter * mapping.w, velocity), 0.0f);
}
