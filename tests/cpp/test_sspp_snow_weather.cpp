#include <cmath>
#include <cstddef>
#include <limits>
#include <nlohmann/json.hpp>

#include "Features/ScreenSpacePhysicalParticles/PhysicalSnow/SnowWeather.h"

#include <catch2/catch_test_macros.hpp>

using namespace PhysicalSnowWeather;

TEST_CASE("Snow profiles resolve overrides and inherit live defaults", "[sspp][snow]")
{
	Properties defaults;
	CHECK(Parse({ { "Brightness", .7 }, { "Coverage", 4 }, { "CoatingBrightness", .5 } }).Resolve(defaults).coverage == 4);
	CHECK(Parse(nlohmann::json::object()).Resolve(defaults).coatingBrightness == .75F);
	CHECK(defaults.stretch == 1);
	CHECK(Parse({ { "Stretch", 3 } }).Resolve(defaults).stretch == 3);
	defaults.stretch = 2;
	CHECK(Parse(nlohmann::json::object()).Resolve(defaults).stretch == 2);
	CHECK(Parse({ { "Stretch", 99 } }).Resolve(defaults).stretch == 6);
	CHECK(Parse({ { "GravityMeters", 20 } }).Resolve(defaults) == defaults);
	const auto partial = Parse({ { "EmissionDensity", 2.0F }, { "Opacity", .8F } });
	auto resolved = partial.Resolve(defaults);
	CHECK(resolved.emissionDensity == 2);
	CHECK(resolved.opacity == .8F);
	CHECK(resolved.fallSpeedMeters == defaults.fallSpeedMeters);
	defaults.minimumSize = 5;
	defaults.maximumSize = 9;
	defaults.fallSpeedMeters = 2.1F;
	resolved = partial.Resolve(defaults);
	CHECK(resolved.minimumSize == 5);
	CHECK(resolved.fallSpeedMeters == 2.1F);
	CHECK(Parse({ { "MinimumSize", 19 } }).Resolve(defaults).maximumSize == 19);
	CHECK(Parse({ { "Opacity", 3 } }).Resolve(defaults).opacity == 1);
	CHECK(Parse({ { "ActorMinimumLandingNormalZ", 1 }, { "ActorMaximumNormalSpeedMeters", 0 },
					{ "ActorMaximumTangentSpeedMeters", 0 }, { "MinimumLandingNormalZ", 1 }, { "SolidBounce", 1 } })
			  .Resolve(defaults) == defaults);
}

TEST_CASE("Snow profile parsing rejects malformed fields and clamps every property", "[sspp][snow]")
{
	for (const auto& bad : { nlohmann::json{ { "EmissionDensity", "heavy" } }, nlohmann::json{ { "SpawnRadiusMeters", 10 } },
			 nlohmann::json{ { "Unknown", 1 } }, nlohmann::json{ { "Opacity", std::numeric_limits<float>::infinity() } } }) {
		CHECK_THROWS(Parse(bad));
	}
	for (std::size_t i = 0; i < fields.size(); ++i) {
		const auto& field = fields[i];
		const auto p = Parse({ { field.key, field.maximum } });
		REQUIRE(p.values[i].has_value());
		CHECK(*p.values[i] == field.maximum);
	}
}

TEST_CASE("Snow blending interpolates properties and clears dry emission", "[sspp][snow]")
{
	Properties light, heavy;
	light.emissionDensity = 1;
	heavy.emissionDensity = 4;
	light.opacity = .25F;
	heavy.opacity = 1;
	light.stretch = 1;
	heavy.stretch = 5;
	for (unsigned step = 0; step <= 100; ++step) {
		const float t = step / 100.0F;
		CHECK(std::abs(Blend(light, true, heavy, true, t).stretch - (1 + 4 * t)) < 1e-5F);
		CHECK(std::abs(Blend(light, true, heavy, true, t).emissionDensity - (1 + 3 * t)) < 1e-5F);
		CHECK(std::abs(Blend(light, true, heavy, false, t).emissionDensity - (1 - t)) < 1e-5F);
		CHECK(std::abs(Blend(light, false, heavy, true, t).emissionDensity - 4 * t) < 1e-5F);
		CHECK(Blend(light, false, heavy, false, t).emissionDensity == 0);
		CHECK(Blend(light, false, heavy, true, t).opacity == heavy.opacity);
	}
}

TEST_CASE("Snow scene overrides apply once and keep unrelated fields", "[sspp][snow]")
{
	Properties light, heavy;
	light.emissionDensity = 1;
	heavy.emissionDensity = 4;
	light.opacity = .25F;
	heavy.opacity = 1;
	light.stretch = 1;
	heavy.stretch = 5;
	const auto scene = Parse({ { "EmissionDensity", 2.0F }, { "Opacity", .6F } });
	for (unsigned step = 0; step <= 100; ++step) {
		const float t = step / 100.0F;
		const auto snowy = Blend(light, true, heavy, true, t, scene);
		CHECK(snowy.emissionDensity == 2);
		CHECK(snowy.opacity == .6F);
		CHECK(std::abs(snowy.stretch - (1 + 4 * t)) < 1e-5F);
		CHECK(std::abs(Blend(light, true, heavy, false, t, scene).emissionDensity - 2 * (1 - t)) < 1e-5F);
		CHECK(std::abs(Blend(light, false, heavy, true, t, scene).emissionDensity - 2 * t) < 1e-5F);
		CHECK(Blend(light, false, heavy, false, t, scene).emissionDensity == 0);
	}
	CHECK(Blend(light, true, heavy, true, 2).emissionDensity == 4);
	CHECK(Blend(light, true, heavy, true, NAN).emissionDensity == 4);
}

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
