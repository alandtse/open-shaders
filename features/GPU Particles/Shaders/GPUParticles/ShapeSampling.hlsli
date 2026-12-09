#ifndef GPU_PARTICLES_SHAPE_SAMPLING_HLSLI
#define GPU_PARTICLES_SHAPE_SAMPLING_HLSLI

#include "/Shaders/Common/Math.hlsli"
#include "/Shaders/Common/Random.hlsli"

/// Emitter shape sizes in the emitter's local frame; cones and cylinders run from the origin along +Z.
struct GPUParticlesShape
{
	float radius;
	float height;
	float3 halfExtents;
};

namespace GPUParticlesShapes
{
	float3 UnitDirection(inout uint seed)
	{
		const float z = 1.0 - 2.0 * Random::f1(seed);
		const float phi = Math::TAU * Random::f1(seed);
		const float ring = sqrt(saturate(1.0 - z * z));
		return float3(ring * cos(phi), ring * sin(phi), z);
	}

	float3 Uniform3(inout uint seed)
	{
		const float x = Random::f1(seed);
		const float y = Random::f1(seed);
		return float3(x, y, Random::f1(seed));
	}

	float2 UnitDisk(inout uint seed)
	{
		const float r = sqrt(Random::f1(seed));
		const float phi = Math::TAU * Random::f1(seed);
		return r * float2(cos(phi), sin(phi));
	}

	float2 UnitCircle(inout uint seed)
	{
		const float phi = Math::TAU * Random::f1(seed);
		return float2(cos(phi), sin(phi));
	}

	float3 SphereVolume(GPUParticlesShape shape, inout uint seed)
	{
		const float3 direction = UnitDirection(seed);
		return direction * (shape.radius * pow(Random::f1(seed), 1.0 / 3.0));
	}

	float3 SphereSurface(GPUParticlesShape shape, inout uint seed)
	{
		return UnitDirection(seed) * shape.radius;
	}

	float3 BoxVolume(GPUParticlesShape shape, inout uint seed)
	{
		return (Uniform3(seed) * 2.0 - 1.0) * shape.halfExtents;
	}

	/// Uniform per unit area: a face pair is picked by its area, so long faces of a thin box get their share.
	float3 BoxSurface(GPUParticlesShape shape, inout uint seed)
	{
		const float3 extents = max(shape.halfExtents, 1e-5);
		float3 local = (Uniform3(seed) * 2.0 - 1.0) * extents;
		const float3 area = extents.yxx * extents.zzy;
		const float pick = Random::f1(seed) * (area.x + area.y + area.z);
		const float side = Random::f1(seed) < 0.5 ? -1.0 : 1.0;
		if (pick < area.x)
			local.x = side * extents.x;
		else if (pick < area.x + area.y)
			local.y = side * extents.y;
		else
			local.z = side * extents.z;
		return local;
	}

	/// Uniform in volume: the cross-section grows with the square of the height, so the height is cbrt-distributed.
	float3 ConeVolume(GPUParticlesShape shape, inout uint seed)
	{
		const float h = shape.height * pow(Random::f1(seed), 1.0 / 3.0);
		const float radius = shape.height > 0.0 ? shape.radius * h / shape.height : shape.radius;
		return float3(UnitDisk(seed) * radius, h);
	}

	/// Uniform per unit area of the side: the circumference grows with the height, so the height is sqrt-distributed.
	float3 ConeSurface(GPUParticlesShape shape, inout uint seed)
	{
		const float h = shape.height * sqrt(Random::f1(seed));
		const float radius = shape.height > 0.0 ? shape.radius * h / shape.height : shape.radius;
		return float3(UnitCircle(seed) * radius, h);
	}

	float3 CylinderVolume(GPUParticlesShape shape, inout uint seed)
	{
		const float h = shape.height * Random::f1(seed);
		return float3(UnitDisk(seed) * shape.radius, h);
	}

	/// Uniform per unit area over the side and both caps.
	float3 CylinderSurface(GPUParticlesShape shape, inout uint seed)
	{
		const float side = shape.radius * shape.height;
		const float cap = 0.5 * shape.radius * shape.radius;
		const float pick = Random::f1(seed) * (side + 2.0 * cap);
		if (pick < side)
			return float3(UnitCircle(seed) * shape.radius, shape.height * Random::f1(seed));
		return float3(UnitDisk(seed) * shape.radius, pick < side + cap ? 0.0 : shape.height);
	}
}

#endif
