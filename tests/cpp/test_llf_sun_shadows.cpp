// Unit tests for the experimental sun shadow options
// (src/Features/LightLimitFix/SunShadowSettings.h).

#include "Features/LightLimitFix/SunShadowSettings.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

using LightLimitFixSunShadows::Settings;

namespace
{
	struct Flags
	{
		uint32_t TexelSizedSunShadows = 7;
		uint32_t SmoothSunShadowEdges = 7;
	};
}

TEST_CASE("Sun shadow options are off by default", "[llf][sun-shadows]")
{
	Flags flags;
	LightLimitFixSunShadows::Apply(Settings{}, flags);
	REQUIRE(flags.TexelSizedSunShadows == 0u);
	REQUIRE(flags.SmoothSunShadowEdges == 0u);
	REQUIRE_FALSE(nlohmann::json::object().get<Settings>().TexelSized);
	REQUIRE_FALSE(nlohmann::json::object().get<Settings>().SmoothEdges);
}

TEST_CASE("Sun shadow options persist and reach their own flags", "[llf][sun-shadows]")
{
	for (const bool texelSized : { false, true }) {
		for (const bool smoothEdges : { false, true }) {
			const auto saved = nlohmann::json(Settings{ texelSized, smoothEdges }).dump();
			Flags flags;
			LightLimitFixSunShadows::Apply(nlohmann::json::parse(saved).get<Settings>(), flags);
			REQUIRE(flags.TexelSizedSunShadows == (texelSized ? 1u : 0u));
			REQUIRE(flags.SmoothSunShadowEdges == (smoothEdges ? 1u : 0u));
		}
	}
}
