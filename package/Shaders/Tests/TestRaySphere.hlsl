// HLSL Unit Tests for Common/RaySphere.hlsli
#include "/Shaders/Common/RaySphere.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

namespace TestConstants
{
	static const float TOLERANCE = 0.001f;
	// World positions in Skyrim reach this size, where a float resolves about 0.01 units.
	static const float WORLD_OFFSET = 150000.0f;
	static const float WORLD_TOLERANCE = 0.1f;
}

/// @tags ray, sphere
[numthreads(1, 1, 1)] void TestRaySphereExitDistance() {
	const float3 forward = float3(0.0f, 1.0f, 0.0f);
	ASSERT(IsTrue, abs(RaySphereExit(0.0f, forward, float3(0.0f, 10.0f, 0.0f), 2.0f) - 12.0f) < TestConstants::TOLERANCE);
	ASSERT(IsTrue, abs(RaySphereExit(0.0f, forward, float3(3.0f, 10.0f, 0.0f), 5.0f) - 14.0f) < TestConstants::TOLERANCE);
	// The ray starts inside.
	ASSERT(IsTrue, abs(RaySphereExit(0.0f, forward, 0.0f, 2.0f) - 2.0f) < TestConstants::TOLERANCE);
}

	/// @tags ray, sphere
	[numthreads(1, 1, 1)] void TestRaySphereExitMiss()
{
	const float3 forward = float3(0.0f, 1.0f, 0.0f);
	ASSERT(IsTrue, RaySphereExit(0.0f, forward, float3(5.0f, 10.0f, 0.0f), 2.0f) < 0.0f);
	// The sphere lies behind.
	ASSERT(IsTrue, RaySphereExit(0.0f, forward, float3(0.0f, -10.0f, 0.0f), 2.0f) < 0.0f);
}

/// @tags ray, sphere, precision
[numthreads(1, 1, 1)] void TestRaySphereExitFarFromOrigin() {
	const float3 offset = float3(TestConstants::WORLD_OFFSET, -TestConstants::WORLD_OFFSET, 0.0f);
	const float3 direction = float3(0.6f, 0.0f, 0.8f);
	const float exitDistance = RaySphereExit(offset, direction, offset + direction * 20000.0f, 500.0f);
	ASSERT(IsTrue, abs(exitDistance - 20500.0f) < TestConstants::WORLD_TOLERANCE);
}
