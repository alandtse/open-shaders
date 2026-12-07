// Adds the albedo of every surface on the work grid into the albedo map cell under it (top-down world
// cells, AlbedoMapCS) as fixed-point sums, weighted toward ground that faces the sky. A group's pixels
// mostly share one cell, so those add up in groupshared memory and reach the cell with one atomic.

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> SrcAlbedo : register(t1);

RWTexture2D<uint> OutSplat : register(u0);  // texel (4 x + c, y) of map texel (x, y): c 0-2 albedo x weight, 3 weight

groupshared uint gKeyThread;
groupshared int2 gKeyCell;
groupshared uint gSum[4];

void AddToCell(int2 cell, uint4 value)
{
	const uint2 texel = uint2(AlbedoTexel(cell)) * uint2(4, 1);
	[unroll] for (uint c = 0; c < 4; ++c)
		InterlockedAdd(OutSplat[texel + uint2(c, 0)], value[c]);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	if (gi == 0) {
		gKeyThread = 64;
		[unroll] for (uint c = 0; c < 4; ++c)
			gSum[c] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	const bool inside = all(dtid.xy < WorkSize);
	const float4 dn = inside ? DepthNormal[dtid.xy] : 0;
	bool valid = inside && dn.x >= kFirstPersonDepth && dn.x > SharedData::CameraData.y && dn.x <= 1e6;
	int2 cell = 0;
	uint4 value = 0;
	[branch] if (valid)
	{
		const float3 positionMS = FrameBuffer::ViewToWorld(WorkToViewPosition(dtid.xy + 0.5, dn.x));
		cell = (int2)floor((positionMS.xy + FrameBuffer::CameraPosAdjust[0].xy) / kAlbedoCellSize);
		const float upward = saturate(FrameBuffer::ViewToWorld(dn.yzw, false).z);
		const float weight = 0.1 + upward * upward;
		const float3 albedo = saturate(ColorManagement::SceneToLinear(SrcAlbedo[WorkToFullPixel(dtid.xy)].rgb / Color::PBRLightingScale));
		value = (uint4)round(float4(albedo * weight, weight) * kAlbedoSplatScale);
		valid = AlbedoCellInMap(cell);
	}
	if (valid)
		InterlockedMin(gKeyThread, gi);
	GroupMemoryBarrierWithGroupSync();
	if (valid && gi == gKeyThread)
		gKeyCell = cell;
	GroupMemoryBarrierWithGroupSync();

	const bool hasKey = gKeyThread < 64;
	if (valid) {
		if (all(cell == gKeyCell)) {
			[unroll] for (uint c = 0; c < 4; ++c)
				InterlockedAdd(gSum[c], value[c]);
		} else
			AddToCell(cell, value);
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi == 0 && hasKey)
		AddToCell(gKeyCell, uint4(gSum[0], gSum[1], gSum[2], gSum[3]));
}
