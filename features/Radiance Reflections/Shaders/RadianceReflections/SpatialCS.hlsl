// Denoiser, step 2: one edge-aware a-trous pass on the half-resolution grid; run with step sizes
// 1, 2, 4... for a wider filter at the same cost per pass. Neighbours are weighted by a 3x3
// B-spline, by depth and normal similarity (so the filter stops at silhouettes and creases), and
// by a gaussian whose width follows roughness relative to the cutoff and how far the reflection
// travelled (ContactSpread): mirrors and contact points stay sharp, glossy reflections of distant
// objects get the blur their wider reflection cone implies anyway.

#include "RadianceReflections/Common.hlsli"

Texture2D<float4> Source : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> NormalRough : register(t2);
Texture2D<float> HitDist : register(t3);

RWTexture2D<float4> OutFiltered : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= WorkSize))
		return;

	const float viewZ = Depth[dtid.xy];
	const float4 nr = NormalRough[dtid.xy];
	// Width in work pixels: ~0.4 step for mirrors (nearly a pass-through), up to ~1.6 steps near the cutoff.
	const float spread = ContactSpread(HitDist[dtid.xy], nr.w, viewZ);
	const float sigma = (0.4 + 1.2 * saturate(nr.w / max(RoughnessCutoff, 1e-3)) * lerp(0.25, 1.0, spread)) * SpatialStep;
	const float rcpTwoSigma2 = 0.5 / (sigma * sigma);
	const float depthScale = 1.0 / max(viewZ * 0.02, 1.0);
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
			w *= exp(-abs(Depth[p] - viewZ) * depthScale);
			const float nd = saturate(dot(NormalRough[p].xyz, nr.xyz));
			w *= nd * nd * nd * nd * nd * nd * nd * nd;
			acc += w * Source[p];
			wsum += w;
		}
	// The centre always has full weight, so wsum never reaches zero.
	OutFiltered[dtid.xy] = acc / wsum;
}
