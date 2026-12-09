// Adds the albedo of every surface on the work grid into the albedo map cell under it (top-down world
// cells, AlbedoMapCS) as fixed-point sums, weighted toward ground that faces the sky. A group's pixels
// mostly share one cell, so those add up in groupshared memory and reach the cell with one atomic.

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> SrcAlbedo : register(t1);

RWTexture2D<uint> OutSplat : register(u0);  // texel (5 x + c, y) of map texel (x, y): c 0-2 albedo x weight x edge, 3 weight x edge, 4 weight; final row: screen totals

groupshared uint gKeyThread;
groupshared int2 gKeyCell;
groupshared uint gSum[5];
groupshared uint gScreen[4];

static const float kEdgeBand = 0.1;  // share of the screen at each border over which a pixel's say in its cell fades in

void AddToCell(int2 cell, uint4 value, uint raw)
{
	const uint2 texel = uint2(AlbedoTexel(cell)) * uint2(5, 1);
	[unroll] for (uint c = 0; c < 4; ++c)
		InterlockedAdd(OutSplat[texel + uint2(c, 0)], value[c]);
	InterlockedAdd(OutSplat[texel + uint2(4, 0)], raw);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	if (gi == 0) {
		gKeyThread = 64;
		[unroll] for (uint sumChannel = 0; sumChannel < 5u; ++sumChannel)
			gSum[sumChannel] = 0;
		[unroll] for (uint screenChannel = 0; screenChannel < 4u; ++screenChannel)
			gScreen[screenChannel] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	const bool inside = all(dtid.xy < WorkSize);
	const float4 dn = inside ? DepthNormal[dtid.xy] : 0;
	bool valid = inside && dn.x >= kFirstPersonDepth && dn.x > SharedData::CameraData.y && dn.x <= 1e6;
	int2 cell = 0;
	uint4 value = 0;
	uint4 screen = 0;
	uint raw = 0;
	[branch] if (valid)
	{
		const float3 positionMS = FrameBuffer::ViewToWorld(WorkToViewPosition(dtid.xy + 0.5, dn.x));
		cell = (int2)floor((positionMS.xy + FrameBuffer::CameraPosAdjust[0].xy) / kAlbedoCellSize);
		const float upward = saturate(FrameBuffer::ViewToWorld(dn.yzw, false).z);
		const float weight = 0.1 + upward * upward;
		const float3 albedo = saturate(ColorManagement::SceneToLinear(SrcAlbedo[WorkToFullPixel(dtid.xy)].rgb / Color::PBRLightingScale));
		const float2 uv = (dtid.xy + 0.5) * RcpWorkSize;
		const float2 border = min(uv, 1.0 - uv);
		const float edge = saturate(min(border.x, border.y) / kEdgeBand);
		const float cellScale = AlbedoCellSplatScale();
		value = (uint4)round(float4(albedo * weight, weight) * (edge * cellScale));
		raw = (uint)round(weight * cellScale);
		// The global totals include visible surfaces outside the spatial cache.
		const float screenScale = min(64.0, 2.0e9 / max((float)WorkSize.x * WorkSize.y, 1.0) / 1.1);
		screen = (uint4)round(float4(albedo * weight, weight) * screenScale);
		valid = AlbedoCellInMap(cell);
	}
	if (valid)
		InterlockedMin(gKeyThread, gi);
	GroupMemoryBarrierWithGroupSync();
	if (valid && gi == gKeyThread)
		gKeyCell = cell;
	GroupMemoryBarrierWithGroupSync();

	const bool hasKey = gKeyThread < 64;
	[unroll] for (uint accumulateChannel = 0; accumulateChannel < 4u; ++accumulateChannel)
		InterlockedAdd(gScreen[accumulateChannel], screen[accumulateChannel]);
	if (valid) {
		if (all(cell == gKeyCell)) {
			[unroll] for (uint cellChannel = 0; cellChannel < 4u; ++cellChannel)
				InterlockedAdd(gSum[cellChannel], value[cellChannel]);
			InterlockedAdd(gSum[4], raw);
		} else
			AddToCell(cell, value, raw);
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi == 0) {
		if (hasKey)
			AddToCell(gKeyCell, uint4(gSum[0], gSum[1], gSum[2], gSum[3]), gSum[4]);
		[unroll] for (uint outputChannel = 0; outputChannel < 4u; ++outputChannel)
			InterlockedAdd(OutSplat[uint2(outputChannel, kAlbedoCells)], gScreen[outputChannel]);
	}
}
