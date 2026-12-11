#include "Features/TreeWind/TreeWindPresets.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	struct MockTreeWindSettings
	{
		bool Enabled = false;
		float Amplitude = TreeWindPresets::kDefault.amplitude;
		float BaseSpeed = TreeWindPresets::kDefault.baseSpeed;
		float WindSpeedGain = TreeWindPresets::kDefault.windSpeedGain;
		float BendExponent = TreeWindPresets::kDefault.bendExponent;
		float TreeSpread = TreeWindPresets::kDefault.treeSpread;
		float Flutter = TreeWindPresets::kDefault.flutter;
		float FlutterShare = TreeWindPresets::kDefault.flutterShare;
		float FlutterSpeed = TreeWindPresets::kDefault.flutterSpeed;
		float MinDistance = 10000.0f;
		float NearScale = 0.6f;
		float NearRampEnd = 40000.0f;
		float GustStrengthCalm = TreeWindPresets::kDefault.gustStrengthCalm;
		float GustRarityCalm = TreeWindPresets::kDefault.gustRarityCalm;
		float GustStrengthStorm = TreeWindPresets::kDefault.gustStrengthStorm;
		float GustRarityStorm = TreeWindPresets::kDefault.gustRarityStorm;
		bool TreeModSupport = true;
	};
}

TEST_CASE("TreeWindPresets order tiers monotonically and round-trip Match", "[features][tree_wind]")
{
	const auto& gentle = TreeWindPresets::kPresets[static_cast<size_t>(TreeWindPresets::Preset::Gentle)];
	const auto& def = TreeWindPresets::kPresets[static_cast<size_t>(TreeWindPresets::Preset::Default)];
	const auto& windy = TreeWindPresets::kPresets[static_cast<size_t>(TreeWindPresets::Preset::Windy)];

	REQUIRE(gentle.amplitude < def.amplitude);
	REQUIRE(def.amplitude < windy.amplitude);
	REQUIRE(gentle.baseSpeed < def.baseSpeed);
	REQUIRE(def.baseSpeed < windy.baseSpeed);
	REQUIRE(gentle.flutter < def.flutter);
	REQUIRE(def.flutter < windy.flutter);
	REQUIRE(gentle.flutterShare < def.flutterShare);
	REQUIRE(def.flutterShare < windy.flutterShare);
	REQUIRE(gentle.gustStrengthCalm < def.gustStrengthCalm);
	REQUIRE(def.gustStrengthCalm < windy.gustStrengthCalm);
	REQUIRE(gentle.gustStrengthStorm < def.gustStrengthStorm);
	REQUIRE(def.gustStrengthStorm < windy.gustStrengthStorm);
	REQUIRE(gentle.gustRarityCalm >= def.gustRarityCalm);
	REQUIRE(def.gustRarityCalm >= windy.gustRarityCalm);
	REQUIRE(gentle.gustRarityStorm >= def.gustRarityStorm);
	REQUIRE(def.gustRarityStorm >= windy.gustRarityStorm);

	MockTreeWindSettings settings;
	REQUIRE(TreeWindPresets::Match(settings) == static_cast<int>(TreeWindPresets::Preset::Default));

	settings.Enabled = true;
	settings.MinDistance = 12345.0f;
	settings.NearScale = 0.8f;
	settings.NearRampEnd = 50000.0f;
	settings.TreeModSupport = false;

	TreeWindPresets::Apply(TreeWindPresets::Preset::Gentle, settings);
	REQUIRE(TreeWindPresets::Match(settings) == static_cast<int>(TreeWindPresets::Preset::Gentle));
	REQUIRE(settings.Enabled);
	REQUIRE(settings.MinDistance == 12345.0f);
	REQUIRE(settings.NearScale == 0.8f);
	REQUIRE(settings.NearRampEnd == 50000.0f);
	REQUIRE_FALSE(settings.TreeModSupport);

	TreeWindPresets::Apply(TreeWindPresets::Preset::Windy, settings);
	REQUIRE(TreeWindPresets::Match(settings) == static_cast<int>(TreeWindPresets::Preset::Windy));

	settings.Amplitude += 1.0f;
	REQUIRE(TreeWindPresets::Match(settings) == -1);

	TreeWindPresets::Apply(static_cast<TreeWindPresets::Preset>(99), settings);
	REQUIRE(TreeWindPresets::Match(settings) == static_cast<int>(TreeWindPresets::Preset::Default));
}
