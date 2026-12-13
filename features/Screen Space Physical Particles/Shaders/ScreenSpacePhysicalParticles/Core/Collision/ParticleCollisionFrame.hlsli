#ifndef SSPP_COLLISION_FRAME_INCLUDED
#define SSPP_COLLISION_FRAME_INCLUDED

// Exact mirror of ParticleRuntime::CollisionFrameConstants.
cbuffer SSPPCollisionFrame : register(b1)
{
	uint RadialDepthAvailable;
	uint SolidHeightAvailable;
	uint WaterHeightAvailable;
	uint ActorCount;

	float2 SolidHeightCenter;
	float SolidHeightHalfExtent;
	float SolidHeightTexelSize;

	float2 WaterHeightCenter;
	float WaterHeightHalfExtent;
	float WaterHeightTexelSize;

	float3 CollisionFramePadding;
	uint CollisionRuleCount;
	float3 RadialOrigin;
	float RadialRange;
	float4 ActorCollisionSphere;
};

#endif
