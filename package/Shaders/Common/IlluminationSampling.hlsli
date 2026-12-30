#ifndef ILLUMINATION_SAMPLING_HLSLI
#define ILLUMINATION_SAMPLING_HLSLI

namespace IlluminationSampling
{
	static const uint kDiffuseStream = 0u;
	static const uint kReflectionStream = 1u;
	static const uint kLampStream = 2u;
	static const uint kTile = 64u;

	/** @brief Position along a Hilbert curve that fills one tile, so close pixels have close indices. */
	uint HilbertIndex(uint2 pixel)
	{
		pixel %= kTile;
		uint index = 0;
		[unroll] for (uint side = kTile / 2u; side > 0u; side /= 2u)
		{
			const uint2 quadrant = uint2((pixel & side) != 0u);
			index += side * side * ((3u * quadrant.x) ^ quadrant.y);
			if (quadrant.y == 0u) {
				if (quadrant.x == 1u)
					pixel = kTile - 1u - pixel;
				pixel = pixel.yx;
			}
		}
		return index;
	}

	/** @brief Three numbers in [0, 1) that cover the cube evenly across close pixels as well as across frames. */
	float3 PixelSequence(uint2 pixel, uint frame, uint stream)
	{
		// Fixed-point R3 steps wrap exactly. Swapping their axes for time keeps a pixel from repeating its neighbours.
		static const uint3 kPixelStep = uint3(3518319153u, 2882110344u, 2360945575u);
		static const uint3 kStreamStep = uint3(3242174889u, 2447445414u, 2654435769u);
		static const float kFixedPoint = 1.0f / 16777216.0f;
		const uint3 bits = HilbertIndex(pixel) * kPixelStep + frame * kPixelStep.yzx + stream * kStreamStep;
		return float3(bits >> 8u) * kFixedPoint;
	}

	/** @brief One step of a weighted draw. The random number is stretched for reuse, which keeps its even spacing. */
	bool WeightedDraw(float weight, float total, inout float choice)
	{
		const float share = weight / total;
		const bool taken = choice < share;
		choice = taken ? choice / share : (choice - share) / (1.0f - share);
		return taken;
	}
}
#endif
