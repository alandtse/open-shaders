// Upsamples the half-resolution irradiance + AO to full resolution, depth-aware, for the deferred
// composite (RcTexture there): rgb irradiance / pi in linear units, AO in w.

#include "RadianceCascades/Common.hlsli"

Texture2D<float> FullDepth : register(t0);
Texture2D<float4> DepthNormal : register(t1);
Texture2D<float4> IrradianceAO : register(t2);

RWTexture2D<float4> OutPacked : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 fullSize = FullSize;
	if (any(dtid.xy >= fullSize))
		return;

	float2 fullUV = (dtid.xy + 0.5) / (float2)fullSize;
	float rawDepth = FullDepth.SampleLevel(samplerPointClamp, fullUV * FullUVScale, 0);
	if (rawDepth == FrameBuffer::FarPlaneDepth()) {
		OutPacked[dtid.xy] = float4(0, 0, 0, 1);
		return;
	}
	float viewZ = SharedData::GetScreenDepth(rawDepth);
	if (viewZ <= kMinViewDepth || viewZ > 1e6) {
		OutPacked[dtid.xy] = float4(0, 0, 0, 1);
		return;
	}

	float2 grid = fullUV * (float2)WorkSize - 0.5;
	int2 base = (int2)floor(grid);
	float2 f = grid - base;

	float4 acc = 0;
	float wsum = 0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		int2 p = clamp(base + int2(k & 1, k >> 1), 0, (int2)WorkSize - 1);
		float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
		float z = DepthNormal[p].x;
		w *= exp(-abs(z - viewZ) / max(viewZ * 0.02, 1.0)) + 1e-4;
		acc += w * IrradianceAO[p];
		wsum += w;
	}
	acc /= max(wsum, 1e-4);

	OutPacked[dtid.xy] = float4(max(acc.rgb, 0), saturate(acc.a));
}
