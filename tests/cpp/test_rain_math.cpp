#include "Utils/RainMath.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <numeric>

TEST_CASE("Rain intensity varies with particle density", "[rain]")
{
	using Util::Rain::IntensityFromDensity;
	CHECK(IntensityFromDensity(6.0f) == Catch::Approx(6.0f / 7.0f));
	CHECK(IntensityFromDensity(8.0f) == Catch::Approx(8.0f / 9.0f));
	CHECK(IntensityFromDensity(8.0f) > IntensityFromDensity(6.0f));
	CHECK(IntensityFromDensity(2.0f) > IntensityFromDensity(1.0f));
	CHECK(IntensityFromDensity(0.0f) == 0.0f);
	CHECK(IntensityFromDensity(-1.0f) == 0.0f);
	CHECK(IntensityFromDensity(std::numeric_limits<float>::infinity()) == 0.0f);
}

TEST_CASE("Rain detection accepts modded weather without the rainy flag", "[rain]")
{
	using namespace Util::Rain;
	using Kind = PrecipitationKind;
	const auto rain = DetectWeather({ .authored = Kind::Rain, .authoredDensity = 6.0f });
	const auto heavyRain = DetectWeather({ .authored = Kind::Rain, .authoredDensity = 8.0f });
	CHECK(rain.intensity == IntensityFromDensity(6.0f));
	CHECK(rain.density == 6.0f);
	CHECK(heavyRain.density == 8.0f);
	CHECK(heavyRain.intensity > rain.intensity);
	CHECK(DetectWeather({ .live = Kind::Rain, .liveDensity = 6.0f }).intensity == rain.intensity);
	CHECK(DetectWeather({ .rainFlag = true, .hasParticleData = true }).intensity > 0.0f);
}

TEST_CASE("Rain detection checks for liquid precipitation before applying wetness", "[rain]")
{
	using namespace Util::Rain;
	using Kind = PrecipitationKind;
	CHECK(DetectWeather({}).intensity == 0.0f);
	CHECK(DetectWeather({ .rainFlag = true }).intensity == 0.0f);
	CHECK(DetectWeather({ .hasParticleData = true }).intensity == 0.0f);
	CHECK(DetectWeather({ .authored = Kind::Other, .rainFlag = true, .hasParticleData = true }).intensity == 0.0f);
	CHECK(DetectWeather({ .live = Kind::Other, .authored = Kind::Rain, .rainFlag = true }).intensity == 0.0f);
	CHECK(DetectWeather({ .rainFlag = true, .snowFlag = true, .hasParticleData = true }).intensity == 0.0f);
}

TEST_CASE("Rain density calibration requires two distinct positive finite values", "[rain]")
{
	Util::Rain::DensityRange range;
	CHECK_FALSE(range.Include(std::numeric_limits<float>::infinity()));
	CHECK_FALSE(range.Include(std::numeric_limits<float>::quiet_NaN()));
	CHECK_FALSE(range.Include(-1.0f));
	CHECK_FALSE(range.Include(0.0f));
	CHECK_FALSE(range.HasSpread());
	CHECK(range.Include(6.0f));
	CHECK(range.Include(6.0f));
	CHECK_FALSE(range.HasSpread());
	CHECK(range.Include(8.0f));
	CHECK(range.HasSpread());
	CHECK(range.minimum == 6.0f);
	CHECK(range.maximum == 8.0f);
}

TEST_CASE("Rain detection falls back to live density for scripted rain", "[rain]")
{
	using namespace Util::Rain;
	using Kind = PrecipitationKind;
	const auto fallback = DetectWeather({ .live = Kind::Rain });
	CHECK(fallback.intensity == Catch::Approx(0.5f));
	CHECK(fallback.density == 1.0f);
	CHECK(DetectWeather({ .authored = Kind::Rain, .authoredDensity = -1.0f }).intensity == fallback.intensity);
	CHECK(DetectWeather({ .authored = Kind::Rain, .authoredDensity = 0.0f }).intensity == 0.0f);
	const auto scriptedRain = DetectWeather({ .live = Kind::Rain, .liveDensity = 2.0f, .authoredDensity = 0.0f });
	CHECK(scriptedRain.intensity > fallback.intensity);
	CHECK(scriptedRain.density == 2.0f);
	const auto transitioning = DetectWeather({ .live = Kind::Rain, .authored = Kind::Rain, .liveDensity = 0.25f, .authoredDensity = 3.0f });
	CHECK(transitioning.intensity == IntensityFromDensity(3.0f));
	CHECK(transitioning.density == 3.0f);
}

TEST_CASE("Rain follows the unsigned precipitation fade thresholds", "[rain]")
{
	using namespace Util::Rain;
	CHECK(IncomingRainWeight(64, 0.25f) == 0.0f);
	CHECK(IncomingRainWeight(64, 0.5f) > 0.0f);
	CHECK(IncomingRainWeight(153, 0.60f) == 0.0f);
	CHECK(IncomingRainWeight(153, 0.80f) == Catch::Approx(0.5f));
	CHECK(IncomingRainWeight(255, 0.99f) == 0.0f);
	CHECK(IncomingRainWeight(255, 1.0f) == 1.0f);
	CHECK(OutgoingRainWeight(200, 100.0f / 255.0f) == Catch::Approx(0.5f));
	CHECK(OutgoingRainWeight(200, 200.0f / 255.0f) == 0.0f);
	CHECK(OutgoingRainWeight(255, 0.5f) == Catch::Approx(0.5f));
	CHECK(OutgoingRainWeight(0, 0.0f) == 0.0f);
}

TEST_CASE("Rain effects and surface wetness share the default fade-in", "[rain]")
{
	using namespace Util::Rain;
	const SurfaceWetness storm{ 1.0f, 1.0f };
	CHECK(IncomingRainWeight(0, 0.1f) == 0.0f);
	const float rainWeight = IncomingRainWeight(0, 0.55f);
	CHECK(rainWeight == Catch::Approx(0.5f));
	const auto surface = BlendSurfaceWetness({}, storm, 0.55f, 0, 0);
	CHECK(surface.wetness == Catch::Approx(rainWeight));
	CHECK(surface.puddles == Catch::Approx(rainWeight * rainWeight));
}

TEST_CASE("Regular rain reaches full wetness at the calibrated maximum density", "[rain]")
{
	using namespace Util::Rain;
	using Kind = PrecipitationKind;
	const auto getRain = [](float density) {
		return DetectWeather({ .authored = Kind::Rain, .authoredDensity = density });
	};
	for (const auto range : { DensityRange{ 1.0f, 2.0f }, DensityRange{ 6.0f, 8.0f } }) {
		const auto light = SurfaceTargets(getRain(range.minimum), &range);
		CHECK(light.wetness == Catch::Approx(0.60f));
		CHECK(light.puddles == Catch::Approx(0.36f));
		const auto medium = SurfaceTargets(getRain((range.minimum + range.maximum) / 2.0f), &range);
		CHECK(medium.wetness == Catch::Approx(0.80f));
		CHECK(medium.puddles == Catch::Approx(0.64f));
		const auto heavy = SurfaceTargets(getRain(range.maximum), &range);
		CHECK(heavy.wetness == 1.0f);
		CHECK(heavy.puddles == 1.0f);
		CHECK(SurfaceTargets(getRain(range.minimum / 2.0f), &range).wetness == light.wetness);
		CHECK(SurfaceTargets(getRain(range.maximum + 1.0f), &range).wetness == heavy.wetness);
		CHECK(SurfaceTargets(getRain(0.0f), &range).puddles == 0.0f);
	}

	const DensityRange singleValue{ 2.0f, 2.0f };
	CHECK(SurfaceTargets(getRain(2.0f), &singleValue).wetness == 1.0f);
	CHECK(SurfaceTargets(getRain(2.0f), &singleValue).puddles == 1.0f);
	CHECK(SurfaceTargets(getRain(3.0f), nullptr).wetness == 1.0f);
	CHECK(SurfaceTargets(getRain(0.0f), nullptr).puddles == 0.0f);
}

TEST_CASE("Rain strength uses the calibrated weather density range", "[rain]")
{
	using namespace Util::Rain;
	const auto getRain = [](float density) {
		return DetectWeather({ .authored = PrecipitationKind::Rain, .authoredDensity = density });
	};
	for (const auto range : { DensityRange{ 1.0f, 2.0f }, DensityRange{ 6.0f, 8.0f } }) {
		CHECK(ClassifyRainStrength(getRain(range.minimum), &range) == RainStrength::Light);
		CHECK(ClassifyRainStrength(getRain(std::midpoint(range.minimum, range.maximum)), &range) == RainStrength::Moderate);
		CHECK(ClassifyRainStrength(getRain(range.maximum), &range) == RainStrength::Heavy);
		CHECK(ClassifyRainStrength(getRain(0.0f), &range) == RainStrength::None);
	}
	const DensityRange singleValue{ 2.0f, 2.0f };
	CHECK(ClassifyRainStrength(getRain(2.0f), &singleValue) == RainStrength::Rain);
	CHECK(ClassifyRainStrength(getRain(3.0f), nullptr) == RainStrength::Rain);
	CHECK(ClassifyRainStrength({}, nullptr) == RainStrength::None);
}

TEST_CASE("Rain rate converts millilitres per square metre per second to millimetres per hour", "[rain]")
{
	CHECK(Util::Rain::EstimateRainRateMmPerHour(100.0f, 0.01f) == Catch::Approx(3.6f));
	CHECK(Util::Rain::EstimateRainRateMmPerHour(0.0f, 0.01f) == 0.0f);
}

TEST_CASE("Wetness crossfades between rainy weathers and retains puddles while drying", "[rain]")
{
	using namespace Util::Rain;
	const SurfaceWetness rain{ 0.62f, 0.38f };
	const SurfaceWetness storm{ 1.0f, 1.0f };
	const auto building = BlendSurfaceWetness(rain, storm, 0.5f, 153, 103);
	CHECK(building.wetness == Catch::Approx(0.81f));
	CHECK(building.puddles == Catch::Approx(0.69f));
	const auto fading = BlendSurfaceWetness(storm, rain, 0.5f, 153, 103);
	CHECK(fading.wetness == Catch::Approx(0.81f));
	CHECK(fading.puddles > building.puddles);
	CHECK(BlendSurfaceWetness(storm, rain, 1.0f, 153, 103).puddles == rain.puddles);
	CHECK(BlendSurfaceWetness({}, storm, 0.5f, 153, 103).wetness == 0.0f);
	const auto wetting = BlendSurfaceWetness({}, storm, 0.8f, 153, 103);
	CHECK(wetting.wetness > 0.0f);
	CHECK(wetting.puddles < wetting.wetness);
	const auto drying = BlendSurfaceWetness(storm, {}, 0.7f, 153, 103);
	CHECK(drying.wetness < 1.0f);
	CHECK(drying.puddles > drying.wetness);
	CHECK(BlendSurfaceWetness(storm, {}, 1.0f, 153, 103).puddles == 0.0f);
	CHECK(BlendSurfaceWetness(storm, {}, 0.7f, 153, 200).wetness == 1.0f);
}

TEST_CASE("Surfaces dry gradually when precipitation fades out at the end", "[rain]")
{
	using namespace Util::Rain;
	const SurfaceWetness storm{ 1.0f, 1.0f };
	const auto beforeDrying = BlendSurfaceWetness(storm, {}, 0.9f, 153, 255);
	CHECK(beforeDrying.wetness == 1.0f);
	CHECK(beforeDrying.puddles == 1.0f);

	const auto halfwayDry = BlendSurfaceWetness(storm, {}, 0.95f, 153, 255);
	CHECK(halfwayDry.wetness == Catch::Approx(0.5f));
	CHECK(halfwayDry.puddles == Catch::Approx(std::sqrt(0.5f)));
	CHECK(BlendSurfaceWetness(storm, {}, 0.95f, 153, 254).wetness == halfwayDry.wetness);
	CHECK(OutgoingRainWeight(255, 0.95f) == Catch::Approx(0.05f));

	const auto nearlyDry = BlendSurfaceWetness(storm, {}, 0.99f, 153, 255);
	CHECK(nearlyDry.wetness == Catch::Approx(0.1f));
	CHECK(nearlyDry.puddles == Catch::Approx(std::sqrt(0.1f)));
	const auto dry = BlendSurfaceWetness(storm, {}, 1.0f, 153, 255);
	CHECK(dry.wetness == 0.0f);
	CHECK(dry.puddles == 0.0f);
}
