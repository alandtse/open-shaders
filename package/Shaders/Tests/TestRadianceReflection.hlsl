#include "/Shaders/Common/ReflectionSource.hlsli"
#include "/Shaders/Common/ReflectionTerrainMath.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags radiance, reflections
[numthreads(1, 1, 1)] void TestTerrainSourceRoundTrip() {
	float2 decoded;
	[loop] for (uint bit = 0; bit < 21; ++bit)
	{
		float2 p = float2(-1048576.0 + float(1u << bit), 1048575.0 - float(1u << bit));
		ASSERT(IsTrue, DecodeTerrainSource(EncodeTerrainSource(p), decoded));
		ASSERT(IsTrue, all(decoded == p));
	}
	ASSERT(IsTrue, DecodeTerrainSource(EncodeTerrainSource(float2(-1048576, 1048575)), decoded));
	ASSERT(IsTrue, all(decoded == float2(-1048576, 1048575)));
	ASSERT(IsTrue, DecodeTerrainSource(EncodeTerrainSource(float2(1048575, -1048576)), decoded));
	ASSERT(IsTrue, all(decoded == float2(1048575, -1048576)));
	ASSERT(IsTrue, !DecodeTerrainSource(EncodeTerrainSource(float2(1048576, 0)), decoded));
	ASSERT(IsTrue, !DecodeTerrainSource(EncodeTerrainSource(float2(0, -1048577)), decoded));
	ASSERT(IsTrue, ReflectionSourceKind(float2(2, 100)) == 2u);
}

	/// @tags radiance, reflections
	[numthreads(1, 1, 1)] void TestTerrainSaddleMinimum()
{
	ASSERT(IsTrue, abs(ReflectionGapMinimumFraction(1, -1, 1) - 0.5) < 1e-6);
	ASSERT(IsTrue, ReflectionGapMinimumFraction(-1, 1, -1) == 1.0);
	ASSERT(IsTrue, ReflectionGapMinimumFraction(1, 2, 3) == 1.0);
}
