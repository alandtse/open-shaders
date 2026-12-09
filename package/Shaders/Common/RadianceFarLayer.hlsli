// Lookup of the exterior far layer built by FarUpdateCS. Include after Common.hlsli with
// FarRadiance declared.

#ifndef RC_FAR_LAYER_HLSLI
#define RC_FAR_LAYER_HLSLI

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/SkylightingZenith.hlsli"

static const float kFarFadeMargin = 0.05;  // Mirrors Skylighting::FADE_MARGIN.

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

// Fractional roof coverage from the native zenith capture. Bilinear depth comparisons,
// rather than a filtered depth, keep discontinuities from producing fictitious roofs.
float FarCoveredAt(float3 zenith, float fade, inout float2 roof)
{
	const float2 uv = float2(zenith.x, -zenith.y) * 0.5 + 0.5;
	if (any(uv <= 0) || any(uv >= 1) || zenith.z <= 0 || zenith.z >= 1)
		return -1.0;
	uint2 dims;
	FarZenithDepth.GetDimensions(dims.x, dims.y);
	const float2 t = uv * dims - 0.5;
	const int2 i = (int2)floor(t);
	const float2 f = t - i;
	const int2 hi = (int2)dims - 1;
	const float4 depth = float4(
		FarZenithDepth.Load(int3(clamp(i, 0, hi), 0)),
		FarZenithDepth.Load(int3(clamp(i + int2(1, 0), 0, hi), 0)),
		FarZenithDepth.Load(int3(clamp(i + int2(0, 1), 0, hi), 0)),
		FarZenithDepth.Load(int3(clamp(i + int2(1, 1), 0, hi), 0)));
	const float4 w = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y);
	const float4 covered = saturate((zenith.z - depth) / fade) * w;
	const float sum = dot(covered, float4(1, 1, 1, 1));
	roof += float2(dot(covered, depth), sum);
	return sum;
}

float FarCoveredShare(float3 receiverMS, float jitter, out float roofDepth)
{
	float receiverDepth;
	if (!Skylighting::SampleZenith(FarZenithDepth, receiverMS, receiverDepth, roofDepth))
		return -1.0;
	const float4x4 m = SharedData::skylightingSettings.ZenithViewProj;
	const float3 centre = Skylighting::ZenithProject(receiverMS);
	const float3 axisX = mul(m, float4(1, 0, 0, 0)).xyz;
	const float3 axisY = mul(m, float4(0, 1, 0, 0)).xyz;
	const float fade = max(abs(mul(m, float4(0, 0, 1, 0)).z) * 16.0, 1e-8);
	float covered = 0;
	float count = 0;
	float2 roof = 0;
	[loop] for (uint k = 0; k < 8; ++k)
	{
		const float r = 96.0 * sqrt((k + 0.5) / 8.0);
		const float a = k * 2.39996323 + jitter * Math::TAU;
		const float share = FarCoveredAt(centre + r * (cos(a) * axisX + sin(a) * axisY), fade, roof);
		if (share >= 0) {
			covered += share;
			count += 1;
		}
	}
	const float centreCovered = saturate((receiverDepth - roofDepth) / fade);
	// Keep a centre sample so a small roof or a capture boundary cannot disappear entirely.
	roof += float2(roofDepth * centreCovered, centreCovered);
	roofDepth = roof.y > 1e-6 ? roof.x / roof.y : roofDepth;
	return saturate((covered + centreCovered) / (count + 1.0));
}

// Accumulate the two coverage classes separately, not a shifted trilinear lookup (which can
// reintroduce rejected corners). Unknown coverage is used only as a fallback, not mixed into
// known-compatible samples. A tiny surviving weight is not allowed to amplify a lone probe.
float3 SampleCoverageFar(float3 uvw, float3 phase, float3 volumeSize, float3 posMS, float3 nWS,
	uint3 faces, float3 weights, float roofDepth, float covered, float aboveHorizon)
{
	const float3 grid = clamp((uvw + phase) * FarDims - 0.5, 0.0, (float3)FarDims - 1.0);
	const int3 base = (int3)floor(grid);
	const float3 f = grid - base;
	float3 openSum = 0, coveredSum = 0, unknownSum = 0;
	float openWeight = 0, coveredWeight = 0, unknownWeight = 0;
	float totalWeight = 0;
	[loop] for (uint k = 0; k < 8; ++k)
	{
		const int3 o = int3(k & 1u, (k >> 1u) & 1u, k >> 2u);
		const int3 probe = min(base + o, (int3)FarDims - 1);
		const float3 tri = 1.0 - abs((float3)o - f);
		const float3 centreMS = ((probe + 0.5) / FarDims - phase - 0.5) * volumeSize + SharedData::skylightingSettings.PosOffset.xyz;
		const float3 delta = centreMS - posMS;
		const float facing = 0.5 * (1.0 + dot(delta, nWS) * rsqrt(max(dot(delta, delta), 1e-4)));
		const float weight = tri.x * tri.y * tri.z * (facing * facing + 1e-3);
		if (weight <= 0)
			continue;
		totalWeight += weight;
		float probeDepth, probeRoof;
		const bool captured = Skylighting::SampleZenith(FarZenithDepth, centreMS, probeDepth, probeRoof);
		const float3 value = LoadFarCube(probe, faces, weights, aboveHorizon) * weight;
		if (!captured) {
			unknownSum += value;
			unknownWeight += weight;
		} else if (probeDepth > probeRoof && probeDepth >= roofDepth) {
			coveredSum += value;
			coveredWeight += weight;
		} else if (probeDepth <= probeRoof) {
			openSum += value;
			openWeight += weight;
		}
	}
	// Normalize by actual support when it all agrees, even if tangent weights are tiny.
	// Attenuate only when coverage rejects most of the available interpolation support.
	const float minSupport = max(totalWeight * kMinCoveredWeight, 1e-8);
	const float3 unknown = unknownSum / max(unknownWeight, minSupport);
	const float3 openLight = openWeight > 0 ? openSum / max(openWeight, minSupport) : unknown;
	// Do not substitute unknown/open probes for a known covered receiver.
	const float3 coveredLight = coveredSum / max(coveredWeight, minSupport);
	return lerp(openLight, coveredLight, covered);
}

float3 FarLightMS(float3 receiverMS, float3 nWS, float3 dWS, float jitter = 0.0)
{
	const float3 volumeSize = SkyVolumeSize();
	const float3 cell = volumeSize / FarDims;
	const uint3 fineDims = max(SharedData::skylightingSettings.ArrayDims, uint3(1, 1, 1));
	const float3 phase = (float3)Skylighting::FarPhase(FarDims) / (float3)fineDims;
	float3 posMS = receiverMS + nWS * cell * 0.5;
	float roofDepth = 0;
	float covered = -1.0;
	[branch] if (FarZenithEnabled && SharedData::skylightingSettings.ZenithValid)
	{
		// The native-cell bias cannot step over a thin roof as the coarse-cell bias can.
		const float3 biasedReceiverMS = receiverMS + nWS * min(volumeSize / fineDims * 0.5, 16.0);
		covered = FarCoveredShare(biasedReceiverMS, jitter, roofDepth);
		if (covered >= 0)
			posMS = biasedReceiverMS;
	}

	const float3 uvw = (posMS - SharedData::skylightingSettings.PosOffset.xyz) / volumeSize + 0.5;
	const float3 edge = min(uvw, 1 - uvw);
	const float fade = saturate(min(edge.x, min(edge.y, edge.z)) / kFarFadeMargin);
	const float3 skyFallback = (1.0 - saturate(covered)) * FarSky * ColorManagement::SceneToLinear(Color::Ambient(max(0, SharedData::GetAmbient(dWS))));
	if (fade <= 0)
		return skyFallback;

	const float3 w = dWS * dWS;
	const uint3 faces = uint3(dWS.x >= 0 ? 0 : 1, dWS.y >= 0 ? 2 : 3, dWS.z >= 0 ? 4 : 5);
	const float aboveHorizon = saturate(dWS.z * 4.0);
	[branch] if (covered >= 0) return SampleCoverageFar(uvw, phase, volumeSize, posMS, nWS, faces, w, roofDepth, covered, aboveHorizon) * fade + (1 - fade) * skyFallback;

	const float3 vertical = SampleFarFace(uvw + phase, faces.z);
	const float3 sideX = SampleFarFace(uvw + phase, faces.x);
	const float3 sideY = SampleFarFace(uvw + phase, faces.y);
	float3 L = w.x * lerp(sideX, min(sideX, vertical), aboveHorizon);
	L += w.y * lerp(sideY, min(sideY, vertical), aboveHorizon);
	L += w.z * vertical;
	return L * fade + (1 - fade) * skyFallback;
}

float3 FarLight(float3 P, float3 N, float3 direction, float jitter = 0.0)
{
	return FarLightMS(FrameBuffer::ViewToWorld(P), normalize(FrameBuffer::ViewToWorld(N, false)), normalize(FrameBuffer::ViewToWorld(direction, false)), jitter);
}

#endif
