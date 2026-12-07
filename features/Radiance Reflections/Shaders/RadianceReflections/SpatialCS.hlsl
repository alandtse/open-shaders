// Denoiser, step 2: one edge-aware a-trous pass on the half-resolution grid; run with step sizes
// 1, 2, 4... for a wider filter at the same cost per pass. Neighbours are weighted by a 3x3
// B-spline, by distance from this pixel's plane and normal similarity (so the filter stops at
// silhouettes and creases), and by a gaussian whose width follows roughness relative to the cutoff
// and how far the reflection travelled (ContactSpread), narrowing as the pixel's history grows.

#include "RadianceReflections/Common.hlsli"

Texture2D<float4> Source : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> NormalRough : register(t2);
Texture2D<float> HitDist : register(t3);
Texture2D<float4> Stats : register(t4);  // frames accumulated (TemporalCS)

RWTexture2D<float4> OutFiltered : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float viewZ = Depth[dtid.xy];
	const float4 nr = NormalRough[dtid.xy];
	if (nr.w >= kSkipRoughness) { OutFiltered[dtid.xy] = Source[dtid.xy]; return; }
	// Width in work pixels: ~0.4 step for mirrors (nearly a pass-through), up to ~1.6 steps near the cutoff.
	const float spread = ContactSpread(HitDist[dtid.xy], nr.w, viewZ);
	const float history = lerp(1.0, 0.4, saturate((Stats[dtid.xy].x - 1.0) / 8.0));
	const float sigma = (0.4 + 1.2 * history * saturate(nr.w / max(RoughnessCutoff, 1e-3)) * lerp(0.25, 1.0, spread)) * SpatialStep;
	const float rcpTwoSigma2 = 0.5 / (sigma * sigma);
	const float3 P = UVToViewPosition((dtid.xy + 0.5) * RcpWorkSize, viewZ);
	const float planeScale = 1.0 / max(viewZ * 0.02, 1.0);
	static const float kBSpline[3] = { 0.25, 0.5, 0.25 };

	float4 acc = 0;
	float wsum = 0;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const int2 offset = int2(x, y) * (int)SpatialStep;
			const int2 p = clamp((int2)dtid.xy + offset, 0, (int2)WorkSize - 1);
			float w = kBSpline[x + 1] * kBSpline[y + 1];
			w *= exp(-dot((float2)offset, (float2)offset) * rcpTwoSigma2);
			w *= exp(-abs(dot(UVToViewPosition((p + 0.5) * RcpWorkSize, Depth[p]) - P, nr.xyz)) * planeScale);
			const float4 pnr = NormalRough[p];
			if (pnr.w >= kSkipRoughness && any(offset != 0))
				continue;
			const float nd = saturate(dot(pnr.xyz, nr.xyz));
			w *= nd * nd * nd * nd * nd * nd * nd * nd;
			acc += w * Source[p];
			wsum += w;
		}
	// The centre always has full weight, so wsum never reaches zero.
	OutFiltered[dtid.xy] = wsum > 1e-6 ? acc / wsum : Source[dtid.xy];
}
