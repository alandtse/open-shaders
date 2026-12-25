#include "Common/ReverseZ.hlsli"

// Reduce 4x4 blocks to the farthest depth, or the nearest with NEAREST_DEPTH.
#if defined(NEAREST_DEPTH)
#	define REDUCE FrameBuffer::NearerDepth
#	define REDUCE_IDENTITY FrameBuffer::FarPlaneDepth()
#else
#	define REDUCE FrameBuffer::FartherDepth
#	define REDUCE_IDENTITY FrameBuffer::NearPlaneDepth()
#endif

Texture2D<SCENE_DEPTH_FORMAT> SrcDepth : register(t0);

RWTexture2D<float> HiZ : register(u0);

// Must match HiZPyramid::kDownsampleFactor.
#define HIZ_DOWNSAMPLE_FACTOR 4

cbuffer HiZParams : register(b0)
{
	uint2 SrcSize;
	uint2 DstSize;
};

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	if (any(tid.xy >= DstSize))
		return;

	const int2 sourceOrigin = int2(tid.xy) * HIZ_DOWNSAMPLE_FACTOR;

	// Out of bounds reads as far, so an edge tile reduces to the far value and can only under-cull.
	float reduced = REDUCE_IDENTITY;
	[unroll] for (int y = 0; y < HIZ_DOWNSAMPLE_FACTOR; ++y)
	{
		[unroll] for (int x = 0; x < HIZ_DOWNSAMPLE_FACTOR; ++x)
		{
			const int2 sourcePixel = sourceOrigin + int2(x, y);
			const float texel = all(sourcePixel < int2(SrcSize)) ? SrcDepth.Load(int3(sourcePixel, 0)) : FrameBuffer::FarPlaneDepth();
			reduced = REDUCE(reduced, texel);
		}
	}

	HiZ[tid.xy] = reduced;
}
