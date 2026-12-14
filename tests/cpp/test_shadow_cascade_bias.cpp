#include "EngineFixes/ShadowmapCascadeBias.h"

#include <catch2/catch_test_macros.hpp>

using ShadowmapCascadeBias::DepthBiasSteps;
using ShadowmapCascadeBias::kBiasRounding;

TEST_CASE("Sun cascade bias converts game units to depth steps", "[shadow-cascade-bias]")
{
	SECTION("Scales with the offset and inversely with the cascade depth")
	{
		CHECK(DepthBiasSteps(1.0f, 4096.0f) == 16);
		CHECK(DepthBiasSteps(2.0f, 4096.0f) == 32);
		CHECK(DepthBiasSteps(1.0f, 2048.0f) == 32);
	}
	SECTION("Rounds to the granularity")
	{
		CHECK(DepthBiasSteps(1.1f, 4096.0f) == 16);
		CHECK(DepthBiasSteps(1.2f, 4096.0f) == 20);
	}
	SECTION("Never drops below one step of the granularity")
	{
		CHECK(DepthBiasSteps(0.01f, 16384.0f) == kBiasRounding);
	}
	SECTION("Stays within the depth map for a degenerate cascade")
	{
		CHECK(DepthBiasSteps(32.0f, 1e-6f) == 65536);
	}
}
