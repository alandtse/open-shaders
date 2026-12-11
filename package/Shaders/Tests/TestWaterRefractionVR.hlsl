#define VR
#include "/Shaders/Common/WaterRefraction.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

[numthreads(1, 1, 1)] void TestWaterRefractionKeepsOddSizedEyeFootprintsSeparate() {
	float2 leftMin, leftMax, rightMin, rightMax;
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(101, 53), float2(51, 27), 0, leftMin, leftMax));
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(101, 53), float2(51, 27), 1, rightMin, rightMax));
	ASSERT(IsTrue, leftMax.x < 0.5 && rightMin.x >= 0.5);
	ASSERT(IsTrue, all(leftMin <= leftMax) && all(rightMin <= rightMax));
	ASSERT(IsTrue, WaterRefraction::ClampUV(0.75.xx, 0.25.xx, leftMin, leftMax).x == leftMax.x);
	ASSERT(IsTrue, WaterRefraction::ClampUV(0.25.xx, 0.75.xx, rightMin, rightMax).x == rightMin.x);
}

	[numthreads(1, 1, 1)] void TestWaterRefractionRejectsAnEmptyStereoEye()
{
	float2 lo, hi;
	ASSERT(IsFalse, WaterRefraction::TryGetUVBounds(float2(1, 100), float2(100, 100), 0, lo, hi));
	ASSERT(IsFalse, WaterRefraction::TryGetUVBounds(float2(100, 100), float2(1, 100), 1, lo, hi));
	ASSERT(IsTrue, all(lo == 0.0) && all(hi == 0.0));
}

[numthreads(1, 1, 1)] void TestWaterRefractionKeepsFractionalEyeFootprintsSeparate() {
	float2 lo, hi;
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(101.5, 53.5), float2(51.75, 27.25), 1, lo, hi));
	ASSERT(IsTrue, lo.x >= 0.5);
	ASSERT(IsTrue, lo.x * 101.5 >= 51.5 && lo.x * 51.75 >= 26.5);
	ASSERT(IsTrue, all(lo <= hi));
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(101.5, 53.5), float2(51.75, 27.25), 0, lo, hi));
	ASSERT(IsTrue, hi.x < 0.5);
	ASSERT(IsTrue, hi.x * 101.5 <= 49.5 && hi.x * 51.75 <= 24.5);
}

	[numthreads(1, 1, 1)] void TestWaterRefractionPreservesSingleTexelEyes()
{
	float2 lo, hi;
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(2, 1), float2(2, 1), 0, lo, hi));
	ASSERT(IsTrue, all(lo == float2(0.25, 0.5)) && all(hi == lo));
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(2, 1), float2(2, 1), 1, lo, hi));
	ASSERT(IsTrue, all(lo == float2(0.75, 0.5)) && all(hi == lo));
	ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(float2(2, 1), float2(4, 2), 1, lo, hi));
	ASSERT(IsTrue, all(lo == float2(0.75, 0.5)) && all(hi == lo));
}

[numthreads(1, 1, 1)] void TestWaterRefractionBoundsContainBothBufferFootprints() {
	const float2 sizes[] = { float2(3, 1), float2(51.75, 27.25), float2(101.5, 53.5),
		float2(1920, 1080), float2(2547.125, 1432.375), float2(16384, 16384) };
	for (uint i = 0; i < 6; ++i) {
		for (uint eye = 0; eye < 2; ++eye) {
			float2 lo, hi;
			ASSERT(IsTrue, WaterRefraction::TryGetUVBounds(sizes[i], sizes[i], eye, lo, hi));
			float2 lowerCentre = ceil(Stereo::ConvertToStereoUV(float2(0, 0), eye) * sizes[i] - 0.5) + 0.5;
			float2 upperCentre = floor(Stereo::ConvertToStereoUV(float2(1, 1), eye) * sizes[i]) - 0.5;
			ASSERT(IsTrue, all(lo * sizes[i] >= lowerCentre));
			ASSERT(IsTrue, all(hi * sizes[i] <= upperCentre));
		}
	}
}
