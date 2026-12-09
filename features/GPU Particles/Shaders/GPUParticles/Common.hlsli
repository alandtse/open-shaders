#ifndef GPU_PARTICLES_COMMON_HLSLI
#define GPU_PARTICLES_COMMON_HLSLI

/// One pool slot; mirrored by GPUParticles::ParticleData in C++ (64 bytes).
struct ParticleData
{
	float3 position;
	float life;
	float3 velocity;
	float maxLife;
	float size;
	float3 color;
	uint instanceSlot;
	float3 padding;
};

/// One live instance's per-frame emit and simulate inputs; mirrored by GPUParticles::InstanceSimData in C++.
struct InstanceSimData
{
	float4 positionAndRadius;
	float4 prevPositionAndSpread;
	float4 directionAndSpeedMin;
	float4 gravityAndSpeedMax;
	float4 lifeAndSurfaceBias;
	float4 halfExtentsAndHeight;
	uint4 slotParams;
	uint4 shapeParams;
};

/// Spawn lanes [prefixStart, prefixEnd) of one dispatch belong to instanceSlot.
struct EmitPrefixEntry
{
	uint prefixEnd;
	uint prefixStart;
	uint instanceSlot;
	uint spawnCount;
};

/// One 64-slot chunk of a live instance's pool range.
struct ActiveSlabChunk
{
	uint chunkBase;
	uint instanceSlot;
};

namespace GPUParticlesPool
{
	static const uint kShapeSphere = 0u;
	static const uint kShapeBox = 1u;
	static const uint kShapeCone = 2u;
	static const uint kShapeCylinder = 3u;
	static const uint kModeVolume = 1u;
	static const uint kModeSurface = 2u;
	/// Shortest particle life; a zero, negative or NaN life would leave its slot neither alive nor free.
	static const float kMinLife = 0.01;
}

#endif
