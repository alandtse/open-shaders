#include "Common/ReverseZ.hlsli"

// Reduce 4x4 blocks to farthest depth.
Texture2D<SCENE_DEPTH_FORMAT> SrcDepth : register(t0);
Texture2D<SCENE_DEPTH_FORMAT> TerrainDepth : register(t1);
SamplerState PointClampSampler : register(s0);

RWTexture2D<float> HiZ : register(u0);

// Must match HiZPyramid::kDownsampleFactor.
#define HIZ_DOWNSAMPLE_FACTOR 4

cbuffer HiZParams : register(b0)
{
	uint2 SrcSize;
	uint2 DstSize;
	float2 InvTexSize;
	uint UseTerrainDepth;
	uint _pad;
};

/** @brief Farthest of the 2x2 scene depths around uv, after keeping the nearer of scene and terrain at each pixel. */
float GatherFarthestDepth(float2 uv)
{
	float4 depth = SrcDepth.GatherRed(PointClampSampler, uv);
	[branch] if (UseTerrainDepth)
	{
		const float4 terrain = TerrainDepth.GatherRed(PointClampSampler, uv);
#ifdef REVERSE_Z
		depth = max(depth, terrain);
#else
		depth = min(depth, terrain);
#endif
	}

	return FrameBuffer::FarthestDepth(depth);
}

float LoadDepth(int2 pixel)
{
	float depth = SrcDepth.Load(int3(pixel, 0));
	[branch] if (UseTerrainDepth)
		depth = FrameBuffer::NearerDepth(depth, TerrainDepth.Load(int3(pixel, 0)));

	return depth;
}

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	if (any(tid.xy >= DstSize))
		return;

	const int2 sourceOrigin = int2(tid.xy) * HIZ_DOWNSAMPLE_FACTOR;

	float farthestDepth = FrameBuffer::NearPlaneDepth();
	[branch] if (all(sourceOrigin + (HIZ_DOWNSAMPLE_FACTOR - 1) < int2(SrcSize)))
	{
		const float2 origin = float2(sourceOrigin);
		farthestDepth = FrameBuffer::FarthestDepth(float4(
			GatherFarthestDepth((origin + float2(1.0, 1.0)) * InvTexSize),
			GatherFarthestDepth((origin + float2(3.0, 1.0)) * InvTexSize),
			GatherFarthestDepth((origin + float2(1.0, 3.0)) * InvTexSize),
			GatherFarthestDepth((origin + float2(3.0, 3.0)) * InvTexSize)));
	}
	else
	{
		// Out of bounds reads as far, so an edge tile reduces to the far value and can only under-cull.
		[unroll] for (int y = 0; y < HIZ_DOWNSAMPLE_FACTOR; ++y)
		{
			[unroll] for (int x = 0; x < HIZ_DOWNSAMPLE_FACTOR; ++x)
			{
				const int2 sourcePixel = sourceOrigin + int2(x, y);
				const float texel = all(sourcePixel < int2(SrcSize)) ? LoadDepth(sourcePixel) : FrameBuffer::FarPlaneDepth();
				farthestDepth = FrameBuffer::FartherDepth(farthestDepth, texel);
			}
		}
	}

	HiZ[tid.xy] = farthestDepth;
}
