#include "Features/InteriorSun/Settings.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Interior Sun composes directional and volumetric intensity independently", "[interior-sun]")
{
	InteriorSunSettings settings;
	REQUIRE(settings.GetDirectionalIntensity(true) == 1.0f);
	REQUIRE(settings.GetVolumetricIntensity(true) == 1.0f);

	settings.GlobalDirectionalIntensity = 2.0f;
	settings.InteriorDirectionalIntensity = 0.25f;
	settings.GlobalVolumetricIntensity = 0.5f;
	settings.InteriorVolumetricIntensity = 3.0f;
	CHECK(settings.GetDirectionalIntensity(true) == 0.5f);
	CHECK(settings.GetVolumetricIntensity(true) == 1.5f);
	CHECK(settings.GetDirectionalIntensity(false) == 1.0f);
	CHECK(settings.GetVolumetricIntensity(false) == 1.0f);

	SECTION("Zero global intensity")
	{
		settings.GlobalDirectionalIntensity = 0.0f;
		settings.GlobalVolumetricIntensity = 0.0f;
	}
	SECTION("Zero scene intensity")
	{
		settings.InteriorDirectionalIntensity = 0.0f;
		settings.InteriorVolumetricIntensity = 0.0f;
	}
	CHECK(settings.GetDirectionalIntensity(true) == 0.0f);
	CHECK(settings.GetVolumetricIntensity(true) == 0.0f);
	CHECK(settings.GetDirectionalIntensity(false) == 1.0f);
	CHECK(settings.GetVolumetricIntensity(false) == 1.0f);
}
