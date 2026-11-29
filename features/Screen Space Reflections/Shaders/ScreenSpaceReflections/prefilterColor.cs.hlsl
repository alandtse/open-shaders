#include "ScreenSpaceReflections/common.hlsli"
#include "NRD/OpenShadersRadiance.hlsli"

Texture2D<float4> ScreenColorTexture : register(t0);
RWTexture2D<float4> OutColor0 : register(u0);
RWTexture2D<float4> OutColor1 : register(u1);
RWTexture2D<float4> OutColor2 : register(u2);
RWTexture2D<float4> OutColor3 : register(u3);
RWTexture2D<float4> OutColor4 : register(u4);

groupshared float3 g_color[16][16];

float3 LoadLinearColor(uint2 coord)
{
	coord = min(coord, uint2(FrameDim) - 1u);
	return NRDPort::SceneToLinear(ScreenColorTexture[coord].rgb);
}

float3 ReduceQuad(uint2 tid, uint offset)
{
	return 0.25 * (g_color[tid.x][tid.y] + g_color[tid.x + offset][tid.y] + g_color[tid.x][tid.y + offset] + g_color[tid.x + offset][tid.y + offset]);
}

[numthreads(16, 16, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID) {
	// C++ pads allocation to a whole group. Replicate active edges instead of
	// sampling stale pixels outside the dynamic-resolution rectangle.
	const uint2 src = dtid * 2u;
	float3 color = 0.25 * (LoadLinearColor(src) + LoadLinearColor(src + uint2(1, 0)) + LoadLinearColor(src + uint2(0, 1)) + LoadLinearColor(src + uint2(1, 1)));
	OutColor0[dtid] = float4(color, 1.0);
	g_color[gtid.x][gtid.y] = color;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		color = ReduceQuad(gtid, 1);
		OutColor1[dtid >> 1] = float4(color, 1.0);
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();
	if (all((gtid & 3u) == 0u)) {
		color = ReduceQuad(gtid, 2);
		OutColor2[dtid >> 2] = float4(color, 1.0);
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();
	if (all((gtid & 7u) == 0u)) {
		color = ReduceQuad(gtid, 4);
		OutColor3[dtid >> 3] = float4(color, 1.0);
		g_color[gtid.x][gtid.y] = color;
	}
	GroupMemoryBarrierWithGroupSync();
	if (all((gtid & 15u) == 0u))
		OutColor4[dtid >> 4] = float4(ReduceQuad(gtid, 8), 1.0);
}
