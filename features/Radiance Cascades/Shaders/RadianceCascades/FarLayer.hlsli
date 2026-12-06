// Lookup of the exterior far layer built by FarUpdateCS. Include after Common.hlsli with
// FarRadiance declared.

#ifndef RC_FAR_LAYER_HLSLI
#define RC_FAR_LAYER_HLSLI

#include "Common/FrameBuffer.hlsli"

float3 SkyVolumeSize() { return max(SharedData::skylightingSettings.ProbeArrayWorldSize, 10000.0) * float3(1, 1, 0.5); }
static const float kFarFadeMargin = 0.05;                          // Mirrors Skylighting::FADE_MARGIN.

// One face of the far layer at uvw, clamped inside the face so filtering never reads its neighbour.
float3 SampleFarFace(float3 uvw, uint face)
{
	float z = clamp(uvw.z * FarDims.z, 0.5, FarDims.z - 0.5) + face * FarDims.z;
	return FarRadiance.SampleLevel(samplerLinearClamp, float3(uvw.xy, z / (6.0 * FarDims.z)), 0);
}

// Far-layer radiance around the surface normal at view-space position P, or 0 outside the volume.
// The lookup is pushed half a far cell along the normal so it reads the air in front of the
// surface rather than cells behind a wall or under the ground.
float3 FarLight(float3 P, float3 N)
{
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 cell = SkyVolumeSize() / FarDims;
	const float3 posMS = FrameBuffer::ViewToWorld(P) + nWS * cell * 0.5;
	const float3 uvw = (posMS - SharedData::skylightingSettings.PosOffset.xyz) / SkyVolumeSize() + 0.5;
	const float3 edge = min(uvw, 1 - uvw);
	const float fade = saturate(min(edge.x, min(edge.y, edge.z)) / kFarFadeMargin);
	if (fade <= 0)
		return 0;

	// Ambient cube: each axis contributes the face it points toward, weighted by the normal squared.
	const float3 w = nWS * nWS;
	float3 L = w.x * SampleFarFace(uvw, nWS.x >= 0 ? 0 : 1);
	L += w.y * SampleFarFace(uvw, nWS.y >= 0 ? 2 : 3);
	L += w.z * SampleFarFace(uvw, nWS.z >= 0 ? 4 : 5);
	return L * fade;
}

#endif
