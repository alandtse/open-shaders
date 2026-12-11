#include "Features/TreeWind/TreeWindPresets.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <tuple>

namespace
{
	struct MockTreeWindSettings
	{
		bool Enabled = false;
		float Amplitude = TreeWindPresets::kDefault.amplitude;
		float BaseSpeed = TreeWindPresets::kDefault.baseSpeed;
		float WindSpeedGain = 0.7f;
		float BendExponent = 1.0f;
		float TreeSpread = 6.0f;
		float Flutter = TreeWindPresets::kDefault.flutter;
		float FlutterShare = TreeWindPresets::kDefault.flutterShare;
		float FlutterSpeed = 7.0f;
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

TEST_CASE("TreeWindPresets leaves ungoverned settings alone when a tier is applied", "[features][tree_wind]")
{
	MockTreeWindSettings settings;
	settings.WindSpeedGain = 2.5f;
	settings.BendExponent = 2.75f;
	settings.TreeSpread = 1.5f;
	settings.FlutterSpeed = 12.0f;

	for (auto preset : { TreeWindPresets::Preset::Gentle, TreeWindPresets::Preset::Default, TreeWindPresets::Preset::Windy }) {
		TreeWindPresets::Apply(preset, settings);
		REQUIRE(settings.WindSpeedGain == 2.5f);
		REQUIRE(settings.BendExponent == 2.75f);
		REQUIRE(settings.TreeSpread == 1.5f);
		REQUIRE(settings.FlutterSpeed == 12.0f);
	}
}

namespace
{
	constexpr size_t kTierCount = TreeWindPresets::kPresets.size();

	std::array<float, TreeWindPresets::kFieldCount> Flatten(const TreeWindPresets::Values& a_preset)
	{
		return std::apply([](const auto&... a_values) {
			return std::array<float, TreeWindPresets::kFieldCount>{ a_values... };
		},
			a_preset.Fields());
	}
}

TEST_CASE("TreeWindPresets table holds only fields that discriminate between tiers", "[features][tree_wind]")
{
	REQUIRE(kTierCount >= 2);

	for (size_t field = 0; field < TreeWindPresets::kFieldCount; ++field) {
		std::array<float, kTierCount> distinct{};
		size_t distinctCount = 0;
		for (const auto& preset : TreeWindPresets::kPresets) {
			const float value = Flatten(preset)[field];
			const bool known = std::any_of(distinct.begin(), distinct.begin() + distinctCount, [value](float a_seen) {
				return Util::ApproxEqual(a_seen, value, TreeWindPresets::kMatchEpsilon);
			});
			if (!known)
				distinct[distinctCount++] = value;
		}
		INFO("field index " << field << " holds " << distinctCount << " distinct values across tiers");
		REQUIRE(distinctCount >= 2);
	}
}

TEST_CASE("TreeWindPresets tiers stay separated by far more than the match tolerance", "[features][tree_wind]")
{
	for (size_t i = 0; i < kTierCount; ++i) {
		for (size_t j = i + 1; j < kTierCount; ++j) {
			const auto left = Flatten(TreeWindPresets::kPresets[i]);
			const auto right = Flatten(TreeWindPresets::kPresets[j]);
			float widest = 0.0f;
			for (size_t k = 0; k < TreeWindPresets::kFieldCount; ++k)
				widest = std::max(widest, std::abs(left[k] - right[k]));
			INFO("tier " << i << " vs " << j << " widest gap " << widest);
			REQUIRE(widest > 10.0f * TreeWindPresets::kMatchEpsilon);
		}
	}
}
