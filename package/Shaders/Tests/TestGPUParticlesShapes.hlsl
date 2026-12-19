#include "/Shaders/GPUParticles/ShapeSampling.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const uint kSamples = 4096;

/// @tags gpuparticles, sampling
[numthreads(1, 1, 1)] void TestGPUParticlesConeVolumeFillsTowardsTheBase() {
	const GPUParticlesShape shape = { 2.0, 10.0, float3(0, 0, 0) };
	uint seed = 1u;
	float meanHeight = 0.0;
	bool inside = true;
	for (uint i = 0; i < kSamples; ++i) {
		const float3 p = GPUParticlesShapes::ConeVolume(shape, seed);
		meanHeight += p.z;
		inside = inside && p.z >= 0.0 && p.z <= shape.height && length(p.xy) <= shape.radius * p.z / shape.height + 1e-4;
	}
	ASSERT(IsTrue, inside);
	ASSERT(IsTrue, abs(meanHeight / kSamples / shape.height - 0.75) < 0.02);
}

	/// @tags gpuparticles, sampling
	[numthreads(1, 1, 1)] void TestGPUParticlesConeSurfaceIsEvenPerArea()
{
	const GPUParticlesShape shape = { 2.0, 10.0, float3(0, 0, 0) };
	uint seed = 2u;
	float meanHeight = 0.0;
	bool onSide = true;
	for (uint i = 0; i < kSamples; ++i) {
		const float3 p = GPUParticlesShapes::ConeSurface(shape, seed);
		meanHeight += p.z;
		onSide = onSide && abs(length(p.xy) - shape.radius * p.z / shape.height) < 1e-4;
	}
	ASSERT(IsTrue, onSide);
	ASSERT(IsTrue, abs(meanHeight / kSamples / shape.height - 2.0 / 3.0) < 0.02);
}

/// @tags gpuparticles, sampling
[numthreads(1, 1, 1)] void TestGPUParticlesBoxSurfaceWeighsFacesByArea() {
	const GPUParticlesShape shape = { 0.0, 0.0, float3(10.0, 1.0, 1.0) };
	uint seed = 3u;
	uint endCaps = 0;
	bool onSurface = true;
	for (uint i = 0; i < kSamples; ++i) {
		const float3 p = GPUParticlesShapes::BoxSurface(shape, seed);
		const float3 gap = shape.halfExtents - abs(p);
		endCaps += gap.x < 1e-4 ? 1u : 0u;
		onSurface = onSurface && min(gap.x, min(gap.y, gap.z)) < 1e-4 && all(gap > -1e-4);
	}
	ASSERT(IsTrue, onSurface);
	ASSERT(IsTrue, abs(float(endCaps) / kSamples - 1.0 / 21.0) < 0.015);
}

	/// @tags gpuparticles, sampling
	[numthreads(1, 1, 1)] void TestGPUParticlesCylinderSurfaceIncludesCaps()
{
	const GPUParticlesShape shape = { 1.0, 1.0, float3(0, 0, 0) };
	uint seed = 4u;
	uint caps = 0;
	bool onSurface = true;
	for (uint i = 0; i < kSamples; ++i) {
		const float3 p = GPUParticlesShapes::CylinderSurface(shape, seed);
		const bool cap = p.z == 0.0 || p.z == shape.height;
		caps += cap ? 1u : 0u;
		onSurface = onSurface && (cap ? length(p.xy) <= shape.radius + 1e-4 : abs(length(p.xy) - shape.radius) < 1e-4);
	}
	ASSERT(IsTrue, onSurface);
	ASSERT(IsTrue, abs(float(caps) / kSamples - 0.5) < 0.03);
}

/// @tags gpuparticles, sampling
[numthreads(1, 1, 1)] void TestGPUParticlesSphereShapes() {
	const GPUParticlesShape shape = { 4.0, 0.0, float3(0, 0, 0) };
	uint seed = 5u;
	uint innerHalf = 0;
	bool onSurface = true;
	float3 meanDirection = 0.0;
	for (uint i = 0; i < kSamples; ++i) {
		const float3 s = GPUParticlesShapes::SphereSurface(shape, seed);
		onSurface = onSurface && abs(length(s) - shape.radius) < 1e-3;
		meanDirection += s / shape.radius;
		innerHalf += length(GPUParticlesShapes::SphereVolume(shape, seed)) < 0.5 * shape.radius ? 1u : 0u;
	}
	ASSERT(IsTrue, onSurface);
	ASSERT(IsTrue, length(meanDirection / kSamples) < 0.05);
	ASSERT(IsTrue, abs(float(innerHalf) / kSamples - 0.125) < 0.02);
}

	/// @tags gpuparticles, sampling
	[numthreads(1, 1, 1)] void TestGPUParticlesDegenerateShapesStayFinite()
{
	const GPUParticlesShape shape = { 0.0, 0.0, float3(0, 0, 0) };
	uint seed = 6u;
	bool finite = true;
	for (uint i = 0; i < 64; ++i) {
		const float3 p = GPUParticlesShapes::ConeVolume(shape, seed) + GPUParticlesShapes::ConeSurface(shape, seed) +
		                 GPUParticlesShapes::CylinderVolume(shape, seed) + GPUParticlesShapes::CylinderSurface(shape, seed) +
		                 GPUParticlesShapes::BoxSurface(shape, seed) + GPUParticlesShapes::SphereVolume(shape, seed);
		finite = finite && all(isfinite(p));
	}
	ASSERT(IsTrue, finite);
}
