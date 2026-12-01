#include <catch2/catch_test_macros.hpp>

#include "Features/PhysicalSky/AtmosphereLutCache.h"

using namespace PhysicalSkyLut;

namespace
{
	struct Vector
	{
		float x = 0.f, y = 0.f, z = 0.f;
	};

	struct AtmosphereData
	{
		float rPlanet = 1.f, rAtmosphere = 2.f;
		float rayleighFalloff = 3.f, aerosolFalloff = 4.f;
		float ozoneAltitude = 5.f, ozoneThickness = 6.f;
		Vector rayleighScatter, aerosolScatter, aerosolAbsorption, ozoneAbsorption;
		Vector groundAlbedo, diskAngularRadius;
	};
}

TEST_CASE("Atmosphere LUTs regenerate only when their constants change", "[atmospherelutcache]")
{
	AtmosphereData data;
	AtmosphereLutCache cache;
	REQUIRE(cache.Update(MakeAtmosphereLutKey(data)));
	REQUIRE_FALSE(cache.Update(MakeAtmosphereLutKey(data)));

	data.groundAlbedo.z = .5f;
	REQUIRE(cache.Update(MakeAtmosphereLutKey(data)));
	data.diskAngularRadius.x = .01f;
	REQUIRE(cache.Update(MakeAtmosphereLutKey(data)));
	data.diskAngularRadius.y = .02f;
	REQUIRE_FALSE(cache.Update(MakeAtmosphereLutKey(data)));
}

TEST_CASE("Invalidated atmosphere LUTs regenerate", "[atmospherelutcache]")
{
	AtmosphereLutCache cache;
	const auto key = MakeAtmosphereLutKey(AtmosphereData{});
	REQUIRE(cache.Update(key));
	cache.Invalidate();
	REQUIRE(cache.Update(key));
}
