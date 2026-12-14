#include <cmath>
#include <limits>

#include "Features/ScreenSpacePhysicalParticles/PhysicalSnow/SnowWeather.h"

#include <catch2/catch_test_macros.hpp>

using namespace PhysicalSnowWeather;

TEST_CASE("Snow scales blizzard settings by weather precipitation", "[sspp][snow]")
{
	Properties blizzard;
	CHECK(ScaleToPrecipitation(blizzard, kBlizzardParticleDensity, kBlizzardGravityVelocity) == blizzard);
	const auto overcast = ScaleToPrecipitation(blizzard, 3.0F, 100.0F);
	CHECK(std::abs(overcast.emissionDensity - blizzard.emissionDensity * .5F) < 1e-6F);
	CHECK(overcast.fallSpeedMeters == blizzard.fallSpeedMeters);
	const auto lite = ScaleToPrecipitation(blizzard, 1.0F, 90.0F);
	CHECK(std::abs(lite.emissionDensity - blizzard.emissionDensity / 6.0F) < 1e-6F);
	CHECK(std::abs(lite.fallSpeedMeters - blizzard.fallSpeedMeters * .9F) < 1e-6F);
	const auto extreme = ScaleToPrecipitation(blizzard, 90.0F, 1000.0F);
	CHECK(extreme.emissionDensity == blizzard.emissionDensity * kMaximumDensityScale);
	CHECK(extreme.fallSpeedMeters == blizzard.fallSpeedMeters * kMaximumFallScale);
	CHECK(ScaleToPrecipitation(blizzard, 6.0F, 1.0F).fallSpeedMeters == blizzard.fallSpeedMeters * kMinimumFallScale);
	CHECK(ScaleToPrecipitation(blizzard, 0.0F, std::numeric_limits<float>::quiet_NaN()) == blizzard);
	CHECK(ScaleToPrecipitation(blizzard, -1.0F, -70.0F) == blizzard);
	blizzard.fallSpeedMeters = 7.0F;
	CHECK(ScaleToPrecipitation(blizzard, 6.0F, 200.0F).fallSpeedMeters == 8.0F);
}
