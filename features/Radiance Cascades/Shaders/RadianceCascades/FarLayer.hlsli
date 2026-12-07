// Lookup of the exterior far layer built by FarUpdateCS. Include after Common.hlsli with
// FarRadiance declared.

#ifndef RC_FAR_LAYER_HLSLI
#define RC_FAR_LAYER_HLSLI

#include "Common/FrameBuffer.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/SkylightingZenith.hlsli"

static const float kFarFadeMargin = 0.05;                          // Mirrors Skylighting::FADE_MARGIN.

// One face of the far layer at uvw, clamped inside the face so filtering never reads its neighbour.
float3 SampleFarFace(float3 uvw, uint face)
{
	float z = clamp(uvw.z * FarDims.z, 0.5, FarDims.z - 0.5) + face * FarDims.z;
	return FarRadiance.SampleLevel(samplerLinearClamp, float3(uvw.xy, z / (6.0 * FarDims.z)), 0);
}

// A tiny surviving weight must not amplify a lone probe at the roof boundary.
static const float kMinCoveredWeight = 0.05;

float3 LoadFarCube(int3 probe, uint3 faces, float3 weights, float aboveHorizon)
{
	const float3 vertical = FarRadiance.Load(int4(probe.xy, probe.z + faces.z * FarDims.z, 0));
	const float3 sideX = FarRadiance.Load(int4(probe.xy, probe.z + faces.x * FarDims.z, 0));
	const float3 sideY = FarRadiance.Load(int4(probe.xy, probe.z + faces.y * FarDims.z, 0));
	float3 L = weights.x * lerp(sideX, min(sideX, vertical), aboveHorizon);
	L += weights.y * lerp(sideY, min(sideY, vertical), aboveHorizon);
	L += weights.z * vertical;
	return L;
}

float3 SampleCoveredFar(float3 uvw, float3 volumeSize, uint3 faces, float3 weights, float roofDepth, float aboveHorizon)
{
	const float3 grid = clamp(uvw * FarDims - 0.5, 0.0, (float3)FarDims - 1.0);
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	float3 sum = 0;
	float weightSum = 0;
	[loop] for (uint k = 0; k < 8; ++k) {
		const int3 offset = int3(k & 1u, (k >> 1u) & 1u, k >> 2u);
		const int3 probe = min(base + offset, (int3)FarDims - 1);
		const float3 tri = 1.0 - abs((float3)offset - f);
		const float weight = tri.x * tri.y * tri.z;
		if (weight <= 0)
			continue;

		const float3 centreMS = ((probe + 0.5) / FarDims - 0.5) * volumeSize + SharedData::skylightingSettings.PosOffset.xyz;
		// Fine Skylighting coverage tags do not correspond to coarse radiance probe centres.
		float probeDepth, probeRoofDepth;
		if (Skylighting::SampleZenith(FarZenithDepth, centreMS, probeDepth, probeRoofDepth) &&
			probeDepth <= probeRoofDepth && probeDepth < roofDepth)
			continue;

		sum += weight * LoadFarCube(probe, faces, weights, aboveHorizon);
		weightSum += weight;
	}
	return sum / max(weightSum, kMinCoveredWeight);
}

float3 FarLightMS(float3 receiverMS, float3 nWS, float3 dWS)
{
	const float3 volumeSize = SkyVolumeSize();
	const float3 cell = volumeSize / FarDims;
	float3 posMS = receiverMS + nWS * cell * 0.5;
	float roofDepth = 0;
	bool covered = false;
	[branch] if (FarZenithEnabled && SharedData::skylightingSettings.ZenithValid) {
		// Use the native receiver bias for classification; the coarse bias can cross a thin roof.
		const float3 nativeCell = volumeSize / max(SharedData::skylightingSettings.ArrayDims, uint3(1, 1, 1));
		const float3 biasedReceiverMS = receiverMS + nWS * nativeCell * 0.5;
		float receiverDepth;
		covered = Skylighting::SampleZenith(FarZenithDepth, biasedReceiverMS, receiverDepth, roofDepth) && receiverDepth > roofDepth;
		if (covered)
			posMS = biasedReceiverMS;
	}

	const float3 uvw = (posMS - SharedData::skylightingSettings.PosOffset.xyz) / volumeSize + 0.5;
	const float3 edge = min(uvw, 1 - uvw);
	const float fade = saturate(min(edge.x, min(edge.y, edge.z)) / kFarFadeMargin);
	const float3 skyFallback = (covered ? 0.0 : FarSky) * ColorManagement::SceneToLinear(Color::Ambient(max(0, SharedData::GetAmbient(dWS))));
	if (fade <= 0)
		return skyFallback;

	const float3 w = dWS * dWS;
	const uint3 faces = uint3(dWS.x >= 0 ? 0 : 1, dWS.y >= 0 ? 2 : 3, dWS.z >= 0 ? 4 : 5);
	[branch] if (covered)
		return SampleCoveredFar(uvw, volumeSize, faces, w, roofDepth, saturate(dWS.z * 4.0)) * fade;

	const float3 vertical = SampleFarFace(uvw, faces.z);
	const float3 sideX = SampleFarFace(uvw, faces.x);
	const float3 sideY = SampleFarFace(uvw, faces.y);
	const float aboveHorizon = saturate(dWS.z * 4.0);
	float3 L = w.x * lerp(sideX, min(sideX, vertical), aboveHorizon);
	L += w.y * lerp(sideY, min(sideY, vertical), aboveHorizon);
	L += w.z * vertical;
	return L * fade + (1 - fade) * skyFallback;
}

float3 FarLight(float3 P, float3 N, float3 direction)
{
	return FarLightMS(FrameBuffer::ViewToWorld(P), normalize(FrameBuffer::ViewToWorld(N, false)), normalize(FrameBuffer::ViewToWorld(direction, false)));
}

#endif
