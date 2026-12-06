// One cascade of screen-space radiance cascades. Run from the top cascade down to 0.
// Each thread is one direction of one probe: it marches its screen interval, gathers the light
// it sees with a visibility bitmask, then merges the remaining transmittance with the four child
// directions of the cascade above (bilinear over its four nearest probes).
// Output: rgb merged radiance (cosine-weighted at the probe), a merged near-field visibility for AO.

#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Radiance : register(t1);
Texture2D<float4> Parent : register(t2);  // merged output of cascade CascadeIndex + 1

RWTexture2D<float4> OutCascade : register(u0);

// Linear luminance above which a single sample is compressed (lit diffuse surfaces sit well below).
static const float kMaxSampleLuminance = 8.0;

// Marks the elevation range [lo, hi] (0 = along the normal, 1 = along the tangent plane) in a 32-bit mask.
uint ElevationBits(float lo, float hi)
{
	uint a = (uint)floor(saturate(lo) * 32.0);
	uint b = (uint)ceil(saturate(hi) * 32.0);
	uint width = b > a ? b - a : 0;
	return width >= 32 ? 0xFFFFFFFFu : (((1u << width) - 1u) << a);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint tile = TileSize;
	const uint dirCount = tile * tile;
	const uint2 probe = dtid.xy / tile;
	if (any(probe >= (WorkSize + ProbeSpacing - 1) / ProbeSpacing))
		return;
	const uint2 local = dtid.xy % tile;
	const uint j = local.y * tile + local.x;

	const float2 probePos = clamp(ProbeCentre(probe, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);

	const float4 dn = DepthNormal[(uint2)probePos];
	const float viewZ = dn.x;
	const float3 N = dn.yzw;
	const float3 P = WorkToViewPosition(probePos, viewZ);

	const float2 dir = DirectionFromIndex(j, dirCount);

	// Sky / first-person / invalid: nothing to gather.
	if (viewZ <= kMinViewDepth || viewZ > 1e6) {
		OutCascade[dtid.xy] = float4(0, 0, 0, 1);
		return;
	}

	// Jitter the start per frame so the fixed sample count doesn't band.
	const float jitter = frac(52.9829189 * frac(dot(probePos + FrameIndex * 7.0, float2(0.06711056, 0.00583715))));
	const float stepLen = IntervalLength / StepCount;

	uint mask = 0;
	float3 light = 0;
	[loop] for (uint s = 0; s < StepCount; ++s)
	{
		float t = IntervalStart + (s + jitter) * stepLen;
		float2 samplePos = probePos + dir * max(t, 1.0);
		if (any(samplePos < 0) || any(samplePos >= (float2)WorkSize))
			break;

		float sampleZ = DepthNormal[(uint2)samplePos].x;
		if (sampleZ <= kMinViewDepth || sampleZ > 1e6)
			continue;
		float3 S = WorkToViewPosition(samplePos, sampleZ);
		float3 front = S - P;
		float3 back = front + normalize(S) * Thickness;

		// Elevation from the normal, 0..1 over the visible half (cos 1 -> 0, cos 0 -> 1).
		float eFront = 1.0 - dot(normalize(front), N);
		float eBack = 1.0 - dot(normalize(back), N);
		uint bits = ElevationBits(min(eFront, eBack), max(eFront, eBack)) & ~mask;
		if (bits == 0)
			continue;

		// Cosine-weighted share of the newly hidden elevation range.
		float share = countbits(bits) / 32.0;
		float cosMid = saturate(1.0 - 0.5 * (eFront + eBack));
		// Mip from the width of this direction's cone at distance t, so the lookup covers the
		// footprint the ray stands for whatever the step count.
		float mip = log2(max(max(t, 1.0) * Math::TAU / dirCount, 1.0));
		float3 L = Radiance.SampleLevel(samplerLinearClamp, samplePos * RcpTextureSize, mip).rgb;
		// Firefly guard: a few rays hitting a fire or the sun's highlight would otherwise dominate
		// a probe and show as a speckled grid. Compress luminance above kMaxSampleLuminance.
		float lum = dot(L, float3(0.2126, 0.7152, 0.0722));
		L *= kMaxSampleLuminance / max(lum, kMaxSampleLuminance);

		light += L * share * cosMid;
		mask |= bits;
	}

	const float transmittance = 1.0 - countbits(mask) / 32.0;
	float3 merged = light;
	float visibility = transmittance;

	if (CascadeIndex + 1 < CascadeCount) {
		// Parent probes are twice as far apart and have four directions per direction here.
		const uint parentTile = tile * 2;
		float2 parentGrid = (probePos - (ProbeJitter - 0.5) * ProbeSpacing0()) / (ProbeSpacing * 2) - 0.5;
		int2 base = (int2)floor(parentGrid);
		float2 f = parentGrid - base;

		float4 acc = 0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			int2 pp = clamp(base + int2(k & 1, k >> 1), 0, (int2)ParentProbes - 1);
			float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
			float4 sum = 0;
			[unroll] for (uint c = 0; c < 4; ++c)
				sum += Parent[ProbeTexel((uint2)pp, j * 4 + c, parentTile)];
			acc += w * sum * 0.25;
		}

		merged += transmittance * acc.rgb;
		if (CascadeIndex + 1 < AOCascades)
			visibility *= acc.a;
	}

	OutCascade[dtid.xy] = float4(merged, visibility);
}
