#include "Features/Effects11/SettingsOwnership.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>
#include <utility>

namespace
{
	using E11Handoff::Ownership;

	constexpr std::array<std::pair<std::string_view, bool Ownership::*>, 9> kOwnedFeatures{ {
		{ "ImageBasedLighting", &Ownership::imageBasedLighting },
		{ "CloudShadows", &Ownership::cloudShadows },
		{ "ExponentialHeightFog", &Ownership::heightFog },
		{ "ProceduralAurora", &Ownership::proceduralAurora },
		{ "PhysicalSky", &Ownership::physicalSky },
		{ "LinearLighting", &Ownership::linearLighting },
		{ "PostProcessing", &Ownership::postProcessing },
		{ "ProceduralSun", &Ownership::proceduralSun },
		{ "RainRefraction", &Ownership::rainRefraction },
	} };
}

TEST_CASE("Effects11 locks only the feature whose settings it owns", "[effects11]")
{
	for (const auto& [owner, flag] : kOwnedFeatures) {
		Ownership ownership;
		ownership.*flag = true;
		for (const auto& [name, unused] : kOwnedFeatures) {
			CAPTURE(std::string(owner), std::string(name));
			REQUIRE((E11Handoff::FindSettingsLock(name, ownership) != E11Handoff::SettingsLock::None) == (name == owner));
		}
	}
}

TEST_CASE("Effects11 gives Linear Lighting its own banner", "[effects11]")
{
	const Ownership ownership{ .heightFog = true, .linearLighting = true };
	REQUIRE(E11Handoff::FindSettingsLock("LinearLighting", ownership) == E11Handoff::SettingsLock::LinearLighting);
	REQUIRE(E11Handoff::FindSettingsLock("ExponentialHeightFog", ownership) == E11Handoff::SettingsLock::Managed);
}

TEST_CASE("Effects11 locks nothing when it owns nothing or the feature is unrelated", "[effects11]")
{
	for (const auto& [name, unused] : kOwnedFeatures)
		REQUIRE(E11Handoff::FindSettingsLock(name, {}) == E11Handoff::SettingsLock::None);
	Ownership everything;
	for (const auto& [name, flag] : kOwnedFeatures)
		everything.*flag = true;
	REQUIRE(E11Handoff::FindSettingsLock("ScreenSpaceGI", everything) == E11Handoff::SettingsLock::None);
	REQUIRE(E11Handoff::FindSettingsLock("", everything) == E11Handoff::SettingsLock::None);
}
