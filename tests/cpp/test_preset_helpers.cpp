#include "Utils/MathUtils.h"
#include "Utils/PresetHelpers.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <limits>
#include <span>

TEST_CASE("ApproxEqual compares finite values within tolerance", "[utils][math]")
{
	REQUIRE(Util::ApproxEqual(1.0f, 1.0005f, 0.001f));
	REQUIRE_FALSE(Util::ApproxEqual(1.0f, 1.002f, 0.001f));
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	REQUIRE_FALSE(Util::ApproxEqual(nan, nan, 0.001f));
	REQUIRE_FALSE(Util::ApproxEqual(inf, inf, 0.001f));
}

TEST_CASE("MatchPreset finds matching entry index or returns -1", "[utils][presets]")
{
	struct SamplePreset
	{
		float amplitude;
		float speed;
	};
	constexpr std::array<SamplePreset, 3> kPresets{ {
		{ 15.0f, 0.10f },
		{ 25.0f, 0.15f },
		{ 40.0f, 0.20f },
	} };

	REQUIRE(Util::MatchPreset(kPresets, [](const SamplePreset& preset) {
		return Util::ApproxEqual(preset.amplitude, 25.0f) && Util::ApproxEqual(preset.speed, 0.15f);
	}) == 1);

	REQUIRE(Util::MatchPreset(std::span(kPresets).subspan(1), [](const SamplePreset& preset) {
		return Util::ApproxEqual(preset.amplitude, 40.0f);
	}) == 1);

	REQUIRE(Util::MatchPreset(kPresets, [](const SamplePreset& preset) {
		return Util::ApproxEqual(preset.amplitude, 99.0f);
	}) == -1);

	REQUIRE(Util::MatchPreset(std::span<const SamplePreset>{}, [](const SamplePreset&) {
		return true;
	}) == -1);
}
