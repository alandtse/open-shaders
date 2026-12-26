#ifndef SSPP_SMOKE_VOLUME_INCLUDED
#define SSPP_SMOKE_VOLUME_INCLUDED

#include "ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolumeMath.hlsli"

// Matches SmokeVolumes::Constants. Every position is relative to VolumeOrigin, the grid's lowest corner.
cbuffer SmokeVolumeConstants : register(b4)
{
	float3 VolumeOrigin;
	float NearFadeDistance;
	float3 VoxelSize;
	float Jitter;
	float3 BoxMin;
	uint PuffCount;
	float3 BoxMax;
	float ExtinctionScale;
	uint3 GridSize;
	uint StepLimit;
	float NoiseFrequency;
	float Erosion;
	float Churn;
	float Albedo;
	float SunScatter;
	float PointLightScatter;
	uint SceneGammaTarget;
	uint ApplyLightFootprint;
	float4 FogParameters, FogNearColor, FogFarColor;
};

struct SmokePuff
{
	float3 Center;
	float Radius;
	float Opacity;
	float Seed;
	float Age;
	float Padding;
};

#endif
