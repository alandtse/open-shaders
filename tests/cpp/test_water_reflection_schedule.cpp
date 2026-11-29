#include "WaterReflectionSchedule.h"

#include <catch2/catch_test_macros.hpp>
#include <vector>

TEST_CASE("Water reflections rotate all six faces and clear once per update", "[water-reflections]")
{
	WaterReflectionSchedule schedule;
	std::vector<int> masks;
	const auto render = [&](WaterReflectionSchedule::Draw draw) {
		REQUIRE(draw.clearScenes);
		masks.push_back(draw.faceMask);
	};
	for (std::size_t update = 0; update < 7; ++update) {
		schedule.Submit({ 1, true, false, false }, true, render);
		REQUIRE(masks.size() == update);
		schedule.Submit({ 2, true, true, false }, true, render);
	}
	CHECK(masks == std::vector<int>{ 1, 2, 16, 4, 8, 32, 1 });
}

TEST_CASE("Water reflections forward native draws for other batch shapes", "[water-reflections]")
{
	WaterReflectionSchedule schedule;
	std::vector<WaterReflectionSchedule::Draw> draws;
	std::vector<WaterReflectionSchedule::Draw> expected;
	const auto submit = [&](int mask, bool last, bool enabled) {
		WaterReflectionSchedule::Draw draw{ mask, mask == 1, last, mask == 2 };
		expected.push_back(draw);
		schedule.Submit(draw, enabled, [&](auto output) { draws.push_back(output); });
	};
	SECTION("full six-face update")
	{
		for (int face = 0; face < 6; ++face)
			submit(1 << face, face == 5, true);
	}
	SECTION("single native call") { submit(8, true, true); }
	SECTION("combined native face mask")
	{
		submit(1, false, true);
		submit(63, true, true);
	}
	SECTION("disabled")
	{
		submit(1, false, false);
		submit(2, true, false);
	}
	SECTION("disabled while a face is held")
	{
		submit(1, false, true);
		submit(2, true, false);
	}
	REQUIRE(draws.size() == expected.size());
	for (std::size_t i = 0; i < draws.size(); ++i) {
		CHECK(draws[i].faceMask == expected[i].faceMask);
		CHECK(draws[i].arg3 == expected[i].arg3);
		CHECK(draws[i].clearScenes == expected[i].clearScenes);
		CHECK(draws[i].arg5 == expected[i].arg5);
	}
}
