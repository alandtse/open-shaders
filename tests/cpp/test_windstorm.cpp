#include "Features/Wind/WindStorm.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;

TEST_CASE("Storminess approaches an instant weather change without popping", "[wind-storm]")
{
	float storminess = 0.0f;
	const float first = WindStorm::Approach(storminess, 1.0f, 1.0f / 60.0f);
	REQUIRE(first > 0.0f);
	REQUIRE(first < 0.01f);
	REQUIRE(WindStorm::Approach(first, 1.0f, 0.0f) == first);
	for (int frame = 0; frame < 60 * 60; ++frame)
		storminess = WindStorm::Approach(storminess, 1.0f, 1.0f / 60.0f);
	REQUIRE(storminess == Approx(1.0f).margin(1e-3f));
}

TEST_CASE("Calm weather leaves the gust settings unchanged", "[wind-storm]")
{
	const auto shape = WindStorm::ShapeGusts({ 0.5f, 1.0f }, 0.0f);
	REQUIRE(shape.coverage == 0.5f);
	REQUIRE(shape.amplitude == 1.0f);
	REQUIRE(WindStorm::RippleScale(0.0f, 0.3f) == 1.0f);
}

TEST_CASE("Storms raise gust coverage and peak but keep disabled gusts off", "[wind-storm]")
{
	const auto storm = WindStorm::ShapeGusts({ 0.5f, 1.0f }, 1.0f);
	REQUIRE(storm.coverage == Approx(0.75f));
	REQUIRE(storm.amplitude == Approx(1.75f));
	const auto off = WindStorm::ShapeGusts({ 0.0f, 0.0f }, 1.0f);
	REQUIRE(off.coverage == 0.0f);
	REQUIRE(off.amplitude == 0.0f);
	REQUIRE(WindStorm::ShapeGusts({ 0.9f, 1.0f }, 1.0f).coverage == 1.0f);
	REQUIRE(WindStorm::RippleScale(1.0f, 0.3f) == Approx(0.3f));
}
