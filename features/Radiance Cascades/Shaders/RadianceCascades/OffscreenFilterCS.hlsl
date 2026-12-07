#include "RadianceCascades/Common.hlsli"

Texture2D<float4> DepthNormal : register(t0);
Texture2D<float4> Field : register(t1);

RWTexture2D<float4> OutField : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint cells = min(TileSize, kFieldCells);
	const uint block = TileSize / cells;
	const int2 probes = (int2)((WorkSize + ProbeSpacing - 1) / ProbeSpacing);
	const int2 probe = (int2)(dtid.xy / cells);
	if (any(probe >= probes))
		return;

	const uint2 cell = dtid.xy % cells;
	const uint2 centrePixel = (uint2)clamp(ProbeCentre((uint2)probe, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);
	const float4 centreDN = DepthNormal[centrePixel];
	const float3 centreP = WorkToViewPosition(centrePixel + 0.5, centreDN.x);
	const float tolerance = max(centreDN.x * 0.05, 1.0);
	float4 sum = 0;
	float wsum = 0;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
	{
		const int2 q = clamp(probe + int2(x, y), 0, probes - 1);
		const uint2 qPixel = (uint2)clamp(ProbeCentre((uint2)q, ProbeSpacing), 0.5, (float2)WorkSize - 0.5);
		const float z = DepthNormal[qPixel].x;
		const float valid = z > SharedData::CameraData.y && z <= 1e6;
		const float planeDistance = abs(dot(WorkToViewPosition(qPixel + 0.5, z) - centreP, centreDN.yzw));
		const float w = valid * rcp((1.0 + abs(x)) * (1.0 + abs(y))) * (exp(-planeDistance / tolerance) + 1e-3);
		const uint2 origin = (uint2)q * TileSize + cell * block;
		float4 blockSum = 0;
		[loop] for (uint b = 0; b < block * block; ++b)
			blockSum += Field[origin + uint2(b % block, b / block)];
		sum += w * blockSum;
		wsum += w;
	}
	OutField[dtid.xy] = wsum > 1e-6 ? sum / (wsum * block * block) : float4(0, 0, 0, 1);
}
