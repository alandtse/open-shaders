// Turns cascade 0 into per-pixel irradiance and AO on the half-resolution grid, then blends with
// last frame's result (reprojected) so the per-frame probe jitter averages out.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Cascade0 : register(t1);
Texture2D<float4> History : register(t2);
Texture2D<float2> MotionVectors : register(t3);  // full resolution, uv units
Texture2D<float4> PrevDepthNormal : register(t4);
Texture3D<float3> FarRadiance : register(t5);  // exterior far layer, six ambient-cube faces stacked along z (FarUpdateCS)

Texture2D<float> FarZenithDepth : register(t12);

#include "RadianceCascades/FarLayer.hlsli"
#include "RadianceCascades/Interior.hlsli"

// Interior probe clipmap, one texture per ambient-cube face (InteriorPublishCS), toroidal.
Texture3D<float3> InteriorPX : register(t6);
Texture3D<float3> InteriorNX : register(t7);
Texture3D<float3> InteriorPY : register(t8);
Texture3D<float3> InteriorNY : register(t9);
Texture3D<float3> InteriorPZ : register(t10);
Texture3D<float3> InteriorNZ : register(t11);
SamplerState samplerLinearWrap : register(s2);

// Interior probe light around the normal at view-space position P. Read half a probe spacing
// in front of the surface so walls do not pull in probes on their far side; faded out near the
// clipmap's edge, where probes are still converging after a scroll.
float3 InteriorLight(float3 P, float3 N)
{
	const float3 nWS = normalize(FrameBuffer::ViewToWorld(N, false));
	const float3 offsetWS = FrameBuffer::ViewToWorld(P) + nWS * kProbeSpacing * 0.5;
	const float3 posWS = offsetWS + FrameBuffer::CameraPosAdjust[0].xyz;
	const float3 d = abs(offsetWS);
	const float halfSpan = kProbeSpacing * kProbeDim * 0.5;
	const float fade = saturate((halfSpan - 2.0 * kProbeSpacing - max(d.x, max(d.y, d.z))) / (2.0 * kProbeSpacing));
	if (fade <= 0)
		return 0;

	const float3 uvw = posWS / (kProbeSpacing * kProbeDim);
	const float3 w = nWS * nWS;
	float3 L = w.x * (nWS.x >= 0 ? InteriorPX.SampleLevel(samplerLinearWrap, uvw, 0) : InteriorNX.SampleLevel(samplerLinearWrap, uvw, 0));
	L += w.y * (nWS.y >= 0 ? InteriorPY.SampleLevel(samplerLinearWrap, uvw, 0) : InteriorNY.SampleLevel(samplerLinearWrap, uvw, 0));
	L += w.z * (nWS.z >= 0 ? InteriorPZ.SampleLevel(samplerLinearWrap, uvw, 0) : InteriorNZ.SampleLevel(samplerLinearWrap, uvw, 0));
	return L * fade * InteriorStrength;
}

RWTexture2D<float4> OutIrradianceAO : register(u0);

groupshared float4 gCurrent[8][8];

// The bitmask weights hidden elevation uniformly in cos(theta); averaging cos over that gives 1/2,
// so a surface enclosed by uniform radiance L gathers L/2. Doubling returns irradiance / pi,
// the quantity the diffuse composite multiplies by albedo.
static const float kCosineNormalisation = 2.0;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
	// Every thread reaches the group barrier below, so out-of-range and sky pixels only skip work.
	const bool inside = all(dtid.xy < WorkSize);
	const float viewZ = inside ? DepthNormal[dtid.xy].x : 0;
	const bool valid = inside && viewZ > kMinViewDepth && viewZ <= 1e6;

	const uint tile = TileSize;
	const uint dirCount = tile * tile;
	const float2 jitterOffset = (ProbeJitter - 0.5) * ProbeSpacing;
	float2 grid = (dtid.xy + 0.5 - jitterOffset) / ProbeSpacing - 0.5;
	int2 base = (int2)floor(grid);
	float2 f = grid - base;
	int2 probes = (int2)ceil((float2)WorkSize / ProbeSpacing);

	float4 acc = 0;
	float wsum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		int2 p = clamp(base + int2(k & 1, k >> 1), 0, probes - 1);
		float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
		uint2 probePixel = (uint2)clamp(ProbeCentre((uint2)p, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);
		float probeZ = DepthNormal[probePixel].x;
		w *= exp(-abs(probeZ - viewZ) / max(viewZ * 0.05, 1.0));

		float4 sum = 0;
		for (uint j = 0; j < dirCount; ++j)
			sum += Cascade0[ProbeTexel((uint2)p, j, tile)];
		acc += w * sum / dirCount;
		wsum += w;
	}
	// Thin objects (hanging meat, branches) can have no probe at a similar depth; fall back to the
	// plain bilinear blend rather than dividing a near-zero weight into a speckle.
	if (wsum < 1e-3) {
		acc = 0;
		[unroll] for (uint k2 = 0; k2 < 4; ++k2)
		{
			int2 p = clamp(base + int2(k2 & 1, k2 >> 1), 0, probes - 1);
			float w = ((k2 & 1) ? f.x : 1 - f.x) * ((k2 >> 1) ? f.y : 1 - f.y);
			float4 sum = 0;
			for (uint j = 0; j < dirCount; ++j)
				sum += Cascade0[ProbeTexel((uint2)p, j, tile)];
			acc += w * sum / dirCount;
		}
		wsum = 1;
	}
	acc /= max(wsum, 1e-4);
	float3 light = acc.rgb * kCosineNormalisation;
	// Light from beyond the screen-space reach: the far layer around this pixel's own normal,
	// darkened by the near layer's occlusion. Per pixel and unjittered, so it adds no noise.
	if (valid && FarEnabled) {
		const float3 N = DepthNormal[dtid.xy].yzw;
		light += FarLight(WorkToViewPosition(dtid.xy + 0.5, viewZ), N) * saturate(acc.a);
	}
	if (valid && InteriorEnabled) {
		const float3 N = DepthNormal[dtid.xy].yzw;
		light += InteriorLight(WorkToViewPosition(dtid.xy + 0.5, viewZ), N) * saturate(acc.a);
	}
	float4 current = valid ? float4(light * Strength, saturate(acc.a)) : float4(0, 0, 0, 1);
	gCurrent[gtid.y][gtid.x] = current;
	GroupMemoryBarrierWithGroupSync();
	if (!inside)
		return;
	if (!valid) {
		OutIrradianceAO[dtid.xy] = current;
		return;
	}

	// Neighbourhood clamp: history may not leave the range of this frame's 3x3 neighbours, so a
	// moving object or a turning camera cannot drag old light along with it.
	float4 lo = current, hi = current;
	[unroll] for (int dy = -1; dy <= 1; ++dy)
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			int2 g = clamp((int2)gtid.xy + int2(dx, dy), 0, 7);
			float4 n = gCurrent[g.y][g.x];
			lo = min(lo, n);
			hi = max(hi, n);
		}

	// Temporal blend: reproject with the engine's motion vectors, reject on depth change.
	float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
	float2 prevUV = uv + MotionVectors.SampleLevel(samplerPointClamp, uv * FullUVScale, 0);
	if (HistoryWeight <= 0 || any(prevUV < 0) || any(prevUV >= 1)) {
		OutIrradianceAO[dtid.xy] = current;
		return;
	}
	if (any(isnan(prevUV)) || any(isinf(prevUV))) {
		OutIrradianceAO[dtid.xy] = current;
		return;
	}
	uint2 prevPixel = min((uint2)(prevUV * WorkSize), WorkSize - 1);
	float4 prevDN = PrevDepthNormal[prevPixel];
	float weight = HistoryWeight * saturate(1.0 - abs(prevDN.x - viewZ) / max(viewZ * 0.05, 1.0));
	weight *= saturate((dot(prevDN.yzw, DepthNormal[dtid.xy].yzw) - 0.5) * 2.0);
	float4 history = clamp(History[prevPixel], lo, hi);
	OutIrradianceAO[dtid.xy] = lerp(current, history, weight);
}
