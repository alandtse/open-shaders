#include "Utils/WeatherStormMath.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <limits>

using Catch::Approx;
namespace WeatherStorm = Util::WeatherStorm;

TEST_CASE("Weather type and wind speed classify storminess", "[weather-storm]")
{
	const WeatherStorm::Weights weights{};
	REQUIRE(WeatherStorm::Classify({}) == 0.0f);
	REQUIRE(WeatherStorm::Classify({ .windSpeed = weights.calmWindSpeed }) == 0.0f);
	REQUIRE(WeatherStorm::Classify({ .cloudy = true }) == weights.cloudy);
	REQUIRE(WeatherStorm::Classify({ .snowy = true, .cloudy = true }) == weights.snow);
	REQUIRE(WeatherStorm::Classify({ .rainy = true, .snowy = true }) == weights.rainy);
	REQUIRE(WeatherStorm::Classify({ .cloudy = true, .windSpeed = 1.0f }) == 1.0f);
}

TEST_CASE("Storminess weights are caller configurable and bounded", "[weather-storm]")
{
	REQUIRE(WeatherStorm::Classify({ .rainy = true }, { .rainy = 0.5f }) == 0.5f);
	REQUIRE(WeatherStorm::Classify({ .rainy = true }, { .rainy = 4.0f }) == 1.0f);
	const WeatherStorm::Weights inverted{ .calmWindSpeed = 0.5f, .stormWindSpeed = 0.5f };
	REQUIRE(WeatherStorm::Classify({ .windSpeed = 0.5f }, inverted) == 0.0f);
	REQUIRE(WeatherStorm::Classify({ .windSpeed = 0.6f }, inverted) == 1.0f);
}

TEST_CASE("Weather transitions blend between the two weathers", "[weather-storm]")
{
	REQUIRE(WeatherStorm::Blend(0.0f, 1.0f, 0.0f) == 0.0f);
	REQUIRE(WeatherStorm::Blend(0.0f, 1.0f, 0.25f) == Approx(0.25f));
	REQUIRE(WeatherStorm::Blend(1.0f, 0.0f, 1.0f) == 0.0f);
	REQUIRE(WeatherStorm::Blend(0.0f, 1.0f, std::numeric_limits<float>::quiet_NaN()) == 1.0f);
}
