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
		schedule.Submit({ 1, true, false, false }, render);
		REQUIRE(masks.size() == update);
		schedule.Submit({ 2, true, true, false }, render);
	}
	CHECK(masks == std::vector<int>{ 1, 2, 16, 4, 8, 32, 1 });
}

TEST_CASE("Relocation starts a complete rotation at the ground face", "[water-reflections]")
{
	WaterReflectionSchedule schedule;
	std::vector<int> masks;
	const auto render = [&](WaterReflectionSchedule::Draw draw) { masks.push_back(draw.faceMask); };
	for (int frame = 0; frame < 9; ++frame) {
		schedule.Submit({ 1, true, false, false }, render);
		if (frame == 3)
			schedule.RestartAtGround();
		schedule.Submit({ 2, true, true, false }, render);
	}
	CHECK(masks == std::vector<int>{ 1, 2, 16, 32, 1, 2, 16, 4, 8 });
}

TEST_CASE("Water reflections forward native draws for other batch shapes", "[water-reflections]")
{
	WaterReflectionSchedule schedule;
	std::vector<WaterReflectionSchedule::Draw> draws;
	std::vector<WaterReflectionSchedule::Draw> expected;
	const auto submit = [&](int mask, bool last) {
		WaterReflectionSchedule::Draw draw{ mask, mask == 1, last, mask == 2 };
		expected.push_back(draw);
		schedule.Submit(draw, [&](auto output) { draws.push_back(output); });
	};
	SECTION("full six-face update")
	{
		for (int face = 0; face < 6; ++face)
			submit(1 << face, face == 5);
	}
	SECTION("single native call") { submit(8, true); }
	SECTION("combined native face mask")
	{
		submit(1, false);
		submit(63, true);
	}
	REQUIRE(draws.size() == expected.size());
	for (std::size_t i = 0; i < draws.size(); ++i) {
		CHECK(draws[i].faceMask == expected[i].faceMask);
		CHECK(draws[i].arg3 == expected[i].arg3);
		CHECK(draws[i].clearScenes == expected[i].clearScenes);
		CHECK(draws[i].arg5 == expected[i].arg5);
	}
}
