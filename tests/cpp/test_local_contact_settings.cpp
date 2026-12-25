// Unit tests for the local light contact shadow options
// (src/Features/ScreenSpaceShadows/LocalContactSettings.h).

#include "Features/ScreenSpaceShadows/LocalContactSettings.h"

#include <catch2/catch_test_macros.hpp>

#include <limits>

using LocalContact::MigrateLightLimitFixSettings;
using nlohmann::json;

namespace
{
	json LegacyConfig(bool a_enabled, bool a_particles)
	{
		return { { "Light Limit Fix", {
										  { "EnableContactShadows", a_enabled },
										  { "ContactShadowMaxSteps", 8 },
										  { "ContactShadowMaxDistance", 2000.0 },
										  { "ContactShadowLength", 8.0 },
										  { "ContactShadowDepthThickness", 16.0 },
										  { "ContactShadowMinIntensity", 0.25 },
										  { "EnableParticleContactShadows", a_particles },
										  { "SunLitHair", false },
									  } } };
	}
}

TEST_CASE("Local contact strength out of range is clamped", "[sss][local-contact]")
{
	LocalContact::Settings settings;
	settings.LocalContactStrength = 7.0f;
	LocalContact::Sanitize(settings);
	CHECK(settings.LocalContactStrength == 1.0f);
	settings.LocalContactStrength = std::numeric_limits<float>::quiet_NaN();
	LocalContact::Sanitize(settings);
	CHECK(settings.LocalContactStrength == 0.0f);
}

TEST_CASE("Enabled Light Limit Fix contact shadows keep their coverage", "[sss][local-contact]")
{
	for (const bool particles : { false, true }) {
		auto config = LegacyConfig(true, particles);
		config["Screen Space Shadows"] = { { "LocalContactEnable", false }, { "Enable", 1 } };
		MigrateLightLimitFixSettings(config);
		CHECK(config["Light Limit Fix"] == json{ { "SunLitHair", false } });
		CHECK(config["Screen Space Shadows"]["Enable"] == 1);
		const auto settings = config["Screen Space Shadows"].get<LocalContact::Settings>();
		CHECK(settings.LocalContactEnable);
		CHECK(settings.LocalContactWater);
		CHECK(settings.LocalContactCarriedLights);
		CHECK(settings.LocalContactParticleLights == particles);
	}
}

TEST_CASE("Disabled Light Limit Fix contact shadows leave the new options alone", "[sss][local-contact]")
{
	auto config = LegacyConfig(false, true);
	MigrateLightLimitFixSettings(config);
	CHECK(config["Light Limit Fix"] == json{ { "SunLitHair", false } });
	CHECK_FALSE(config.contains("Screen Space Shadows"));
}

TEST_CASE("A malformed destination keeps enabled contact shadows for a later load", "[sss][local-contact]")
{
	auto config = LegacyConfig(true, true);
	config["Screen Space Shadows"] = 1;
	const auto expected = config;
	MigrateLightLimitFixSettings(config);
	CHECK(config == expected);
}

TEST_CASE("Migrating contact shadows twice changes nothing", "[sss][local-contact]")
{
	auto config = LegacyConfig(true, true);
	MigrateLightLimitFixSettings(config);
	config["Screen Space Shadows"]["LocalContactEnable"] = false;
	const auto expected = config;
	MigrateLightLimitFixSettings(config);
	CHECK(config == expected);
}
