#include "/Shaders/PhysicalSky/MidCloudBands.hlsli"
#include "/Shaders/PhysicalSky/PeriodicGrid.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags physical-sky, noise
[numthreads(1, 1, 1)] void TestPhysicalSkyPeriodicCells() {
	ASSERT(IsTrue, all(WrapPeriodicCell(int3(-1, -7, -8), uint3(7, 7, 7)) == uint3(6, 0, 6)));
	ASSERT(IsTrue, all(WrapPeriodicCell(int3(-8, 9, -1), uint3(3, 5, 1)) == uint3(1, 4, 0)));
	ASSERT(IsTrue, WrapPeriodicCell((-2147483647 - 1), 7u) == 5u);
}

	/// @tags physical-sky, clouds
	[numthreads(1, 1, 1)] void TestPhysicalSkyResolvedMiddleBands()
{
	const float2 pointSample = MiddleBandDistribution(0.5, 1.0, 0.0, 0.0);
	const float2 edge = MiddleBandDistribution(0.5, 1.0, 0.0, 0.25);
	ASSERT(IsTrue, all(pointSample == float2(1.0, 1.0)));
	ASSERT(IsTrue, all(edge == pointSample));
}
