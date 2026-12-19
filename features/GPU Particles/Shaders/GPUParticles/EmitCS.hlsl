#include "GPUParticles/Common.hlsli"
#include "GPUParticles/ShapeSampling.hlsli"

RWStructuredBuffer<ParticleData> Particles : register(u0);
RWStructuredBuffer<uint> DeadList : register(u1);
RWStructuredBuffer<uint> DeadCounts : register(u2);

StructuredBuffer<InstanceSimData> Instances : register(t0);
StructuredBuffer<EmitPrefixEntry> Prefix : register(t1);

cbuffer EmitCB : register(b0)
{
	uint TotalSpawns;
	uint PrefixCount;
	uint FrameIndex;
	uint Pad0;
};

static const uint kGroupSize = 64u;
static const uint kNoEntry = 0xFFFFFFFFu;

groupshared uint EntryOfLane[kGroupSize];
groupshared uint ClaimTop[kGroupSize];
groupshared uint ClaimCount[kGroupSize];

uint FindEntry(uint lane)
{
	uint lo = 0u;
	uint hi = PrefixCount - 1u;
	while (lo < hi) {
		const uint mid = (lo + hi) >> 1u;
		if (lane < Prefix[mid].prefixEnd)
			hi = mid;
		else
			lo = mid + 1u;
	}
	const EmitPrefixEntry entry = Prefix[lo];
	return lane >= entry.prefixStart && lane < entry.prefixEnd ? lo : kNoEntry;
}

/// Takes up to `want` free slots of one instance in a single compare-exchange loop for the whole run of lanes.
void Claim(uint deadCountIndex, uint want, out uint top, out uint taken)
{
	top = 0u;
	taken = 0u;
	uint available = 0u;
	InterlockedAdd(DeadCounts[deadCountIndex], 0u, available);
	[allow_uav_condition] while (available != 0u)
	{
		const uint take = min(want, available);
		uint observed = 0u;
		InterlockedCompareExchange(DeadCounts[deadCountIndex], available, available - take, observed);
		if (observed == available) {
			top = available;
			taken = take;
			return;
		}
		available = observed;
	}
}

float3x3 Frame(float3 axis)
{
	const float lengthSquared = dot(axis, axis);
	const float3 z = lengthSquared > 1e-8 ? axis * rsqrt(lengthSquared) : float3(0.0, 0.0, 1.0);
	const float3 up = abs(z.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	const float3 x = normalize(cross(up, z));
	return float3x3(x, cross(z, x), z);
}

float3 SampleShape(InstanceSimData instance, inout uint seed)
{
	GPUParticlesShape shape;
	shape.radius = instance.positionAndRadius.w;
	shape.height = instance.halfExtentsAndHeight.w;
	shape.halfExtents = instance.halfExtentsAndHeight.xyz;
	const uint mode = instance.shapeParams.y;
	const bool both = (mode & (GPUParticlesPool::kModeVolume | GPUParticlesPool::kModeSurface)) == (GPUParticlesPool::kModeVolume | GPUParticlesPool::kModeSurface);
	const bool surface = both ? Random::f1(seed) < instance.lifeAndSurfaceBias.z : (mode & GPUParticlesPool::kModeSurface) != 0u;

	const uint type = instance.shapeParams.x;
	float3 local;
	if (type == GPUParticlesPool::kShapeBox) {
		if (surface)
			local = GPUParticlesShapes::BoxSurface(shape, seed);
		else
			local = GPUParticlesShapes::BoxVolume(shape, seed);
	} else if (type == GPUParticlesPool::kShapeCone) {
		if (surface)
			local = GPUParticlesShapes::ConeSurface(shape, seed);
		else
			local = GPUParticlesShapes::ConeVolume(shape, seed);
	} else if (type == GPUParticlesPool::kShapeCylinder) {
		if (surface)
			local = GPUParticlesShapes::CylinderSurface(shape, seed);
		else
			local = GPUParticlesShapes::CylinderVolume(shape, seed);
	} else if (surface) {
		local = GPUParticlesShapes::SphereSurface(shape, seed);
	} else {
		local = GPUParticlesShapes::SphereVolume(shape, seed);
	}
	return type >= GPUParticlesPool::kShapeBox && type <= GPUParticlesPool::kShapeCylinder ? mul(local, Frame(instance.directionAndSpeedMin.xyz)) : local;
}

float3 ConeDirection(float3 axis, float spread, inout uint seed)
{
	const float cosTheta = 1.0 - saturate(spread) * Random::f1(seed);
	const float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
	const float2 around = GPUParticlesShapes::UnitCircle(seed) * sinTheta;
	return mul(float3(around, cosTheta), Frame(axis));
}

[numthreads(kGroupSize, 1, 1)] void main(uint3 dispatchThreadID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	const uint lane = dispatchThreadID.x;
	const uint entryIndex = lane < TotalSpawns && PrefixCount != 0u ? FindEntry(lane) : kNoEntry;
	EntryOfLane[groupIndex] = entryIndex;
	GroupMemoryBarrierWithGroupSync();

	uint runStart = groupIndex;
	while (entryIndex != kNoEntry && runStart > 0u && EntryOfLane[runStart - 1u] == entryIndex)
		--runStart;
	if (entryIndex != kNoEntry && runStart == groupIndex) {
		uint runLength = 1u;
		while (groupIndex + runLength < kGroupSize && EntryOfLane[groupIndex + runLength] == entryIndex)
			++runLength;
		const InstanceSimData instance = Instances[Prefix[entryIndex].instanceSlot];
		uint top = 0u;
		uint taken = 0u;
		if (instance.shapeParams.w != 0u)
			Claim(instance.slotParams.w, runLength, top, taken);
		ClaimTop[groupIndex] = top;
		ClaimCount[groupIndex] = taken;
	}
	GroupMemoryBarrierWithGroupSync();

	if (entryIndex == kNoEntry)
		return;
	const uint claimIndex = groupIndex - runStart;
	if (claimIndex >= ClaimCount[runStart])
		return;

	const EmitPrefixEntry entry = Prefix[entryIndex];
	const InstanceSimData instance = Instances[entry.instanceSlot];
	const uint slotBase = instance.slotParams.x;
	const uint slot = slotBase + DeadList[slotBase + ClaimTop[runStart] - 1u - claimIndex];
	const uint spawnIndex = lane - entry.prefixStart;

	uint seed = Random::pcg3d(uint3(slot, FrameIndex, spawnIndex)).x;
	const float along = (spawnIndex + 0.5) / max(entry.spawnCount, 1u);

	ParticleData particle;
	particle.position = lerp(instance.prevPositionAndSpread.xyz, instance.positionAndRadius.xyz, along) + SampleShape(instance, seed);
	const float speed = lerp(instance.directionAndSpeedMin.w, instance.gravityAndSpeedMax.w, Random::f1(seed));
	particle.velocity = ConeDirection(instance.directionAndSpeedMin.xyz, instance.prevPositionAndSpread.w, seed) * speed;
	particle.maxLife = max(lerp(instance.lifeAndSurfaceBias.x, instance.lifeAndSurfaceBias.y, Random::f1(seed)), GPUParticlesPool::kMinLife);
	particle.life = GPUParticlesPool::NewbornLife(particle.maxLife * Random::f1(seed) * GPUParticlesPool::kBirthSpread);
	particle.size = lerp(0.75, 1.25, Random::f1(seed));
	particle.color = lerp(0.85, 1.15, Random::f1(seed)).xxx;
	particle.instanceSlot = instance.slotParams.z;
	particle.padding = 0.0.xxx;
	Particles[slot] = particle;
}
