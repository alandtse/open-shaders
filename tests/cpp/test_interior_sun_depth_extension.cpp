// Unit tests for InteriorSunDepth, the depth range growth Interior Sun applies to orthographic sun shadow cameras
// so roof openings stay inside the shadow map's depth range.

#include "Features/InteriorSun/DepthExtension.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace
{
	struct Point
	{
		float x, y, z;
	};

	struct Frustum
	{
		float fNear, fFar;
	};

	// Depth runs along +x at 1/1000 per unit, so a receiver at x = 1500 sits at depth 1.5.
	constexpr float kAxis[4] = { 0.001f, 0.0f, 0.0f, 0.0f };
	constexpr Point kShellMin{ -100.0f, -50.0f, 0.0f };
}

TEST_CASE("Extent grows to cover a receiver beyond the far plane", "[interiorsun]")
{
	float row[4] = { kAxis[0], kAxis[1], kAxis[2], kAxis[3] };
	const Point player{ 1500.0f, 0.0f, 0.0f };
	REQUIRE(InteriorSunDepth::Extent(row, player, kShellMin, Point{ 2500.0f, 50.0f, 100.0f }, 0.1f) == Catch::Approx(1.6f));
}

TEST_CASE("Extent stops at the shell when the receiver reaches past it", "[interiorsun]")
{
	float row[4] = { kAxis[0], kAxis[1], kAxis[2], kAxis[3] };
	const Point player{ 1500.0f, 0.0f, 0.0f };
	REQUIRE(InteriorSunDepth::Extent(row, player, kShellMin, Point{ 1200.0f, 50.0f, 100.0f }, 0.1f) == Catch::Approx(1.2f));
}

TEST_CASE("Extent never exceeds the range scale limit", "[interiorsun]")
{
	float row[4] = { kAxis[0], kAxis[1], kAxis[2], kAxis[3] };
	const Point player{ 5000.0f, 0.0f, 0.0f };
	REQUIRE(InteriorSunDepth::Extent(row, player, kShellMin, Point{ 9000.0f, 50.0f, 100.0f }, 0.1f) == Catch::Approx(InteriorSunDepth::kMaxRangeScale));
}

TEST_CASE("Extent is one when the receiver is already inside the range", "[interiorsun]")
{
	float row[4] = { kAxis[0], kAxis[1], kAxis[2], kAxis[3] };
	const Point player{ 100.0f, 0.0f, 0.0f };
	REQUIRE(InteriorSunDepth::Extent(row, player, kShellMin, Point{ 2500.0f, 50.0f, 100.0f }, 0.1f) == 1.0f);
}

TEST_CASE("Extent picks the far shell corner for a negative depth axis", "[interiorsun]")
{
	// Depth falls with x, so the far corner is the lower x bound: 0.1 + offset 1 = 1.1.
	float row[4] = { -0.001f, 0.0f, 0.0f, 1.0f };
	const Point player{ -500.0f, 0.0f, 0.0f };
	REQUIRE(InteriorSunDepth::Extent(row, player, kShellMin, Point{ 2000.0f, 50.0f, 100.0f }, 0.2f) == Catch::Approx(1.1f));
}

TEST_CASE("Extend grows the far plane and rescales the depth row together", "[interiorsun]")
{
	Frustum frustum{ 10.0f, 110.0f };
	float row[4] = { 0.002f, 0.0f, 0.0f, 0.5f };

	InteriorSunDepth::Extend(frustum, row, 2.0f);

	REQUIRE(frustum.fNear == Catch::Approx(10.0f));
	REQUIRE(frustum.fFar == Catch::Approx(210.0f));
	REQUIRE(row[0] == Catch::Approx(0.001f));
	REQUIRE(row[3] == Catch::Approx(0.25f));
}
