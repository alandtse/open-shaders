// HLSL Unit Tests for Common/IlluminationSampling.hlsli
#include "/Shaders/Common/IlluminationSampling.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const uint kBlock = 8u;
static const uint2 kOrigin = uint2(24, 40);

/// @tags random, rng, illumination
[numthreads(1, 1, 1)] void TestHilbertIndexKeepsBlocksTogether() {
	uint lowest = IlluminationSampling::kTile * IlluminationSampling::kTile;
	uint highest = 0;
	uint sum = 0;
	[loop] for (uint i = 0; i < kBlock * kBlock; ++i)
	{
		const uint index = IlluminationSampling::HilbertIndex(kOrigin + uint2(i % kBlock, i / kBlock));
		lowest = min(lowest, index);
		highest = max(highest, index);
		sum += index;
	}
	const uint count = kBlock * kBlock;
	ASSERT(AreEqual, highest - lowest, count - 1u);
	ASSERT(AreEqual, sum, count * lowest + count * (count - 1u) / 2u);
}

	/// @tags random, rng, illumination
	[numthreads(1, 1, 1)] void TestPixelSequenceCoversSpaceAndTimeEvenly()
{
	static const uint kBins = 8u;
	static const uint kLeast = 5u, kMost = 11u;
	for (uint axis = 0; axis < 3u; ++axis) {
		for (uint overTime = 0; overTime < 2u; ++overTime) {
			uint bins[kBins] = { 0, 0, 0, 0, 0, 0, 0, 0 };
			bool inRange = true;
			[loop] for (uint i = 0; i < kBlock * kBlock; ++i)
			{
				const uint2 pixel = overTime ? kOrigin : kOrigin + uint2(i % kBlock, i / kBlock);
				const float value = IlluminationSampling::PixelSequence(pixel, overTime ? i : 7u, IlluminationSampling::kDiffuseStream)[axis];
				inRange = inRange && value >= 0.0f && value < 1.0f;
				const uint bin = (uint)(value * kBins);
				++bins[min(bin, kBins - 1u)];
			}
			ASSERT(IsTrue, inRange);
			for (uint b = 0; b < kBins; ++b)
				ASSERT(IsTrue, bins[b] >= kLeast && bins[b] <= kMost);
		}
	}
}

/// @tags random, rng, illumination
[numthreads(1, 1, 1)] void TestWeightedDrawFollowsWeights() {
	static const uint kDraws = 1000u;
	const float weights[3] = { 1.0f, 6.0f, 3.0f };
	uint picked[3] = { 0, 0, 0 };
	bool inRange = true;
	[loop] for (uint i = 0; i < kDraws; ++i)
	{
		float choice = (i + 0.5f) / kDraws;
		float total = 0;
		uint winner = 0;
		[loop] for (uint j = 0; j < 3u; ++j)
		{
			total += weights[j];
			if (IlluminationSampling::WeightedDraw(weights[j], total, choice))
				winner = j;
		}
		inRange = inRange && choice >= 0.0f && choice <= 1.0f;
		++picked[winner];
	}
	ASSERT(IsTrue, inRange);
	ASSERT(IsTrue, abs(int(picked[0]) - 100) <= 3);
	ASSERT(IsTrue, abs(int(picked[1]) - 600) <= 3);
	ASSERT(IsTrue, abs(int(picked[2]) - 300) <= 3);
}
