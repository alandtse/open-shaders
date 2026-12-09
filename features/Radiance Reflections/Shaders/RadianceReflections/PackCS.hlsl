// Upsamples the half-resolution reflection to full resolution for the deferred composite
// (RrTexture there): rgb premultiplied traced radiance, a cubemap weight (see TraceCS).
//
// A 3x3 neighbourhood of work pixels is filtered with weights from distance, distance from the
// full-resolution pixel's plane and normal similarity. The filter's width follows the surface's roughness relative to the cutoff and how
// far the reflection travelled (ContactSpread): mirrors and contact points stay sharp.

#include "RadianceReflections/Common.hlsli"

Texture2D<float> FullDepth : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> Reflection : register(t2);
Texture2D<float4> NormalRough : register(t3);
Texture2D<float> HitDist : register(t4);

RWTexture2D<float4> OutPacked : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 fullSize = FullSize;
	if (any(dtid.xy >= fullSize))
		return;

	const float2 fullUV = (dtid.xy + 0.5) / (float2)fullSize;
	const float viewZ = SharedData::GetScreenDepth(FullDepth[dtid.xy]);

	const float2 grid = fullUV * (float2)WorkSize - 0.5;
	const int2 centre = (int2)round(grid);
	const float4 centreNR = NormalRough[clamp(centre, 0, (int2)WorkSize - 1)];

	if (centreNR.w >= kSkipRoughness) {
		OutPacked[dtid.xy] = float4(0, 0, 0, 1);
		return;
	}
	// Filter radius in work pixels: ~0.6 for mirrors (just the upsample), up to ~1.6 near the cutoff.
	const int2 centreClamped = clamp(centre, 0, (int2)WorkSize - 1);
	const float spread = ContactSpread(HitDist[centreClamped], centreNR.w, viewZ);
	const float sigma = 0.6 + saturate(centreNR.w / max(RoughnessCutoff, 1e-3)) * lerp(0.25, 1.0, spread);
	const float rcpTwoSigma2 = 0.5 / (sigma * sigma);
	const float3 P = UVToViewPosition(fullUV, viewZ);
	const float planeScale = 1.0 / max(viewZ * 0.02, 1.0);

	float4 acc = 0;
	float wsum = 0;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
	{
		const int2 p = clamp(centre + int2(x, y), 0, (int2)WorkSize - 1);
		const float2 d = (float2)p - grid;
		float w = exp(-dot(d, d) * rcpTwoSigma2);
		w *= exp(-abs(dot(UVToViewPosition((p + 0.5) * RcpWorkSize, Depth[p]) - P, centreNR.xyz)) * planeScale);
		const float4 pnr = NormalRough[p];
		const float nd = saturate(dot(pnr.xyz, centreNR.xyz));
		w *= nd * nd * nd * nd * (pnr.w >= kSkipRoughness ? 0.0 : 1.0);
		acc += w * Reflection[p];
		wsum += w;
	}
	if (wsum <= 1e-6) {
		OutPacked[dtid.xy] = float4(0, 0, 0, 1);
		return;
	}
	acc /= wsum;

	OutPacked[dtid.xy] = float4(max(acc.rgb, 0), saturate(acc.a));
}
