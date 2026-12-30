#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <latch>
#include <limits>
#include <thread>
#include <winrt/base.h>

#include "CSEditor/SceneManager/SceneEntryDraft.h"
#include "CSEditor/SceneManager/SceneEntryPrecedence.h"
#include "CSEditor/SceneManager/ScenePresetPauses.h"
#include "Presets/BaseSettingsCustomization.h"
#include "Presets/BaselineCompatibility.h"
#include "Presets/LegacyPreset.h"
#include "Presets/PresetActivation.h"
#include "Presets/PresetContent.h"
#include "Presets/PresetState.h"
#include "Utils/RenderTaskQueue.h"
#include "Utils/SettingsPatch.h"

static bool Conflicts(const PresetActivation::Footprint& first, const PresetActivation::Footprint& second)
{
	return !PresetActivation::ConflictingAddresses(first, second).empty();
}

TEST_CASE("Wetness presets import the old multiplier only when the pack omits hair wetness", "[presets][baseline-compatibility]")
{
	using File = BaselineManager::BaselineFile;
	const File legacy{ .featureName = "WetnessEffects", .values = { { "SkinWetness", 0.95 }, { "EnableWetnessEffects", 0 } } };
	const File explicitHair{ .featureName = "WetnessEffects", .values = { { "HairWetness", 0 } } };
	std::vector<File> files{ explicitHair, legacy };
	BaselineCompatibility::ResolvePack(files, 1);
	REQUIRE(files.size() == 2);
	CHECK(files.back().values == json{ { "HairWetness", 0.95 }, { "EnableWetnessEffects", 0 } });
	BaselineCompatibility::ResolvePack(files, 1);
	CHECK(files.back().values.at("HairWetness") == 0.95);

	for (const bool first : { true, false }) {
		files = { first ? legacy : explicitHair, first ? explicitHair : legacy };
		BaselineCompatibility::ResolvePack(files);
		CHECK(files[first ? 0 : 1].values == json{ { "EnableWetnessEffects", 0 } });
		CHECK(files[first ? 1 : 0].values == explicitHair.values);
	}
	files = { legacy };
	files.front().values["HairWetness"] = 0;
	BaselineCompatibility::ResolvePack(files);
	CHECK(files.front().values == json{ { "HairWetness", 0 }, { "EnableWetnessEffects", 0 } });
	files = { legacy, legacy };
	files.back().values["SkinWetness"] = 0;
	BaselineCompatibility::ResolvePack(files);
	CHECK(files.back().values.at("HairWetness") == 0);
	files = { legacy };
	files.front().featureName = "Other";
	BaselineCompatibility::ResolvePack(files);
	CHECK(files.front().values == legacy.values);
}

TEST_CASE("Wetness aliases retain the authored scene key and respect explicit values by period", "[presets][baseline-compatibility]")
{
	using namespace PresetContent;
	const json day{ { "feature", "WetnessEffects" }, { "setting", "SkinWetness" }, { "value", 0.95 }, { "period", "Day" } };
	auto night = day;
	night["period"] = "Night";
	const json current{ { "feature", "WetnessEffects" }, { "setting", "HairWetness" }, { "value", 0 }, { "period", "Night" } };
	auto retained = json::array();
	const auto rows = ResolveSceneEntries(json::array({ day, night, current }), false, [](const auto&) { return true; }, [&](const auto& item) { retained.push_back(item); });
	REQUIRE(rows.size() == 2);
	CHECK(rows.front().item.at("setting") == "HairWetness");
	CHECK(rows.front().item.at("value") == 0.95);
	CHECK(rows.back().item == current);
	CHECK(retained == json::array({ night }));
	auto saved = json::array();
	AppendSceneEntry(saved, rows.front().item, rows.front().source);
	CHECK(saved == json::array({ day }));

	const auto path = "TimeOfDay/Day/A_WetnessEffects.json";
	const json legacy{ { "SkinWetness", 0.95 }, { "nested", { { "SkinWetness", 0.1 } } } };
	std::vector<File> files{ { path, {}, std::optional<json>{ legacy } } };
	const auto address = "scene/timeofday/day/WetnessEffects/HairWetness";
	auto effective = DescribePack(files);
	CHECK(effective.at(address).at("value") == 0.95);
	CHECK(effective.contains("scene/timeofday/day/WetnessEffects/nested/SkinWetness"));
	files.front().document->emplace("HairWetness", 0);
	CHECK(DescribePack(files).at(address).at("value") == 0);
	using namespace ScenePresetPauses;
	const State previous{ { "A", "WetnessEffects", {}, "SkinWetness", "Day" } };
	const State migrated{ { "A", "WetnessEffects", {}, "HairWetness", "Day" } };
	CHECK(ResolvePauses(previous) == migrated);
	CHECK(ResolvePauses(SerializedPauses(migrated, previous)) == migrated);
}

TEST_CASE("Lighting preset aliases fill only missing utility sliders within a pack", "[presets][baseline-compatibility]")
{
	using File = BaselineManager::BaselineFile;
	const File lighting{
		.packId = "Mixed",
		.featureName = "LinearLighting",
		.filePath = "Mixed_LinearLighting.json",
		.values = {
			{ "directionalLightMult", 1.5 },
			{ "pointLightMult", 0.5 },
			{ "emitColorMult", 0.8 },
			{ "glowmapMult", 8 },
			{ "effectLightingMult", 0.75 },
			{ "ambientMult", 0.25 },
			{ "fireEffectMult", 2.7 },
			{ "fireEffectCurve", 1.25 },
		},
	};
	const File utility{
		.packId = "Mixed",
		.featureName = "CSUtility",
		.values = { { "linearPointLightMult", 0.0 }, { "emitColorMult", 1.0 }, { "sceneBrightness", 1.25 } },
	};
	for (const bool utilityFirst : { true, false }) {
		std::vector<File> files{ { .packId = "Earlier", .featureName = "CSUtility", .values = { { "pointLightMult", 2.0 } } },
			utilityFirst ? utility : lighting, utilityFirst ? lighting : utility };
		BaselineCompatibility::ResolvePack(files, 1);
		REQUIRE(files.size() == 4);
		CHECK(files[utilityFirst ? 1 : 2].values == utility.values);
		CHECK(files[utilityFirst ? 2 : 1].values == nlohmann::json{ { "ambientMult", 0.25 }, { "fireEffectMult", 2.7 }, { "fireEffectCurve", 1.25 },
														{ "emitColorMult", 0.8 }, { "glowmapMult", 8 }, { "effectLightingMult", 0.75 } });
		CHECK(files.back().packId == lighting.packId);
		CHECK(files.back().filePath == lighting.filePath);
		CHECK(files.back().featureName == "CSUtility");
		CHECK(files.back().values == nlohmann::json{ { "directionalLightMult", 1.5 }, { "pointLightMult", 0.5 } });
	}
}

TEST_CASE("Linear Lighting fire settings stay separate from utility controls", "[presets][baseline-compatibility]")
{
	std::vector<BaselineManager::BaselineFile> files{
		{ .featureName = "LinearLighting", .values = { { "fireEffectMult", 2.7 }, { "fireEffectCurve", 1.25 } } },
		{ .featureName = "CSUtility", .values = { { "fireEffectMult", 0 } } },
	};
	BaselineCompatibility::ResolvePack(files);
	REQUIRE(files.size() == 2);
	CHECK(files.front().values == json{ { "fireEffectMult", 2.7 }, { "fireEffectCurve", 1.25 } });
	CHECK(files[1].values == json{ { "fireEffectMult", 0 } });
}

TEST_CASE("Explicit utility lighting wins for aliases and leaves both ambient sliders independent", "[presets][baseline-compatibility]")
{
	using File = BaselineManager::BaselineFile;
	const json utilities{ { "ambientLightMult", 0 }, { "directionalLightMult", 2.0 }, { "pointLightMult", 3 }, { "linearPointLightMult", 4.0 } };
	std::vector<File> files{
		{ .featureName = "LinearLighting", .values = { { "ambientMult", 0.3 }, { "pointLightMult", 1 }, { "directionalLightMult", 10 }, { "enableACEScg", 1 } } },
		{ .featureName = "CSUtility", .values = utilities },
	};
	BaselineCompatibility::ResolvePack(files);
	REQUIRE(files.size() == 2);
	CHECK(files.front().values == json{ { "ambientMult", 0.3 }, { "enableACEScg", 1 } });
	CHECK(files.back().values == utilities);
}

TEST_CASE("Saved scene assignments translate independently for each period", "[presets]")
{
	const json original{
		{ "feature", "LinearLighting" },
		{ "setting", "pointLightMult" },
		{ "path", json::array() },
		{ "period", "Night" },
		{ "value", 0.67 },
		{ "originalValue", 1 },
		{ "paused", true },
		{ "transitionSeconds", 3 },
		{ "extra", "retained" },
	};
	const json explicitEntry{ { "feature", "CSUtility" }, { "setting", "pointLightMult" }, { "value", 0 }, { "period", "Night" } };
	auto day = original;
	day["period"] = "Day";
	day["status"] = "deleted";
	for (const bool utilityFirst : { false, true }) {
		const auto entries = json::array({ utilityFirst ? explicitEntry : original, utilityFirst ? original : explicitEntry, day });
		auto preserved = json::array();
		const auto assignments = PresetContent::ResolveSceneEntries(entries, false, [](const json&) { return true; }, [&](const json& row) { preserved.push_back(row); });
		auto shadowed = original;
		shadowed["targetSetting"] = "pointLightMult";
		CHECK(preserved == json::array({ shadowed }));
		auto resolved = json::array();
		auto saved = json::array();
		for (const auto& [item, source] : assignments) {
			resolved.push_back(item);
			if (item.at("setting") != "linearPointLightMult" || item.at("period") != "Night")
				PresetContent::AppendSceneEntry(saved, item, source);
		}
		REQUIRE(resolved.size() == 4);
		CHECK(resolved[utilityFirst ? 0 : 1] == explicitEntry);
		auto expected = original;
		expected["feature"] = "CSUtility";
		expected["setting"] = "linearPointLightMult";
		CHECK(resolved[utilityFirst ? 1 : 0] == expected);
		CHECK(resolved[2].at("setting") == "pointLightMult");
		CHECK(resolved[3].at("setting") == "linearPointLightMult");
		CHECK(resolved[3].at("status") == "deleted");
		CHECK(saved == json::array({ explicitEntry, day }));
		saved.push_back(shadowed);
		const auto reloaded = PresetContent::ResolveSceneEntries(saved, false, [](const json&) { return true; }, [&](const json& row) { CHECK(row == shadowed); });
		REQUIRE(reloaded.size() == 3);
		CHECK(reloaded.front().item == explicitEntry);
		CHECK(reloaded.back().item.at("period") == "Day");
		CHECK(entries[2] == day);
	}
}

TEST_CASE("Saved flat scene assignments preserve Linear Lighting ambient and unrelated settings", "[presets]")
{
	const json ambient{ { "feature", "LinearLighting" }, { "setting", "ambientMult" }, { "value", 0.4 }, { "originalValue", 0.25 } };
	const json sun{ { "feature", "LinearLighting" }, { "setting", "directionalLightMult" }, { "value", 10 } };
	const json fire{ { "feature", "LinearLighting" }, { "setting", "fireEffectMult" }, { "value", 2.7 } };
	const json curve{ { "feature", "LinearLighting" }, { "setting", "fireEffectCurve" }, { "value", 1.0 } };
	auto nested = sun;
	nested["path"] = { "group" };
	auto invalid = sun;
	invalid["value"] = "invalid";
	const auto resolve = [](const json& rows) {
		auto resolved = json::array();
		for (const auto& entry : PresetContent::ResolveSceneEntries(rows, true, [](const json&) { return true; }, [](const json&) { FAIL("Unexpected shadow"); }))
			resolved.push_back(entry.item);
		return resolved;
	};
	auto entries = resolve(json::array({ ambient, sun, nested, invalid, fire, curve }));
	REQUIRE(entries.size() == 6);
	CHECK(entries[0] == ambient);
	CHECK(entries[1] == json{ { "feature", "CSUtility" }, { "setting", "directionalLightMult" }, { "value", 10 } });
	CHECK(entries[2] == nested);
	CHECK(entries[3] == invalid);
	CHECK(entries[4] == fire);
	CHECK(entries[5] == curve);
	CHECK(resolve(entries) == entries);
	entries.erase(entries.begin());
	CHECK(resolve(entries) == json::array({ entries[0], nested, invalid, fire, curve }));
}

TEST_CASE("Preset aliases keep scene transitions and yield to explicit utility settings", "[presets]")
{
	PresetContent::SceneFallbacks fallbacks;
	auto entries = PresetContent::Describe("Locations/Example/A_LinearLighting.json",
		{ { "pointLightMult", 0.67 }, { "_metadata", { { "entryTransitions", { { "pointLightMult", 3 } } } } },
			{ "nested", { { "pointLightMult", 1.0 } } } },
		nullptr, &fallbacks);
	entries.merge(PresetContent::Describe("Locations/Example/B.json", { { "_feature", "CSUtility" }, { "pointLightMult", 0.0 } }));
	entries.merge(fallbacks.values);
	REQUIRE(entries.size() == 3);
	CHECK(entries.at("scene/locations/example/CSUtility/pointLightMult").at("value") == 0.0);
	CHECK(entries.at("scene/locations/example/CSUtility/linearPointLightMult").at("value") == 0.67);
	CHECK(entries.at("scene/locations/example/CSUtility/linearPointLightMult").at("transition") == 3);
	CHECK(entries.contains("scene/locations/example/LinearLighting/nested/pointLightMult"));
}

TEST_CASE("Editing two destinations of an integer light source is independent", "[presets]")
{
	using namespace PresetContent;
	json document{ { "_feature", "LinearLighting" }, { "pointLightMult", 2 } };
	const std::string path = "/pointLightMult";
	const SettingEdit linear{ "A", "InteriorOnly/A.json", path, 2, 3.25, "linearPointLightMult" };
	const SettingEdit ordinary{ "A", "InteriorOnly/A.json", path, 2, 0.75, "pointLightMult" };
	for (const bool linearFirst : { false, true }) {
		auto edited = document;
		const auto& first = linearFirst ? linear : ordinary;
		const auto& second = linearFirst ? ordinary : linear;
		REQUIRE(ReplaceSceneTarget(edited, first) == SettingEditResult::Changed);
		CHECK(SceneValue(edited, path, second.targetKey, edited.at("pointLightMult")) == 2);
		REQUIRE(ReplaceSceneTarget(edited, second) == SettingEditResult::Changed);
		CHECK(ReplaceSceneTarget(edited, first) == SettingEditResult::Stale);
		CHECK(edited.at("pointLightMult") == 2);
		const auto entries = Describe(first.relative, edited);
		CHECK(entries.at("scene/interioronly/CSUtility/pointLightMult").at("value") == 0.75);
		CHECK(entries.at("scene/interioronly/CSUtility/linearPointLightMult").at("value") == 3.25);
		auto partial = edited;
		auto remove = first;
		CHECK(RemoveSceneTarget(partial, remove) == SettingEditResult::Stale);
		remove.expected = first.value;
		REQUIRE(RemoveSceneTarget(partial, remove) == SettingEditResult::Changed);
		const auto remaining = Describe(first.relative, partial);
		REQUIRE(remaining.size() == 1);
		CHECK(remaining.at("scene/interioronly/CSUtility/" + second.targetKey).at("value") == second.value);
		remove = second;
		remove.expected = second.value;
		REQUIRE(RemoveSceneTarget(partial, remove) == SettingEditResult::Changed);
		CHECK_FALSE(partial.contains("pointLightMult"));
		CHECK_FALSE(partial.at("_metadata").contains(kSceneOverridesKey));
		CHECK(RemoveSettings(edited, std::span(&path, 1)));
		CHECK_FALSE(edited.at("_metadata").contains(kSceneOverridesKey));
	}
}

TEST_CASE("Only validated explicit assignments shadow saved scene sources", "[presets]")
{
	const json source{ { "feature", "LinearLighting" }, { "setting", "directionalLightMult" }, { "value", 1.25 }, { "future", true } };
	const json target{ { "feature", "CSUtility" }, { "setting", "directionalLightMult" }, { "value", 0.0 } };
	for (const bool accepted : { false, true }) {
		auto retained = json::array();
		const auto rows = PresetContent::ResolveSceneEntries(json::array({ source, target }), true, [&](const json& item) { return item != target || accepted; }, [&](const json& item) { retained.push_back(item); });
		if (accepted) {
			REQUIRE(rows.size() == 1);
			CHECK(rows.front().item == target);
			CHECK(retained == json::array({ source }));
		} else {
			REQUIRE(rows.size() == 2);
			CHECK(rows[0].item.at("value") == 1.25);
			CHECK(rows[1].item == target);
			auto saved = json::array();
			PresetContent::AppendSceneEntry(saved, rows[0].item, rows[0].source);
			CHECK(saved == json::array({ source }));
			CHECK(retained.empty());
		}
	}
}

TEST_CASE("Lighting pause migration preserves independent resume and unrelated paths", "[presets]")
{
	using namespace ScenePresetPauses;
	const Key nested{ "A", "LinearLighting", { "nested" }, "ambientMult", "Day" };
	const Key ambient{ "A", "LinearLighting", {}, "ambientMult", "Day" };
	const Key point{ "A", "CSUtility", {}, "pointLightMult", "Night" };
	const Key linear{ "A", "CSUtility", {}, "linearPointLightMult", "Night" };
	const State previous{ { "A", "LinearLighting", {}, "ambientMult", "Day" },
		{ "A", "LinearLighting", {}, "pointLightMult", "Night" }, nested };
	auto migrated = PresetContent::ResolvePauses(previous);
	REQUIRE(migrated == State{ nested, ambient, point, linear });
	json document;
	Write(document, PresetContent::SerializedPauses(migrated, previous));
	CHECK(Read(document).contains({ "A", "LinearLighting", {}, "ambientMult", "Day" }));
	CHECK(PresetContent::ResolvePauses(Read(document)) == migrated);
	Set(migrated, point, false);
	Set(migrated, ambient, false);
	Write(document, PresetContent::SerializedPauses(migrated, Read(document)));
	CHECK(Read(document) == State{ nested, linear });
	CHECK(PresetContent::ResolvePauses(Read(document)) == State{ nested, linear });
}

TEST_CASE("Personal split assignments survive independent edits and removal", "[presets]")
{
	using namespace PresetContent;
	const json source{ { "feature", "LinearLighting" }, { "setting", "pointLightMult" }, { "value", 0.5 }, { "extra", true } };
	const auto resolve = [](const json& entries) {
		return ResolveSceneEntries(entries, true, [](const json&) { return true; }, [](const json&) { FAIL("Unexpected shadow"); });
	};
	auto entries = resolve(json::array({ source }));
	REQUIRE(entries.size() == 2);
	entries.back().item["paused"] = true;
	auto saved = json::array();
	for (const auto& [item, original] : entries)
		AppendSceneEntry(saved, item, original);
	const auto both = resolve(saved);
	REQUIRE(both.size() == 2);
	CHECK(both.front().item == entries.front().item);
	CHECK(both.back().item == entries.back().item);
	for (const auto& [item, original] : both) {
		auto single = json::array();
		AppendSceneEntry(single, item, original);
		const auto survivor = resolve(single);
		REQUIRE(survivor.size() == 1);
		CHECK(survivor.front().item == item);
	}
}

TEST_CASE("Pack conflicts track both ambient values and their transitions independently", "[presets]")
{
	using namespace PresetContent;
	const json source{ { "pointLightMult", 0.5 }, { "ambientMult", 0.4 },
		{ "_metadata", { { "entryTransitions", { { "ambientMult", 1 } } } } } };
	const json native{ { "pointLightMult", "bad" }, { "ambientLightMult", 0.8 },
		{ "_metadata", { { "entryTransitions", { { "ambientLightMult", 3 } } } } } };
	std::vector<File> files{ { "Locations/Example/A_LinearLighting.json", {}, std::optional<json>{ source } },
		{ "Locations/Example/B_CSUtility.json", {}, std::optional<json>{ native } } };
	auto effective = DescribePack(files);
	CHECK(effective.at("scene/locations/example/CSUtility/pointLightMult").at("value") == 0.5);
	const auto factor = "scene/locations/example/LinearLighting/ambientMult";
	CHECK(effective.at(factor) == json{ { "value", 0.4 }, { "transition", 1 }, { "deleted", false } });
	std::ranges::reverse(files);
	auto& legacy = *files.back().document;
	auto& utility = *files.front().document;
	legacy["_metadata"]["entryTransitions"]["ambientMult"] = 2;
	legacy["_metadata"]["entryDeletions"]["ambientMult"] = true;
	effective.at(factor) = json{ { "value", 0.4 }, { "transition", 2 }, { "deleted", true } };
	utility["pointLightMult"] = 0.5;
	CHECK(DescribePack(files) == effective);
	utility["pointLightMult"] = 4;
	utility["_metadata"]["entryDeletions"]["pointLightMult"] = "bad";
	CHECK(DescribePack(files) == effective);
	legacy["_metadata"]["entryDeletions"] = false;
	CHECK(Describe(files.back().relative, legacy).empty());
	CHECK_FALSE(DescribePack(files).contains("scene/locations/example/CSUtility/linearPointLightMult"));
	CHECK_FALSE(DescribePack(files).contains(factor));
}

TEST_CASE("Pack conflicts use valid effective assignments across edited siblings", "[presets]")
{
	using namespace PresetContent;
	const json controls{ { "_feature", "CSUtility" }, { "pointLightMult", 1.0 }, { "linearPointLightMult", 1.0 } };
	const File explicitFile{ "InteriorOnly/Z.json", {}, std::optional<json>{ controls } };
	const auto other = Describe(explicitFile.relative, controls);
	for (const bool first : { true, false }) {
		std::vector<File> files{ { "InteriorOnly/A_LinearLighting.json", {}, std::optional<json>{ json{ { "pointLightMult", 0.5 } } } }, explicitFile };
		if (first)
			std::ranges::reverse(files);
		auto& source = *files[first ? 1 : 0].document;
		auto& native = *files[first ? 0 : 1].document;
		CHECK_FALSE(Conflicts(DescribePack(files), other));
		source["pointLightMult"] = 0.6;
		CHECK_FALSE(Conflicts(DescribePack(files), other));
		native.erase("linearPointLightMult");
		CHECK(Conflicts(DescribePack(files), other));
		source["pointLightMult"] = "bad";
		CHECK_FALSE(Conflicts(DescribePack(files), other));
		CHECK_FALSE(DescribePack(files).contains("scene/interioronly/CSUtility/linearPointLightMult"));
	}
}

TEST_CASE("Missing preset settings are listed once per feature without rejecting supported values", "[presets][baseline-compatibility]")
{
	BaselineManager::MissingSettings missing;
	const json supported{ { "EnableContactShadows", false }, { "ShadowSettings", { { "MaxRedrawPerFrame", 4 } } } };
	json values{
		{ "EnableLocalShadows", true },
		{ "EnableContactShadows", true },
		{ "ShadowSettings", { { "MaxRedrawPerFrame", 8 }, { "Retired", 2 } } },
	};
	CHECK(BaselineCompatibility::PruneSettings("LightLimitFix", values, supported, missing).empty());
	CHECK(values == json{ { "EnableContactShadows", true }, { "ShadowSettings", { { "MaxRedrawPerFrame", 8 } } } });

	json another{ { "EnableLocalShadows", false }, { "LocalShadowSlots", 16 } };
	CHECK(BaselineCompatibility::PruneSettings("LightLimitFix", another, supported, missing).empty());
	CHECK(another.empty());
	json fog{ { "volumetricFogDistance", 60000.0 }, { "volumetricFogEnabled", 1 } };
	CHECK(BaselineCompatibility::PruneSettings("ExponentialHeightFog", fog, { { "volumetricFogEnabled", 0 } }, missing).empty());
	CHECK(fog == json{ { "volumetricFogEnabled", 1 } });
	CHECK(missing == BaselineManager::MissingSettings{
						 { "LightLimitFix", { "EnableLocalShadows", "LocalShadowSlots", "ShadowSettings.Retired" } },
						 { "ExponentialHeightFog", { "volumetricFogDistance" } } });
}

TEST_CASE("Preset warnings follow the current schema and keep invalid values separate", "[presets][baseline-compatibility]")
{
	BaselineManager::MissingSettings missing;
	const json supported{ { "LocalShadowSlots", 4 }, { "Group", { { "Enabled", false } } } };
	json values{ { "LocalShadowSlots", 16 } };
	CHECK(BaselineCompatibility::PruneSettings("LightLimitFix", values, supported, missing).empty());
	CHECK(values.at("LocalShadowSlots") == 16);
	CHECK(missing.empty());

	values["Group"] = { { "Enabled", "invalid" }, { "Removed", true } };
	const auto errors = BaselineCompatibility::PruneSettings("LightLimitFix", values, supported, missing);
	CHECK(errors == std::vector<std::string>{ "Group.Enabled (wrong type)" });
	CHECK(missing == BaselineManager::MissingSettings{ { "LightLimitFix", { "Group.Removed" } } });
	CHECK(values == json{ { "LocalShadowSlots", 16 } });
}

TEST_CASE("Scene presets take precedence over values saved for the same scene", "[presets][scene-settings]")
{
	using namespace SceneEntryPrecedence;
	const auto user = GetRank(false, false);
	const auto preset = GetRank(true, false);
	const auto suppression = GetRank(false, true);

	CHECK(user < preset);
	CHECK(preset < suppression);
	CHECK(GetRank(true, true) == preset);
	CHECK(kApplyOrder == std::array{ user, preset, suppression });
}

TEST_CASE("Saving toolbar preset pauses preserves other saved sources and excludes standalone previews", "[presets][scene-settings]")
{
	using namespace ScenePresetPauses;
	using json = nlohmann::json;
	const Key existing{ "Presets/A/Weather/Example.json", "Example", { "Group" }, "Value", "Day" };
	const Key unrelated{ "Presets/B/Weather/Example.json", "Example", { "Group" }, "Value", "Day" };
	const Key nextPeriod{ "Presets/A/Weather/Example.json", "Example", { "Group" }, "Value", "Night" };
	const Key previewOnly{ "Presets/C/InteriorOnly/Example.json", "Example", {}, "Value", "Normal" };
	const State saved{ existing, unrelated };
	auto live = saved;
	Set(live, previewOnly, true);

	Changes toolbar;
	Preview(toolbar, live, existing, false);
	Preview(toolbar, live, nextPeriod, true);
	Preview(toolbar, live, previewOnly, true);
	REQUIRE(toolbar.size() == 2);
	auto committed = saved;
	Apply(committed, toolbar);

	json document{ { "interiorOnly", json::array() } };
	Write(document, committed);
	const State expected{ unrelated, nextPeriod };
	CHECK(Read(json::parse(document.dump())) == expected);
	CHECK(document.at("interiorOnly") == json::array());
	CHECK(live.contains(existing));
	CHECK(live.contains(previewOnly));
	Preview(toolbar, live, existing, true);
	CHECK_FALSE(toolbar.contains(existing));
	Write(document, {});
	CHECK_FALSE(document.contains(kDocumentKey));
	CHECK(Read(document).empty());
}

TEST_CASE("Legacy boot snapshots do not block preset boot values", "[presets]")
{
	const nlohmann::json defaults{
		{ "OptInFeature", true }, { "OtherFeature", false }, { "ThirdFeature", false }
	};
	const nlohmann::json saved{
		{ "OptInFeature", true }, { "OtherFeature", true }, { "ThirdFeature", "false" }, { "UnknownFeature", true }
	};
	const nlohmann::json preset{ { "OptInFeature", false } };
	const nlohmann::json marked{ { PresetState::kBootPreferencesVersionKey, PresetState::kBootPreferencesVersion } };

	const auto migrated = PresetState::NormalizeBootPreferences(saved, defaults, nlohmann::json::object());
	REQUIRE(migrated == nlohmann::json{ { "OtherFeature", true } });

	auto boot = defaults;
	boot.update(preset);
	boot.update(migrated);
	CHECK(boot.at("OptInFeature") == false);
	CHECK(boot.at("OtherFeature") == true);

	boot.update(PresetState::NormalizeBootPreferences(saved, defaults, marked));
	CHECK(boot.at("OptInFeature") == true);
	CHECK(boot.at("ThirdFeature") == false);
	CHECK_FALSE(boot.contains("UnknownFeature"));
}

TEST_CASE("Legacy feature overwrites translate into upstream Baseline payloads", "[presets][legacy-presets]")
{
	const std::array<LegacyPreset::FeatureNames, 2> features{
		std::pair{ "First", "First Feature" }, std::pair{ "Second", "Second Feature" }
	};
	const nlohmann::json values{
		{ "First Feature", { { "Amount", 0.5 }, { "Layers", { 1, 2, 3 } } } },
		{ "Second Feature", { { "Enabled", false } } },
		{ "Advanced", { { "CompilerThreads", 99 } } },
		{ "Unknown", { { "Amount", 5 } } }
	};
	const auto translated = LegacyPreset::Translate(values, "", features);
	REQUIRE(translated.size() == 2);
	REQUIRE(translated.at("First") == values.at("First Feature"));
	REQUIRE(translated.at("Second") == values.at("Second Feature"));
	REQUIRE(LegacyPreset::Translate(values.at("First Feature"), "First", features).at("First") == values.at("First Feature"));
	REQUIRE(LegacyPreset::Translate(values, "Unknown", features).empty());
	REQUIRE(LegacyPreset::Translate(nlohmann::json::array(), "First", features).empty());
}

TEST_CASE("Retired legacy keys do not reject neighboring supported settings", "[presets][legacy-presets]")
{
	const nlohmann::json schema{ { "Enabled", true }, { "Group", { { "Amount", 1.0 } } }, { "Layers", { 1, 2 } } };
	const nlohmann::json legacy{
		{ "Enabled", false }, { "RetiredToggle", true },
		{ "Group", { { "Amount", 0.7 }, { "OldAmount", 2.0 } } }, { "Layers", { 3, 4, 5 } }
	};
	const auto normalized = LegacyPreset::NormalizePayload(legacy, schema);
	REQUIRE(normalized.values == nlohmann::json{
									 { "Enabled", false }, { "Group", { { "Amount", 0.7 } } }, { "Layers", { 3, 4, 5 } } });
	REQUIRE(normalized.retiredKeys == std::vector<std::string>{ "Group.OldAmount", "RetiredToggle" });
	REQUIRE(legacy.contains("RetiredToggle"));
	const auto malformed = LegacyPreset::NormalizePayload({ { "Enabled", "invalid" }, { "RetiredToggle", true } }, schema);
	std::vector<std::string> invalid;
	Util::Settings::CollectUnknownSettingKeys(malformed.values, schema, "", invalid);
	REQUIRE(invalid == std::vector<std::string>{ "Enabled (wrong type)" });
	REQUIRE(malformed.retiredKeys == std::vector<std::string>{ "RetiredToggle" });
}

TEST_CASE("Legacy boot settings use the upstream manifest contract", "[presets][legacy-presets]")
{
	const std::array<LegacyPreset::FeatureNames, 2> features{
		std::pair{ "First", "First Feature" }, std::pair{ "Second", "Second Feature" }
	};
	const auto flags = LegacyPreset::TranslateBoot({ { "Disable at Boot", { { "First", true }, { "Second", 1 }, { "Unknown", false } } } }, features);
	REQUIRE(flags.size() == 1);
	REQUIRE(flags.at("First"));
	REQUIRE(LegacyPreset::TranslateBoot({ { "Disable at Boot", nullptr } }, features).empty());
	REQUIRE(LegacyPreset::TranslateBoot(nlohmann::json::object(), features).empty());
}

TEST_CASE("Imported legacy globals retain their lower priority", "[presets][legacy-presets]")
{
	const auto global = LegacyPreset::BuildPackId("Z Pack", true);
	const auto feature = LegacyPreset::BuildPackId("A Pack", false);
	REQUIRE(global < feature);
	REQUIRE(PresetState::IsPackId(global));
	REQUIRE(PresetState::IsPackId(feature));
	REQUIRE(LegacyPreset::BuildPackId("Same Pack", true) != LegacyPreset::BuildPackId("Same Pack", false));
}

TEST_CASE("Fresh Base Settings preserve legacy overwrite order within the legacy slots", "[presets][legacy-presets]")
{
	const auto global = LegacyPreset::BuildPackId("DOSP", true);
	const auto first = LegacyPreset::BuildPackId("!DOSP", false);
	const auto second = LegacyPreset::BuildPackId("DOSP", false);
	const std::array legacy{ global, first, second };
	std::vector<std::string> installed{ global, "Dynamic Window Shadows", second, "Alpha", first };
	PresetState::ApplySubsetOrder(installed, legacy);
	const auto fresh = PresetState::DiscoverBaselines(nlohmann::json::object(), installed);
	REQUIRE(fresh.at("baselinePackIds") == nlohmann::json({ global, "Dynamic Window Shadows", first, "Alpha", second }));
}

TEST_CASE("Base Settings default to all enabled and retain explicit disabled choices", "[presets][legacy-presets]")
{
	const std::array<std::string, 3> order{ "Z Pack", "Alpha", "!Priority" };
	auto state = PresetState::DiscoverBaselines(nlohmann::json::object(), order);
	REQUIRE(state.at("baselinePackIds") == order);
	PresetState::SetDisabled(state, "disabledBaselinePackIds", "Alpha", true);
	REQUIRE(PresetState::DiscoverBaselines(state, order).at("baselinePackIds") == nlohmann::json({ "Z Pack", "!Priority" }));
	PresetState::SetDisabled(state, "disabledBaselinePackIds", "Alpha", false);
	REQUIRE(PresetState::DiscoverBaselines(state, order).at("baselinePackIds") == order);
	state["baseSettingsOrderCustomized"] = true;
	state["baselinePackIds"] = { "!Priority", "Z Pack", "Alpha" };
	REQUIRE(PresetState::DiscoverBaselines(state, order).at("baselinePackIds") == state.at("baselinePackIds"));
	PresetState::SetDisabled(state, "disabledBaselinePackIds", "Alpha", true);
	REQUIRE(PresetState::DiscoverBaselines(state, order).at("baselinePackIds") == nlohmann::json({ "!Priority", "Z Pack" }));
	const auto migrated = PresetState::DiscoverBaselines({ { "knownBaselinePackIds", { "Alpha", "Z Pack" } },
															 { "baselinePackIds", { "Z Pack" } } },
		order);
	REQUIRE(migrated.at("baselinePackIds") == order);
	REQUIRE_FALSE(migrated.contains("knownBaselinePackIds"));
	const auto manual = PresetState::DiscoverBaselines({ { "baselinePackIds", { "Z Pack" } } }, order, false);
	REQUIRE(manual.at("baselinePackIds") == nlohmann::json({ "Z Pack" }));
	REQUIRE(PresetState::DiscoverBaselines(manual, order, true).at("baselinePackIds") == order);
	REQUIRE(PresetState::DiscoverBaselines(nlohmann::json::object(), order, false).at("baselinePackIds").empty());
}

TEST_CASE("First preset discovery preserves shared Post Processing settings beneath the active pack", "[presets][base-customization]")
{
	const json::json_pointer bloom("/Post Processing/COD Bloom");
	const auto threshold = bloom / "settings" / "Threshold";
	json original;
	original[bloom / "enabled"] = false;
	original[threshold] = 0.25;
	original["Post Processing"]["LUT"]["enabled"] = true;
	json active;
	active[bloom / "enabled"] = true;
	active[threshold] = 0.75;
	json sources = json::object();
	BaseSettingsCustomization::AddSource(sources, "DONG CS 26.02.18", active);
	const auto disabled = BaseSettingsCustomization::Reconcile(json::object(), sources, json::object(), true);
	CHECK(BaseSettingsCustomization::UserLayer(original, disabled.state) == original);
	const auto first = BaseSettingsCustomization::Reconcile(json::object(), sources, active, true);
	auto shared = original;
	Util::Settings::RestoreSettings(shared, json::object(), first.removed);
	CHECK(shared == original);

	const auto restarted = BaseSettingsCustomization::Reconcile(json::parse(first.state.dump()), sources, active);
	CHECK(restarted.removed.empty());
	const auto personal = BaseSettingsCustomization::UserLayer(shared, restarted.state);
	CHECK_FALSE(personal.contains(bloom));
	auto effective = shared;
	Util::Settings::MergeSettings(effective, active);
	CHECK(effective.at(bloom) == active.at(bloom));
	const auto applied = effective;
	effective[threshold] = 0.5;
	const auto edited = BaseSettingsCustomization::SaveEdits(restarted.state, effective, applied, active);
	CHECK(BaseSettingsCustomization::UserLayer(shared, edited).at(threshold) == 0.5);
}

TEST_CASE("Upstream preset-state saves do not discard OS preferences", "[presets]")
{
	const nlohmann::json privateState{ { "disabledBaselinePackIds", { "Off" } }, { "baseSettingsCustomizations", { "Feature" } },
		{ "importedLegacyPresetIds", { "DONG CS 26.02.18" } },
		{ "removedLegacyPackIds", { "Legacy - Old" } }, { "automaticPresets", false } };
	auto restored = PresetState::RestorePrivateState({ { "activePackId", "CS Selection" } }, privateState);
	REQUIRE(restored.at("activePackId") == "CS Selection");
	REQUIRE(restored.at("disabledBaselinePackIds") == nlohmann::json({ "Off" }));
	REQUIRE(restored.at("baseSettingsCustomizations") == nlohmann::json({ "Feature" }));
	REQUIRE(restored.at("removedLegacyPackIds") == nlohmann::json({ "Legacy - Old" }));
	REQUIRE(restored.at("automaticPresets") == false);
	REQUIRE(PresetState::RestorePrivateState({ { "automaticPresets", true } }, privateState).at("automaticPresets") == true);
	PresetActivation::RetainInstalledChoices(restored, [](const auto&) { return true; });
	REQUIRE(PresetState::ReadIds(restored, PresetState::kImportedLegacyPresetIds) == std::vector<std::string>{ "DONG CS 26.02.18" });
}

TEST_CASE("Legacy settings saves retain the last shared Base Settings selection", "[presets]")
{
	const nlohmann::json enabled = { "Second", "First" };
	const nlohmann::json preferences{ { "lastSharedBaselinePackIds", enabled }, { "disabledBaselinePackIds", { "Off" } } };
	const auto restored = PresetState::RestorePrivateState(nlohmann::json::object(), preferences);
	REQUIRE(restored.at("baselinePackIds") == enabled);
	REQUIRE(restored.at("disabledBaselinePackIds") == preferences.at("disabledBaselinePackIds"));
	const nlohmann::json cleared{ { "baselinePackIds", nlohmann::json::array() } };
	REQUIRE(PresetState::RestorePrivateState(cleared, preferences).at("baselinePackIds").empty());
}

TEST_CASE("Community Shaders saves distinguish hidden presets from removed Base Settings", "[presets]")
{
	const std::vector<std::string> previous{ "Windows", "Lighting" };
	const std::vector<std::string> current{ "Lighting" };
	const nlohmann::json preferences{ { "lastSharedBaselinePackIds", previous }, { "disabledBaselinePackIds", { "Off" } } };
	nlohmann::json shared{ { "baselinePackIds", current }, { "enabledScenePackIds", current }, { "defaultPacksSeen", { "Lighting" } } };

	SECTION("A missing pack can rejoin its scene in the saved priority slot")
	{
		auto state = PresetState::RestorePrivateState(shared, preferences);
		PresetState::ReconcileSharedBaselines(state, previous, current);
		const auto disabled = PresetState::ReadIds(state, "disabledBaselinePackIds");
		CHECK(disabled == std::vector<std::string>{ "Off" });
		auto bases = current;
		PresetActivation::EnableSceneBaselines(bases, previous, disabled, [](const auto&) { return true; });
		CHECK(PresetState::OrderEnabledPacks(previous, bases) == previous);
		CHECK(PresetState::DiscoverBaselines(state, previous, false).at("baselinePackIds") == current);
	}

	SECTION("Remove Baseline keeps the scene but disables its Base Settings even on older CS saves")
	{
		shared["enabledScenePackIds"] = previous;
		auto state = PresetState::RestorePrivateState(shared, preferences);
		PresetState::ReconcileSharedBaselines(state, previous, current);
		auto bases = current;
		const auto disabled = PresetState::ReadIds(state, "disabledBaselinePackIds");
		PresetActivation::EnableSceneBaselines(bases, previous, disabled, [](const auto&) { return true; });
		CHECK(bases == current);
	}

	SECTION("A recorded removal survives even without the scene and a later apply clears it")
	{
		shared["defaultPacksSeen"].push_back("Windows");
		auto state = PresetState::RestorePrivateState(shared, preferences);
		PresetState::ReconcileSharedBaselines(state, previous, current);
		CHECK(PresetState::ReadIds(state, "disabledBaselinePackIds") == std::vector<std::string>{ "Off", "Windows" });
		state["lastSharedBaselinePackIds"] = current;
		PresetState::ReconcileSharedBaselines(state, current, previous);
		CHECK(PresetState::ReadIds(state, "disabledBaselinePackIds") == std::vector<std::string>{ "Off" });
	}
}

TEST_CASE("Disabled Base Settings retain priority across startup and reactivation", "[presets]")
{
	const std::vector<std::string> installed{ "Z Pack", "Alpha", "!Priority" };
	const std::vector<std::string> enabled{ "Z Pack", "!Priority" };
	const auto order = PresetState::RetainLoadOrder(installed, enabled, installed);
	REQUIRE(order == installed);
	REQUIRE(PresetState::OrderEnabledPacks(order, enabled) == enabled);
	auto reenabled = enabled;
	reenabled.push_back("Alpha");
	REQUIRE(PresetState::OrderEnabledPacks(order, reenabled) == installed);
	const std::vector<std::string> custom{ "!Priority", "Alpha", "Z Pack" };
	const std::vector<std::string> customEnabled{ "!Priority", "Z Pack" };
	REQUIRE(PresetState::RetainLoadOrder(custom, customEnabled, installed) == custom);
	const auto restored = PresetState::RestorePrivateState({ { "baselinePackIds", customEnabled } }, { { "baselinePackOrder", custom } });
	REQUIRE(PresetState::ReadIds(restored, "baselinePackOrder") == custom);
	REQUIRE(PresetState::RetainLoadOrder(custom, enabled, installed) == installed);
	const std::vector<std::string> removed{ "Z Pack", "!Priority" };
	REQUIRE(PresetState::RetainLoadOrder(custom, customEnabled, removed) == customEnabled);
	auto missing = enabled;
	missing.push_back("Missing");
	REQUIRE(PresetState::OrderEnabledPacks(order, missing) == missing);
}

TEST_CASE("A new Base Settings preset wins on upgrade with independent CS default choices", "[presets]")
{
	const std::string shipped = "Default Post Processing";
	const std::string addon = "ZZ New Base Settings";
	const std::array installed{ addon, shipped };
	PresetActivation::Candidate candidate{ shipped, {} };
	PresetActivation::MarkDefaultAlternative(candidate.settings, shipped);

	for (const bool sceneOn : { false, true }) {
		for (const bool baseOn : { false, true }) {
			CAPTURE(sceneOn, baseOn);
			const std::vector<std::string> empty;
			const std::vector<std::string> withDefault{ shipped };
			const auto& savedScenes = sceneOn ? withDefault : empty;
			const auto& savedBases = baseOn ? withDefault : empty;
			const nlohmann::json csState{ { "activePackId", sceneOn ? shipped : "" }, { "baselinePackIds", savedBases } };
			const auto priority = PresetState::RetainLoadOrder(savedBases, savedBases, installed);
			auto eligible = savedBases;
			eligible.push_back(addon);
			const auto discovered = PresetState::DiscoverBaselines(csState, eligible);
			auto bases = PresetState::ReadIds(discovered, "baselinePackIds");
			const auto scenes = PresetActivation::Select(std::vector{ candidate }, savedScenes, {}, true, withDefault);
			PresetActivation::EnableSceneBaselines(bases, scenes, {}, [](const auto&) { return true; });

			CHECK(scenes == savedScenes);
			CHECK(PresetState::OrderEnabledPacks(priority, bases) == eligible);
		}
	}
}

TEST_CASE("Auto Apply prioritizes pipeline Base Settings only within a new group", "[presets]")
{
	const std::vector<std::string> installed{ "Z Preset", "A Lighting" };
	const auto discover = [&](const std::vector<std::string>& previous, bool automatic) {
		nlohmann::json state{ { "baselinePackOrder", previous }, { PresetState::kBaselineOrderVersionKey, PresetState::kBaselineOrderVersion } };
		auto order = PresetState::RetainLoadOrder(previous, previous, installed);
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, installed, automatic, [](const auto& id) { return id == "Z Preset"; });
		return PresetState::OrderEnabledPacks(order, installed);
	};
	const std::vector<std::string> together{ "A Lighting", "Z Preset" };
	CHECK(discover({}, true) == together);
	CHECK(discover({}, false) == installed);
	CHECK(discover({ "Z Preset" }, true) == installed);
	CHECK(discover({ "A Lighting" }, true) == together);
	CHECK(discover(installed, true) == installed);
	CHECK(discover(together, true) == together);
}

TEST_CASE("Upgrading repairs a saved automatic Base Settings order once", "[presets]")
{
	const std::vector<std::string> previous{ "Z Preset", "Disabled", "Default Post Processing", "A Lighting" };
	const std::vector<std::string> enabled{ "Z Preset", "A Lighting" };
	const auto hasPipeline = [](const auto& id) { return id == "Z Preset" || id == "Y E11"; };
	nlohmann::json state{ { "baselinePackOrder", previous }, { "disabledBaselinePackIds", { "Disabled" } } };
	auto order = PresetState::RetainLoadOrder(previous, enabled, previous);

	SECTION("The upgrade keeps disabled slots and a later single install still wins after a shared settings save")
	{
		order.push_back("Later");
		auto active = enabled;
		active.push_back("Later");
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, active, true, hasPipeline);
		CHECK(order == std::vector<std::string>{ "A Lighting", "Disabled", "Default Post Processing", "Z Preset", "Later" });
		const auto applied = PresetState::OrderEnabledPacks(order, active);
		CHECK(applied == std::vector<std::string>{ "A Lighting", "Z Preset", "Later" });
		state["baselinePackOrder"] = order;
		auto restored = PresetState::RestorePrivateState({ { "baselinePackIds", applied } }, state);
		auto next = PresetState::ReadIds(restored, "baselinePackOrder");
		PresetActivation::PrioritizePipelineBaselines(restored, next, order, applied, true, hasPipeline);
		CHECK(next == order);
	}

	SECTION("A manual order survives while new installs are prioritized together")
	{
		state["baseSettingsOrderCustomized"] = true;
		order.insert(order.end(), { "Y E11", "B Lighting" });
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, enabled, true, hasPipeline);
		CHECK(order == std::vector<std::string>{ "Z Preset", "Disabled", "Default Post Processing", "A Lighting", "B Lighting", "Y E11" });
	}

	SECTION("An enabled Effects 11 preset also wins an old automatic order")
	{
		const std::vector<std::string> effects{ "Y E11", "A Lighting" };
		state["baselinePackOrder"] = effects;
		order = effects;
		PresetActivation::PrioritizePipelineBaselines(state, order, effects, effects, true, hasPipeline);
		CHECK(order == std::vector<std::string>{ "A Lighting", "Y E11" });
	}

	SECTION("Turning Auto Apply back on does not reorder choices made while it was off")
	{
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, enabled, false, hasPipeline);
		CHECK(order == previous);
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, enabled, true, hasPipeline);
		CHECK(order == previous);
	}

	SECTION("A shared selection without an OS priority list keeps its order")
	{
		state.erase("baselinePackOrder");
		PresetActivation::PrioritizePipelineBaselines(state, order, previous, enabled, true, hasPipeline);
		CHECK(order == previous);
	}
}

TEST_CASE("Automatic scene presets stack in load order", "[presets]")
{
	using namespace PresetActivation;
	const std::vector<Candidate> candidates{
		{ "First", { { "weather/day/Feature/Value", 1 } } },
		{ "Second", { { "weather/day/Feature/Value", 2 }, { "location/Feature/Other", 3 } } },
		{ "Third", { { "weather/night/Feature/Value", 4 } } }
	};
	const std::vector<std::string> order{ "First", "Second", "Third" };
	const std::vector<std::string> second{ "Second" };
	REQUIRE(Select(candidates, {}, {}, true, order) == std::vector<std::string>{ "Third", "Second", "First" });
	REQUIRE(Select(candidates, {}, second, true, order) == std::vector<std::string>{ "Third", "First" });
	REQUIRE(Select(candidates, second, {}, false, order) == second);
	REQUIRE(Select(candidates, {}, {}, false, order).empty());
	REQUIRE_FALSE(Conflicts({ { "same", 1 } }, { { "same", 1.0 } }));
	REQUIRE_FALSE(ExcludesEachOther(candidates[0].settings, candidates[1].settings));
	REQUIRE(ExcludesEachOther({ { "exclusive/e11", true } }, { { "exclusive/e11", true } }));
}

TEST_CASE("Auto Apply leaves incompatible presets to the user", "[presets]")
{
	using namespace PresetActivation;
	const std::vector<Candidate> candidates{ { "Newer", { { "weather/day", 1 } }, false }, { "Usable", { { "weather/day", 2 } } } };
	const std::vector<std::string> order{ "Usable", "Newer" };
	const std::vector<std::string> chosen{ "Newer" };
	CHECK(Select(candidates, {}, {}, true, order) == std::vector<std::string>{ "Usable" });
	CHECK(Select(candidates, chosen, {}, true, order) == std::vector<std::string>{ "Newer", "Usable" });
	CHECK(Select(candidates, chosen, {}, false, order) == chosen);
}

TEST_CASE("Upgrading to one load order keeps packs off that an enabled pack had blocked", "[presets]")
{
	using namespace PresetActivation;
	const std::map<std::string, Footprint> installed{ { "New", { { "weather/day", 1 } } }, { "Old", { { "weather/day", 2 } } }, { "Free", { { "weather/night", 3 } } } };
	const std::vector<std::string> enabled{ "New" };
	nlohmann::json state{ { PresetState::kScenePackOrderKey, { "New", "Old", "Free" } }, { PresetState::kPreferredScenePacksKey, { "New" } } };
	RetainBlockedChoices(state, installed, enabled);
	CHECK(PresetState::ReadIds(state, "disabledScenePackIds") == std::vector<std::string>{ "Old" });
	CHECK_FALSE(state.contains(PresetState::kScenePackOrderKey));
	CHECK_FALSE(state.contains(PresetState::kPreferredScenePacksKey));

	PresetState::SetDisabled(state, "disabledScenePackIds", "Old", false);
	state[PresetState::kLoadOrderKey] = enabled;
	RetainBlockedChoices(state, installed, enabled);
	CHECK(PresetState::ReadIds(state, "disabledScenePackIds").empty());

	for (nlohmann::json unranked : { nlohmann::json::object(), nlohmann::json{ { PresetState::kPreferredScenePacksKey, { "New" } } } }) {
		RetainBlockedChoices(unranked, installed, enabled);
		CHECK(PresetState::ReadIds(unranked, "disabledScenePackIds") == std::vector<std::string>{ "Old" });
	}
}

TEST_CASE("Saved priorities from older builds become one load order", "[presets]")
{
	using PresetState::ReadLoadOrder;
	using Ids = std::vector<std::string>;
	const nlohmann::json bases{ { "baselinePackOrder", { "Low Base", "Off Base", "High Base" } }, { "baselinePackIds", { "Low Base", "High Base" } } };

	SECTION("Base Settings keep their order, disabled ones included")
	{
		CHECK(ReadLoadOrder(bases) == Ids{ "Low Base", "Off Base", "High Base" });
	}
	SECTION("Scene packs were listed highest first")
	{
		CHECK(ReadLoadOrder({ { "enabledScenePackIds", { "High", "Low" } } }) == Ids{ "Low", "High" });
		auto state = bases;
		state[PresetState::kScenePackOrderKey] = { "High Scene", "Off Base", "Low Scene" };
		CHECK(ReadLoadOrder(state) == Ids{ "Low Base", "Low Scene", "Off Base", "High Base", "High Scene" });
	}
	SECTION("A shared load order reorders enabled packs around the disabled slots")
	{
		auto state = bases;
		state[PresetState::kLoadOrderKey] = { "High Base", "Low Base" };
		CHECK(ReadLoadOrder(state) == Ids{ "High Base", "Off Base", "Low Base" });
		state[PresetState::kLoadOrderKey].push_back("Added");
		CHECK(ReadLoadOrder(state).back() == "Added");
	}
}

TEST_CASE("Moving a pack skips the packs it may not pass", "[presets]")
{
	const std::vector<std::string> order{ "Base A", "Scene", "Base B", "Effects 11" };
	const auto isBase = [](const auto& id) { return id.starts_with("Base"); };
	const auto hasLayers = [](const auto& id) { return id != "Effects 11"; };
	CHECK(PresetActivation::FindMoveTarget(order, "Base A", true, isBase) == 2);
	CHECK(PresetActivation::FindMoveTarget(order, "Base A", true, hasLayers) == 1);
	CHECK(PresetActivation::FindMoveTarget(order, "Base B", false, isBase) == 0);
	CHECK(PresetActivation::FindMoveTarget(order, "Base B", false, hasLayers) == 1);
	CHECK_FALSE(PresetActivation::FindMoveTarget(order, "Base B", true, hasLayers));
	CHECK_FALSE(PresetActivation::FindMoveTarget(order, "Base A", false, hasLayers));
	CHECK_FALSE(PresetActivation::FindMoveTarget(order, "Missing", true, hasLayers));
}

TEST_CASE("The saved load order lists each pack with an enabled layer once", "[presets]")
{
	const std::vector<std::string> order{ "A", "B", "C", "D" };
	const std::vector<std::string> bases{ "A", "D" };
	const std::vector<std::string> scenes{ "B", "D" };
	CHECK(PresetActivation::EnabledOrder(order, bases, scenes) == std::vector<std::string>{ "A", "B", "D" });
}

TEST_CASE("Only one of two pipelines is enabled and the higher pack wins", "[presets]")
{
	using namespace PresetActivation;
	Candidate effects{ "E11", { { "scene/value", 1 } } };
	Candidate post{ "Post", { { "scene/value", 2 } } };
	const Candidate lighting{ "Lighting", { { "scene/value", 3 } } };
	MarkPipeline(effects.settings, true, false);
	MarkPipeline(post.settings, false, true);
	const std::vector candidates{ effects, post, lighting };
	const std::vector<std::string> effectsTop{ "Post", "Lighting", "E11" };
	const std::vector<std::string> postTop{ "E11", "Lighting", "Post" };
	CHECK(Select(candidates, {}, {}, true, effectsTop) == std::vector<std::string>{ "E11", "Lighting" });
	CHECK(Select(candidates, {}, {}, true, postTop) == std::vector<std::string>{ "Post", "Lighting" });
	CHECK(Select(candidates, {}, std::vector{ effects.id }, true, effectsTop) == std::vector<std::string>{ "Lighting", "Post" });
}

TEST_CASE("Only a newly installed pack replaces an enabled one it cannot run beside", "[presets]")
{
	using namespace PresetActivation;
	using Ids = std::vector<std::string>;
	Candidate effects{ "E11", {} };
	Candidate post{ "Post", {} };
	MarkPipeline(effects.settings, true, false);
	MarkPipeline(post.settings, false, true);
	const std::vector candidates{ effects, post };
	const Ids postTop{ "E11", "Post" };
	const Ids enabled{ "E11" };
	CHECK(Select(candidates, enabled, {}, true, postTop, {}, postTop) == Ids{ "E11" });
	CHECK(Select(candidates, enabled, {}, true, postTop, {}, enabled) == Ids{ "Post" });
	CHECK(Select(std::vector{ post }, {}, {}, true, postTop, {}, postTop) == Ids{ "Post" });
}

TEST_CASE("A pack that is itself replaced no longer keeps others off", "[presets]")
{
	using namespace PresetActivation;
	using Ids = std::vector<std::string>;
	const std::vector<Candidate> candidates{
		{ "Added", { { "exclusive/foo", 1 } } },
		{ "Replaced", { { "exclusive/foo", 2 }, { "exclusive/bar", 2 } } },
		{ "Waiting", { { "exclusive/bar", 3 } } }
	};
	const Ids known{ "Waiting", "Replaced" };
	const Ids order{ "Waiting", "Replaced", "Added" };
	const Ids enabled{ "Replaced" };
	CHECK(Select(candidates, enabled, {}, true, order, {}, known) == Ids{ "Added", "Waiting" });
	CHECK(Select(std::vector{ candidates[1], candidates[2] }, enabled, {}, true, known, {}, known) == enabled);
}

TEST_CASE("Scene packs enabled in Community Shaders stay enabled", "[presets]")
{
	using Ids = std::vector<std::string>;
	const nlohmann::json saved{ { "activePackId", "B" }, { "lastSharedActivePackId", "B" }, { "enabledScenePackIds", { "B" } }, { "disabledScenePackIds", { "A", "C" } } };
	const auto import = [&](const nlohmann::json& shared) {
		auto state = PresetState::RestorePrivateState(shared, saved);
		const auto enabled = PresetState::ReconcileSharedScenes(state);
		return std::pair{ enabled, PresetState::ReadIds(state, "disabledScenePackIds") };
	};
	CHECK(import({ { "activePackId", "B" }, { "enabledScenePackIds", { "A", "B" } }, { "loadOrder", { "B", "A" } } }) == std::pair{ Ids{ "A", "B" }, Ids{ "C" } });
	CHECK(import({ { "activePackId", "A" }, { "enabledScenePackIds", { "A", "B" } }, { "loadOrder", { "B", "A" } } }) == std::pair{ Ids{ "A", "B" }, Ids{ "C" } });
	CHECK(import({ { "activePackId", "A" } }) == std::pair{ Ids{ "A" }, Ids{ "C" } });
	CHECK(import({ { "activePackId", "" } }).first.empty());
}

TEST_CASE("Only files of one pack merge a control's old and new names", "[presets]")
{
	using PresetContent::IsSamePack;
	CHECK(IsSamePack("A", "Weather/A_CSUtility.json", "A", "Weather/Extra_LinearLighting.json"));
	CHECK_FALSE(IsSamePack("A", "Weather/Pack_CSUtility.json", "B", "Weather/Pack_LinearLighting.json"));
	CHECK(IsSamePack("", "Weather/Old_Pack_CSUtility.json", "", "Weather/Old_Pack_LinearLighting.json"));
	CHECK_FALSE(IsSamePack("", "Weather/Old_CSUtility.json", "", "Weather/Other_LinearLighting.json"));
	CHECK_FALSE(IsSamePack("", "Weather/Old_CSUtility.json", "A", "Weather/Old_LinearLighting.json"));
}

TEST_CASE("A scene file reports the controls it sets under an old name", "[presets][baseline-compatibility]")
{
	using PresetContent::HasAliasOf;
	const json lighting{ { "_feature", "LinearLighting" }, { "pointLightMult", 2.0 }, { "directionalLightMult", "invalid" } };
	CHECK(HasAliasOf("LinearLighting", lighting, "CSUtility", "pointLightMult"));
	CHECK(HasAliasOf("LinearLighting", lighting, "CSUtility", "linearPointLightMult"));
	CHECK_FALSE(HasAliasOf("LinearLighting", lighting, "CSUtility", "directionalLightMult"));
	CHECK_FALSE(HasAliasOf("CSUtility", { { "pointLightMult", 2.0 } }, "CSUtility", "pointLightMult"));
	CHECK(HasAliasOf("WetnessEffects", { { "SkinWetness", 0.5 } }, "WetnessEffects", "HairWetness"));
	CHECK_FALSE(HasAliasOf("WetnessEffects", { { "HairWetness", 0.5 } }, "WetnessEffects", "HairWetness"));
}

TEST_CASE("New scene packs go on top and disabled ones keep their place", "[presets]")
{
	using namespace PresetActivation;
	using Ids = std::vector<std::string>;
	auto state = nlohmann::json::object();
	Ids order{ "B" };
	Ids enabled{ "B" };
	const auto startup = [&](const Ids& discovered, bool automatic = true) {
		std::vector<Candidate> candidates;
		for (const auto& id : discovered)
			candidates.push_back({ id, { { "scene/value", id } } });
		state = PresetState::Normalize(PresetState::RestorePrivateState({}, nlohmann::json::parse(state.dump())));
		RetainInstalledChoices(state, [&](const auto& id) { return !std::ranges::contains(discovered, id); });
		order = PresetState::RetainLoadOrder(order, {}, discovered);
		enabled = Select(candidates, enabled, PresetState::ReadIds(state, "disabledScenePackIds"), automatic, order);
		return enabled;
	};
	REQUIRE(startup({ "A", "B" }) == Ids{ "A", "B" });
	PresetState::SetDisabled(state, "disabledScenePackIds", "A", true);
	REQUIRE(startup({ "A", "B", "C" }) == Ids{ "C", "B" });
	REQUIRE(startup({ "A", "B", "C", "D" }, false) == Ids{ "C", "B" });
	PresetState::SetDisabled(state, "disabledScenePackIds", "A", false);
	REQUIRE(startup({ "A", "B", "C", "D" }) == Ids{ "D", "C", "A", "B" });
}

TEST_CASE("A returning Base Settings pack takes priority above the surviving manual order", "[presets]")
{
	const std::vector<std::string> discovered{ "Z", "M", "B", "A" };
	const std::vector<std::string> previous{ "B", "A", "M" };
	const std::vector<std::string> enabled{ "B", "M" };
	const auto order = PresetState::RetainLoadOrder(previous, enabled, discovered);
	REQUIRE(order == std::vector<std::string>{ "B", "A", "M", "Z" });
	REQUIRE(PresetState::OrderEnabledPacks(order, std::vector<std::string>{ "Z", "M", "B" }) ==
			std::vector<std::string>{ "B", "M", "Z" });
	const auto absent = PresetState::RetainLoadOrder(order, {}, std::vector<std::string>{ "Z", "M", "A" });
	REQUIRE(PresetState::RetainLoadOrder(absent, {}, discovered) == std::vector<std::string>{ "A", "M", "Z", "B" });
}

TEST_CASE("Unavailable preset slots survive a live refresh and expire individually at startup", "[presets]")
{
	using PresetActivation::ReconcileUnavailableChoices;
	const char* key = "baselinePackOrder";
	auto held = nlohmann::json::object();
	std::vector<std::string> order{ "A", "B", "C", "D" };
	const auto missing = [](const auto& id) { return id == "A" || id == "C"; };
	ReconcileUnavailableChoices(held, key, order, missing, false);
	REQUIRE(order == std::vector<std::string>{ "B", "D" });
	std::ranges::reverse(order);
	order.push_back("New");
	ReconcileUnavailableChoices(held, key, order, missing, false);
	REQUIRE(order == std::vector<std::string>{ "D", "B", "New" });
	const auto restored = PresetState::RestorePrivateState({}, { { PresetState::kUnavailableChoicesKey, held } });
	held = restored.at(PresetState::kUnavailableChoicesKey);
	ReconcileUnavailableChoices(held, key, order, [](const auto& id) { return id == "A"; }, true);
	REQUIRE(order == std::vector<std::string>{ "D", "C", "B", "New" });
	REQUIRE(held.empty());
}

TEST_CASE("A returning scene respects manual choices made during its absence", "[presets]")
{
	using namespace PresetActivation;
	const Candidate a{ "A", { { "exclusive/payload", 1 } } };
	const Candidate b{ "B", { { "night", 1 } } };
	const Candidate c{ "C", { { "exclusive/payload", 2 } } };
	auto held = nlohmann::json::object();
	const char* key = "enabledScenePackIds";
	std::vector<std::string> enabled{ a.id, b.id };
	const auto missingA = [&](const auto& id) { return id == a.id; };
	ReconcileUnavailableChoices(held, key, enabled, missingA, false);
	REQUIRE(enabled == std::vector{ b.id });

	auto expected = std::vector{ b.id, a.id };
	SECTION("The original slots return when the user makes no change")
	{
		REQUIRE(held.at(key) == nlohmann::json::array({ a.id }));
	}
	SECTION("A later conflicting choice survives another refresh and a restart")
	{
		enabled.push_back(c.id);
		ReconcileUnavailableChoices(held, key, enabled, missingA, false);
		const auto restored = PresetState::RestorePrivateState({}, { { PresetState::kUnavailableChoicesKey, held } });
		held = restored.at(PresetState::kUnavailableChoicesKey);
		expected = { c.id, b.id };
	}
	SECTION("A later compatible choice preserves the original slots")
	{
		enabled.push_back("D");
		expected.insert(expected.begin(), "D");
	}
	const auto returning = PresetState::ReadIds(held, key);
	ReconcileUnavailableChoices(held, key, enabled, [](const auto&) { return false; }, true);
	const std::vector<std::string> order{ b.id, c.id, "D", a.id };
	REQUIRE(Select(std::vector<Candidate>{ a, b, c, { "D", {} } }, enabled, {}, false, order, returning) == expected);
}

TEST_CASE("Reinstalling a disabled pack restores ordinary scene and baseline selection", "[presets]")
{
	using namespace PresetActivation;
	const Candidate a{ "A", { { "day", 1 } } };
	const Candidate b{ "B", { { "day", 2 }, { "night", 2 } } };
	const Candidate c{ "C", { { "night", 1 } } };
	const std::vector<std::string> baselines{ "B", "Other" };
	const std::vector<std::string> order{ "C", "A", "B" };
	const std::vector<std::string> alternatives{ "A", "C" };
	const std::vector<std::string> returned{ "B" };
	const std::vector candidates{ a, b, c };
	auto state = nlohmann::json::object();
	for (const auto key : { "disabledScenePackIds", "disabledBaselinePackIds" })
		for (const auto& id : baselines)
			PresetState::SetDisabled(state, key, id, true);
	RetainInstalledChoices(state, [](const auto&) { return false; });
	REQUIRE(Select(candidates, {}, PresetState::ReadIds(state, "disabledScenePackIds"), true, order) == alternatives);
	REQUIRE(PresetState::DiscoverBaselines(state, baselines).at("baselinePackIds").empty());

	RetainInstalledChoices(state, [&](const auto& id) { return id == b.id; });
	state = PresetState::RestorePrivateState({}, nlohmann::json::parse(state.dump()));
	const auto disabled = PresetState::ReadIds(state, "disabledScenePackIds");
	REQUIRE(disabled == std::vector<std::string>{ "Other" });
	REQUIRE(PresetState::ReadIds(state, "disabledBaselinePackIds") == disabled);
	REQUIRE(Select(std::vector{ b }, {}, disabled, false, order).empty());
	REQUIRE(PresetState::DiscoverBaselines(state, baselines, false).at("baselinePackIds").empty());
	REQUIRE(Select(std::vector{ b }, {}, disabled, true, order) == returned);
	REQUIRE(Select(candidates, {}, disabled, true, order) == std::vector<std::string>{ "B", "A", "C" });
	REQUIRE(PresetState::DiscoverBaselines(state, baselines).at("baselinePackIds") == returned);
}

TEST_CASE("Returning presets follow the installed pipeline unless explicitly disabled", "[presets]")
{
	using namespace PresetActivation;
	const Candidate scene{ "Legacy Scene - DOSP", { { "pipeline", "CS" } } };
	const Candidate effects{ "legacy:effects11", { { "pipeline", "E11" } } };
	const std::vector<std::string> sceneId{ scene.id };
	const std::vector<std::string> effectsId{ effects.id };
	const std::vector order{ scene.id, effects.id };
	auto result = Select(std::vector{ scene }, effectsId, {}, true, order);
	REQUIRE(result == sceneId);
	result = Select(std::vector{ effects }, result, {}, true, order);
	REQUIRE(result == effectsId);
	REQUIRE(Select(std::vector{ scene }, result, {}, true, order) == sceneId);
	REQUIRE(Select(std::vector{ scene }, result, sceneId, true, order).empty());
	REQUIRE(Select(std::vector{ scene }, result, {}, false, order).empty());
}

TEST_CASE("Preset file filters separate payload types without admitting other files", "[presets]")
{
	using PresetContent::FileFilter;
	using PresetContent::MatchesFileFilter;
	const std::array<std::pair<std::filesystem::path, FileFilter>, 6> payloads{
		std::pair{ "Baseline/Example.json", FileFilter::Baseline },
		std::pair{ "InteriorOnly/Example.json", FileFilter::Scene },
		std::pair{ "TimeOfDay/Day/Example.json", FileFilter::Scene },
		std::pair{ "Weather/0x123~Example.esp/Day/Example.json", FileFilter::Scene },
		std::pair{ "Locations/0x456~Example.esp/Example.json", FileFilter::Scene },
		std::pair{ "Forms/ImageSpaces/Example.json", FileFilter::Records }
	};
	for (const auto& [path, type] : payloads) {
		REQUIRE(MatchesFileFilter(path, FileFilter::All));
		REQUIRE(PresetContent::IsRecordFile(path) == (type == FileFilter::Records));
		for (auto filter : { FileFilter::Baseline, FileFilter::Scene, FileFilter::Records })
			REQUIRE(MatchesFileFilter(path, filter) == (filter == type));
	}
	for (const auto& path : { "", "Preset.json", "effects11/enbseries.ini", "Forms/Example.json", "Forms/ImageSpaces/Example.txt", "Forms/../Example.json", "Forms/./Example.json", "Forms/ImageSpaces/nested/Example.json", "../Baseline/Example.json", "C:/Baseline/Example.json" }) {
		REQUIRE_FALSE(PresetContent::IsRecordFile(path));
		for (auto filter : { FileFilter::All, FileFilter::Baseline, FileFilter::Scene, FileFilter::Records })
			REQUIRE_FALSE(MatchesFileFilter(path, filter));
	}
}

TEST_CASE("Only feature settings in baseline and scene payloads select a pipeline", "[presets]")
{
	using PresetContent::HasFeatureSettings;
	const std::optional settings{ nlohmann::json{ { "Enabled", false } } };
	const std::optional declared{ nlohmann::json{ { "_feature", "Example" }, { "Amount", 0 } } };
	REQUIRE(HasFeatureSettings({ "Baseline/Example.json", {}, settings }, "Example"));
	REQUIRE(HasFeatureSettings({ "Baseline/!Pack_Example.json", {}, settings }, "Example"));
	REQUIRE_FALSE(HasFeatureSettings({ "Baseline/~Pack_Example.json", {}, settings }, "Example"));
	REQUIRE(HasFeatureSettings({ "InteriorOnly/Pack_Example.json", {}, settings }, "Example"));
	REQUIRE(HasFeatureSettings({ "Weather/Day/One.json", {}, declared }, "Example"));
	REQUIRE_FALSE(HasFeatureSettings({ "InteriorOnly/Pack_Other.json", {}, declared }, "Other"));
	REQUIRE_FALSE(HasFeatureSettings({ "Forms/Plugin/Example.json", {}, declared }, "Example"));
	REQUIRE_FALSE(HasFeatureSettings({ "Baseline/Example.json", {}, std::optional{ nlohmann::json{ { "_version", 1 } } } }, "Example"));
	REQUIRE_FALSE(HasFeatureSettings({ "Baseline/Example.json", {}, std::nullopt }, "Example"));
}

TEST_CASE("Scene packs without post processing can stay enabled alongside Effects 11", "[presets]")
{
	using namespace PresetActivation;
	Candidate effects{ "legacy:effects11", {} };
	MarkPipeline(effects.settings, true, false);
	Candidate scene{ "Lighting", PresetContent::Describe("InteriorOnly/Pack_Example.json", { { "Amount", 1 } }) };
	MarkPipeline(scene.settings, false, false);
	REQUIRE_FALSE(ExcludesEachOther(scene.settings, effects.settings));

	const std::vector candidates{ scene, effects };
	const std::vector<std::string> order{ effects.id, scene.id };
	const std::vector<std::string> enabled{ scene.id, effects.id };
	REQUIRE(Select(candidates, enabled, {}, false, order) == enabled);
	REQUIRE(Select(candidates, {}, {}, true, order) == enabled);

	MarkPipeline(scene.settings, false, true);
	REQUIRE(ExcludesEachOther(scene.settings, effects.settings));
	REQUIRE(Select(std::vector{ scene, effects }, {}, {}, true, order) == std::vector{ scene.id });
}

TEST_CASE("Enabled scene handoffs respect the active Effects 11 pack's choices", "[presets]")
{
	using nlohmann::json;
	const json defaults{
		{ "Lighting", { { "Aurora", true }, { "Fog", true } } },
		{ "Effects", { { "Clouds", true } } },
		{ "legacy:effects11", json::object() }
	};
	const json overrides{
		{ "Effects", { { "Fog", false } } },
		{ "Lighting", { { "Aurora", false } } }
	};
	const auto readDefaults = [&](const std::string& id) { return defaults.at(id); };
	const std::vector<std::string> enabled{ "Effects", "Lighting" };
	CHECK(PresetActivation::ResolveSceneControl(enabled, "Effects", overrides, readDefaults) ==
		  json{ { "Aurora", true }, { "Fog", false }, { "Clouds", true } });
	const std::vector<std::string> legacy{ "Lighting", "legacy:effects11" };
	CHECK(PresetActivation::ResolveSceneControl(legacy, "legacy:effects11", overrides, readDefaults) == defaults.at("Lighting"));
	CHECK(PresetActivation::ResolveSceneControl(std::span(legacy).last(1), "legacy:effects11", overrides, readDefaults).empty());
}

TEST_CASE("Preset conflicts use setting addresses rather than filenames", "[presets]")
{
	using PresetContent::Describe;
	const nlohmann::json first{ { "_feature", "Example" }, { "Group", { { "Amount", 0.5 } } } };
	const auto footprint = Describe("Weather/0x123~example.esp/Day/One.json", first);
	REQUIRE(Conflicts(footprint, Describe("Weather/0x123~EXAMPLE.esp/Day/Other.json",
									 { { "_feature", "Example" }, { "Group", { { "Amount", 0.8 } } } })));
	REQUIRE_FALSE(Conflicts(footprint, Describe("Weather/0x123~example.esp/Night/Other.json", first)));
	REQUIRE_FALSE(Conflicts(footprint, Describe("Weather/0x123~example.esp/Day/Other.json",
										   { { "_feature", "Example" }, { "Group", { { "Other", 1.0 } } } })));
	REQUIRE(Describe("TimeOfDay/Day/Legacy_Example.json", { { "Group", { { "Amount", 0.5 } } } }).contains("scene/timeofday/day/Example/Group/Amount"));
	REQUIRE(Describe("InteriorOnly/Invalid.json", { { "_feature", false } }).empty());
	REQUIRE(Conflicts(Describe("Forms/One.json", { { "value", 1 } }), Describe("Forms/One.json", { { "value", 2 } })));
	const auto base = Describe("Baseline/Example.json", { { "Amount", 0.5 } });
	REQUIRE_FALSE(base.empty());
	REQUIRE_FALSE(Conflicts(base, Describe("Baseline/Example.json", { { "Amount", 0.8 } })));
}

TEST_CASE("Scene mode, transitions and deletions participate in preset conflicts", "[presets]")
{
	const nlohmann::json original{ { "_feature", "Example" }, { "Amount", 0.5 }, { "_metadata", { { "timeOfDayEnabled", false } } } };
	auto deleted = original;
	deleted["_metadata"]["entryDeletions"]["Amount"] = true;
	const auto first = PresetContent::Describe("Weather/0x123~example.esp/One.json", original);
	REQUIRE(Conflicts(first, PresetContent::Describe("Weather/0x123~example.esp/Two.json", deleted)));
	auto transition = original;
	transition["_metadata"]["entryTransitions"]["Amount"] = 2.0;
	REQUIRE(Conflicts(first, PresetContent::Describe("Weather/0x123~example.esp/Two.json", transition)));
	auto periodic = original;
	periodic["_metadata"]["timeOfDayEnabled"] = true;
	REQUIRE(Conflicts(first, PresetContent::Describe("Weather/0x123~example.esp/Day/Two.json", periodic)));
	REQUIRE_FALSE(PresetContent::IsSceneFile("InteriorOnly/../Baseline/Example.json"));
	REQUIRE(PresetContent::PathKey(std::filesystem::path(u8"Weather/0x123~日本語.esp/Day")) == "weather/0x123~日本語.esp/day");
}

TEST_CASE("Deleting selected preset settings preserves other values and metadata", "[presets]")
{
	nlohmann::json document{
		{ "_feature", "Example" }, { "Group", { { "Amount", 0.5 }, { "Kept", 2 } } },
		{ "_metadata", { { "author", "Author" }, { "entryTransitions", { { "Group", { { "Amount", 2.0 }, { "Kept", 3.0 } } } } },
						   { "entryDeletions", { { "Group", { { "Amount", true } } } } } } }
	};
	const std::array<std::string, 1> paths{ "/Group/Amount" };
	REQUIRE(PresetContent::RemoveSettings(document, paths));
	REQUIRE_FALSE(document.at("Group").contains("Amount"));
	REQUIRE(document.at("Group").at("Kept") == 2);
	REQUIRE(document.at("_metadata").at("author") == "Author");
	REQUIRE(document.at("_metadata").at("entryTransitions").at("Group").at("Kept") == 3.0);
	REQUIRE(document.at("_metadata").at("entryDeletions").empty());
	REQUIRE_FALSE(PresetContent::RemoveSettings(document, std::array<std::string, 1>{ "/_feature" }));
	REQUIRE(document.at("_feature") == "Example");
}

TEST_CASE("Editing a preset value preserves unrelated settings and scene metadata", "[presets][preset-edit]")
{
	using namespace PresetContent;
	using json = nlohmann::json;
	const json original{
		{ "_feature", "Example" }, { "Group", { { "Amount", 0.5 }, { "Kept", 2 } } },
		{ "_metadata", { { "entryTransitions", { { "Group", { { "Amount", 2.0 } } } } } } }
	};
	auto document = original;
	REQUIRE(ReplaceSetting(document, "/Group/Amount", 0.5, 1) == SettingEditResult::Changed);
	REQUIRE(document.at("Group").at("Amount").is_number_float());
	REQUIRE(document.at("Group").at("Amount") == 1.0);
	document["Group"]["Amount"] = 0.5;
	REQUIRE(document == original);
	REQUIRE(ReplaceSetting(document, "/Group/Amount", 0.5, 0.5) == SettingEditResult::Unchanged);
}

TEST_CASE("Preset value editing refuses stale, missing and internal paths", "[presets][preset-edit]")
{
	using namespace PresetContent;
	const nlohmann::json original{ { "Amount", 0.75 }, { "Group", { { "_hidden", 1 } } }, { "_feature", "Example" } };
	auto document = original;
	REQUIRE(ReplaceSetting(document, "/Amount", 0.5, 0.9) == SettingEditResult::Stale);
	REQUIRE(ReplaceSetting(document, "/Amount", 0, 0.9) == SettingEditResult::Stale);
	REQUIRE(ReplaceSetting(document, "/Missing", nullptr, 0.9) == SettingEditResult::Missing);
	REQUIRE(ReplaceSetting(document, "", original, nlohmann::json::object()) == SettingEditResult::Missing);
	REQUIRE(ReplaceSetting(document, "/_feature", "Example", "Other") == SettingEditResult::Missing);
	REQUIRE(ReplaceSetting(document, "/Group/_hidden", 1, 2) == SettingEditResult::Missing);
	REQUIRE(ReplaceSetting(document, "/~invalid", 1, 2) == SettingEditResult::InvalidValue);
	REQUIRE(document == original);
}

TEST_CASE("Scene preset edits preserve the value authored before the first save", "[presets][preset-edit]")
{
	using namespace PresetContent;
	using json = nlohmann::json;
	const json competing{ { "_feature", "Example" }, { "Group", { { "Effect/Strength", 1.0 }, { "Keep", 2.0 } } } };
	const auto file = std::filesystem::path("InteriorOnly/Example.json");
	const auto competingFootprint = Describe(file, competing);
	auto document = competing;
	const std::string path = "/Group/Effect~1Strength";
	REQUIRE(ReplaceSetting(document, path, 1.0, 0.75, nullptr, true) == SettingEditResult::Changed);
	document = json::parse(document.dump());
	REQUIRE(Conflicts(Describe(file, document), competingFootprint));
	REQUIRE(ReplaceSetting(document, path, 0.75, 0.5, nullptr, true) == SettingEditResult::Changed);
	document = json::parse(document.dump());
	const auto original = document.at("_metadata").at(kSceneDefaultsKey).at(path);
	REQUIRE(original == 1.0);
	REQUIRE(ReplaceSetting(document, path, 0.5, original, nullptr, true) == SettingEditResult::Changed);
	REQUIRE(document.at(json::json_pointer(path)) == 1.0);
	REQUIRE_FALSE(Conflicts(Describe(file, json::parse(document.dump())), competingFootprint));
	REQUIRE(RemoveSettings(document, std::array{ path }));
	REQUIRE_FALSE(document.at("_metadata").contains(kSceneDefaultsKey));
	REQUIRE(document.at("Group").at("Keep") == 2.0);
}

TEST_CASE("Preset value editing validates types, bounds and finite numbers", "[presets][preset-edit]")
{
	using namespace PresetContent;
	using json = nlohmann::json;
	const json original{ { "Signed", -1 }, { "Unsigned", std::uint32_t{ 7 } }, { "Float", 0.5 },
		{ "Enabled", true }, { "Name", "Original" }, { "Vector", { 1.0, 2.0 } } };
	auto document = original;
	REQUIRE(ReplaceSetting(document, "/Signed", -1, 1.5) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Signed", -1, std::numeric_limits<std::int64_t>::max()) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Unsigned", std::uint32_t{ 7 }, -1) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Float", 0.5, std::numeric_limits<double>::infinity()) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Float", 0.5, std::numeric_limits<double>::quiet_NaN()) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Enabled", true, 1) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Name", "Original", 1) == SettingEditResult::InvalidValue);
	REQUIRE(ReplaceSetting(document, "/Vector", json{ 1.0, 2.0 }, json{ 3.0 }) == SettingEditResult::InvalidValue);
	REQUIRE(document == original);
}

TEST_CASE("Preset value editing retains numeric types in arrays and records", "[presets][preset-edit]")
{
	using namespace PresetContent;
	using json = nlohmann::json;
	json document{ { "Vector", { 1.0, 2.0 } }, { "Flags", { 1, 2 } }, { "Enabled", true },
		{ "Unsigned", std::uint32_t{ 7 } }, { "Name/With~Escapes", "Old" },
		{ "Records", json::array({ { { "Value", 0.5 } } }) } };
	REQUIRE(ReplaceSetting(document, "/Vector", json{ 1.0, 2.0 }, json{ 3, 4 }) == SettingEditResult::Changed);
	REQUIRE(document["Vector"][0].is_number_float());
	REQUIRE(document["Vector"][1].is_number_float());
	REQUIRE(ReplaceSetting(document, "/Flags", json{ 1, 2 }, json{ 3, 4, 5 }) == SettingEditResult::Changed);
	REQUIRE(ReplaceSetting(document, "/Unsigned", std::uint32_t{ 7 }, 8) == SettingEditResult::Changed);
	REQUIRE(document["Unsigned"].is_number_unsigned());
	REQUIRE(ReplaceSetting(document, "/Enabled", true, false) == SettingEditResult::Changed);
	REQUIRE(ReplaceSetting(document, "/Name~1With~0Escapes", "Old", "New") == SettingEditResult::Changed);
	REQUIRE(ReplaceSetting(document, "/Records", json::array({ { { "Value", 0.5 } } }),
				json::array({ { { "Value", 2 } } })) == SettingEditResult::Changed);
	REQUIRE(document["Records"][0]["Value"].is_number_float());
	const auto original = document;
	REQUIRE(ReplaceSetting(document, "/Records", document["Records"], json::array({ { { "Value", "Invalid" } } })) == SettingEditResult::InvalidValue);
	REQUIRE(document == original);
}

TEST_CASE("Preset editing honors declared numeric types in older JSON files", "[presets][preset-edit]")
{
	using namespace PresetContent;
	using json = nlohmann::json;
	json document{ { "Float", 1 }, { "Integer", 1 }, { "Vector", { 1, 2 } } };
	const json floatType = 1.0;
	REQUIRE(ReplaceSetting(document, "/Float", 1, 1.25, &floatType) == SettingEditResult::Changed);
	REQUIRE(document["Float"].is_number_float());
	REQUIRE(document["Float"] == 1.25);
	const json integerType = 1;
	REQUIRE(ReplaceSetting(document, "/Integer", 1, 1.25, &integerType) == SettingEditResult::InvalidValue);
	const json vectorType{ 1.0, 2.0 };
	REQUIRE(ReplaceSetting(document, "/Vector", json{ 1, 2 }, json{ 1.25, 2.75 }, &vectorType) == SettingEditResult::Changed);
	REQUIRE(document["Vector"][0].is_number_float());
	REQUIRE(document["Vector"][1].is_number_float());
	REQUIRE(SceneFeatureName("InteriorOnly/Legacy_Example.json", { { "_feature", "" } }) == "Example");
}

TEST_CASE("Enabled scene presets that set the same value both stay enabled", "[presets]")
{
	const std::vector<PresetActivation::Candidate> candidates{ { "First", { { "field", 1 } } }, { "Second", { { "field", 2 } } } };
	const std::vector<std::string> enabled{ "Second", "First" };
	const std::vector<std::string> order{ "First", "Second" };
	REQUIRE(PresetActivation::Select(candidates, enabled, {}, false, order) == enabled);
}

TEST_CASE("An exported pack yields to the enabled packs it now conflicts with", "[presets]")
{
	using namespace PresetActivation;
	const std::vector<std::string> enabled{ "Effects", "Exported" };
	const std::vector<std::string> order{ "Effects", "Exported" };
	const std::vector<std::string> yielding{ "Exported" };
	Candidate effects{ "Effects", {} };
	Candidate exported{ "Exported", {} };
	MarkPipeline(effects.settings, true, false);
	SECTION("The other pack stays on when their pipelines differ")
	{
		MarkPipeline(exported.settings, false, true);
		const std::vector candidates{ effects, exported };
		CHECK(Select(candidates, enabled, {}, false, order, yielding) == std::vector{ effects.id });
		CHECK(Select(candidates, enabled, {}, false, order) == std::vector{ exported.id });
	}
	SECTION("Both stay on when they do not conflict")
	{
		const auto selected = Select(std::vector{ effects, exported }, enabled, {}, false, order, yielding);
		CHECK(PresetState::OrderEnabledPacks(order, selected) == enabled);
	}
}

TEST_CASE("Deleting shared scene settings keeps other preset choices unchanged", "[presets]")
{
	using namespace PresetActivation;
	using json = nlohmann::json;
	const std::filesystem::path file = "InteriorOnly/Feature.json";
	json first{ { "_feature", "Feature" }, { "Value", 1 }, { "FirstOnly", 2 } };
	json second{ { "_feature", "Feature" }, { "Value", 1 }, { "SecondOnly", 3 } };
	const json third{ { "_feature", "Feature" }, { "Value", 4 } };
	const std::vector<std::string> enabled{ "First", "Second" };
	const std::vector<std::string> order{ "Third", "Second", "First" };
	const auto rescan = [&] {
		return Select(std::vector<Candidate>{ { "First", PresetContent::Describe(file, first) },
						  { "Second", PresetContent::Describe(file, second) },
						  { "Third", PresetContent::Describe(file, third) } },
			enabled, {}, false, order);
	};
	REQUIRE(rescan() == enabled);
	first["Value"] = 5;
	REQUIRE(Conflicts(PresetContent::Describe(file, first), PresetContent::Describe(file, second)));
	const std::array<std::string, 1> paths{ "/Value" };
	REQUIRE(PresetContent::RemoveSettings(first, paths));
	REQUIRE(second.at("Value") == 1);
	REQUIRE(rescan() == enabled);
	REQUIRE(PresetContent::RemoveSettings(second, paths));
	REQUIRE(rescan() == enabled);
}

TEST_CASE("Scene drafts suspend and resume only their owned entries", "[presets][scene-draft]")
{
	using Entry = nlohmann::json;
	std::vector<Entry> entries{
		{ { "owner", "first" }, { "period", 0 }, { "source", "user" }, { "value", 1 } },
		{ { "owner", "first" }, { "period", 0 }, { "source", "pack" }, { "value", 2 } },
		{ { "owner", "second" }, { "period", 0 }, { "source", "user" }, { "value", 3 } },
		{ { "owner", "first" }, { "period", 1 }, { "source", "user" }, { "value", 4 } }
	};
	const auto matches = [](const Entry& entry) {
		return entry.at("owner") == "first" && entry.at("period") == 0 && entry.at("source") == "user";
	};
	SceneEntryDraft<Entry> draft;
	draft.Begin(entries, matches);
	REQUIRE_FALSE(draft.HasChanges(entries, matches));
	entries[0]["value"] = 10;
	entries[0]["future"] = "kept";
	entries[2]["value"] = 30;
	REQUIRE(draft.HasChanges(entries, matches));
	const auto persisted = draft.SavedView(entries, matches);
	REQUIRE(persisted[0].at("value") == 1);
	REQUIRE(persisted[1].at("value") == 2);
	REQUIRE(persisted[2].at("value") == 30);
	REQUIRE(persisted[3].at("value") == 4);
	REQUIRE(entries[0].at("value") == 10);
	draft.Suspend(entries, matches);
	REQUIRE_FALSE(draft.IsActive());
	REQUIRE(entries[0].at("value") == 1);
	REQUIRE(entries[2].at("value") == 30);
	REQUIRE(draft.HasChanges(entries, matches));
	entries[2]["value"] = 31;
	draft.Resume(entries, matches);
	REQUIRE(draft.IsActive());
	REQUIRE(entries[0].at("value") == 10);
	REQUIRE(entries[0].at("future") == "kept");
	REQUIRE(entries[2].at("value") == 31);
	draft.Accept(entries, matches);
	REQUIRE_FALSE(draft.HasChanges(entries, matches));
	draft.Suspend(entries, matches);
	REQUIRE(entries[0].at("value") == 10);
}

TEST_CASE("Hidden toolbar undo and resume preserve other scene edits", "[presets][scene-draft]")
{
	using Entry = std::pair<int, int>;
	std::vector<Entry> entries{ { 1, 10 }, { 2, 20 } };
	const auto first = [](const Entry& entry) { return entry.first == 1; };
	const auto second = [](const Entry& entry) { return entry.first == 2; };
	SceneEntryDraft<Entry> a;
	SceneEntryDraft<Entry> b;
	a.Begin(entries, first);
	const auto before = a.CaptureWorking(entries, first);
	entries.front().second = 11;
	a.Suspend(entries, first);
	const auto after = a.CaptureWorking(entries, first);

	b.Begin(entries, second);
	entries.back().second = 21;
	a.RestoreSelection(entries, before, first);
	REQUIRE_FALSE(a.HasChanges(entries, first));
	REQUIRE(entries.back().second == 21);
	a.RestoreSelection(entries, after, first);
	REQUIRE(entries.front().second == 10);
	b.Accept(entries, second);
	b.Suspend(entries, second);

	entries.front().second = 12;
	a.Resume(entries, first);
	REQUIRE(entries.front().second == 11);
	REQUIRE(entries.back().second == 21);
	a.Suspend(entries, first);
	REQUIRE(entries.front().second == 12);
}

TEST_CASE("Scene drafts retain unsaved additions and deletions until accepted", "[presets][scene-draft]")
{
	using Entry = nlohmann::json;
	const auto matches = [](const Entry& entry) { return entry.at("owner") == "first"; };
	std::vector<Entry> entries{ { { "owner", "other" }, { "value", 1 } } };
	SceneEntryDraft<Entry> draft;
	draft.Begin(entries, matches);
	entries.push_back({ { "owner", "first" }, { "value", 2 } });
	REQUIRE(draft.HasChanges(entries, matches));
	REQUIRE(draft.SavedView(entries, matches).size() == 1);
	draft.Suspend(entries, matches);
	REQUIRE(entries.size() == 1);
	draft.Resume(entries, matches);
	REQUIRE(entries.size() == 2);
	REQUIRE(draft.HasChanges(entries, matches));
	draft.Accept(entries, matches);
	entries.erase(entries.begin() + 1);
	REQUIRE(draft.HasChanges(entries, matches));
	REQUIRE(draft.SavedView(entries, matches).size() == 2);
	draft.Suspend(entries, matches);
	REQUIRE(entries.size() == 2);
	draft.Resume(entries, matches);
	REQUIRE(entries.size() == 1);
	draft.Accept(entries, matches);
	REQUIRE_FALSE(draft.HasChanges(entries, matches));
}

TEST_CASE("Scene draft undo snapshots keep authored contents when the preview closes", "[presets][scene-draft]")
{
	using Entry = nlohmann::json;
	const auto matches = [](const Entry& entry) { return entry.at("owner") == "first"; };
	std::vector<Entry> entries{
		{ { "owner", "first" }, { "value", 1 } },
		{ { "owner", "other" }, { "value", 2 } },
		{ { "owner", "first" }, { "value", 3 } }
	};
	SceneEntryDraft<Entry> draft;
	draft.Begin(entries, matches);
	entries[0]["value"] = 10;
	entries.push_back({ { "owner", "other" }, { "value", 4 } });
	entries.push_back({ { "owner", "first" }, { "value", 5 } });
	const auto authored = draft.WorkingView(entries, matches);
	draft.Suspend(entries, matches);
	REQUIRE(draft.WorkingView(entries, matches) == authored);
	REQUIRE(entries[0].at("value") == 1);
	entries.push_back({ { "owner", "new" }, { "value", 6 } });
	auto nextAuthored = authored;
	nextAuthored.push_back(entries.back());
	REQUIRE(draft.WorkingView(entries, matches) == nextAuthored);
	draft.Resume(entries, matches);
	REQUIRE(entries == nextAuthored);
	entries.erase(entries.begin() + 2);
	const auto removed = entries;
	draft.Suspend(entries, matches);
	REQUIRE(draft.WorkingView(entries, matches) == removed);
	draft.Resume(entries, matches);
	REQUIRE(entries == removed);
	draft.Suspend(entries, matches);
	REQUIRE(draft.WorkingView(entries, matches) == removed);
	entries = authored;
	entries[0]["value"] = 5;
	entries[1]["value"] = 20;
	draft.RestoreWorking(entries, matches);
	REQUIRE_FALSE(draft.IsActive());
	REQUIRE(entries[0].at("value") == 1);
	REQUIRE(entries[1].at("value") == 20);
	REQUIRE(draft.WorkingView(entries, matches)[0].at("value") == 5);
	REQUIRE(draft.SavedView(entries, matches)[0].at("value") == 1);
	draft.Resume(entries, matches);
	REQUIRE(entries[0].at("value") == 5);
	entries[0]["value"] = 10;
	draft.RestoreWorking(entries, matches);
	REQUIRE(entries[0].at("value") == 10);
	REQUIRE(draft.SavedView(entries, matches)[0].at("value") == 1);
	draft.Accept(entries, matches);
	draft.Suspend(entries, matches);
	REQUIRE(entries[0].at("value") == 10);
	REQUIRE_FALSE(draft.HasChanges(entries, matches));
}

TEST_CASE("Render tasks run on the consumer and defer nested requests", "[presets][render-tasks]")
{
	Util::RenderTaskQueue queue;
	const auto owner = std::this_thread::get_id();
	std::vector<int> calls;
	std::thread::id callbackThread;
	std::jthread producer([&]() {
		queue.Enqueue([&]() {
			callbackThread = std::this_thread::get_id();
			calls.push_back(1);
			queue.Enqueue([&]() { calls.push_back(3); });
		});
		queue.Enqueue([&]() { calls.push_back(2); });
	});
	producer.join();
	REQUIRE(calls.empty());
	for (auto& task : queue.TakePending())
		task();
	REQUIRE(callbackThread == owner);
	REQUIRE(calls == std::vector{ 1, 2 });
	for (auto& task : queue.TakePending())
		task();
	REQUIRE(calls == std::vector{ 1, 2, 3 });
	REQUIRE(queue.TakePending().empty());
}

TEST_CASE("Concurrent render task producers retain every request across drains", "[presets][render-tasks]")
{
	Util::RenderTaskQueue queue;
	constexpr size_t producerCount = 4;
	constexpr size_t tasksPerProducer = 64;
	std::array<int, producerCount * tasksPerProducer> calls{};
	std::atomic<size_t> finished{ 0 };
	std::latch start{ 1 };
	std::array<std::jthread, producerCount> producers;
	for (size_t producer = 0; producer < producerCount; ++producer) {
		producers[producer] = std::jthread([&, producer]() {
			start.wait();
			for (size_t task = 0; task < tasksPerProducer; ++task)
				queue.Enqueue([&, index = producer * tasksPerProducer + task]() { ++calls[index]; });
			finished.fetch_add(1, std::memory_order_release);
		});
	}
	start.count_down();
	while (finished.load(std::memory_order_acquire) != producerCount) {
		for (auto& task : queue.TakePending())
			task();
		std::this_thread::yield();
	}
	for (auto& producer : producers)
		producer.join();
	for (auto& task : queue.TakePending())
		task();
	for (const auto count : calls)
		REQUIRE(count == 1);
	REQUIRE(queue.TakePending().empty());
}

TEST_CASE("Preset state retains metadata and ordered enabled layers", "[presets]")
{
	const json input{
		{ "activePackId", "Landscape" },
		{ "baselinePackIds", { "Foundation", "Landscape", "Foundation", "Night" } },
		{ "pipeline", "future-pipeline" },
		{ "pipelineRevision", 12 },
		{ "sceneControl", { { "Landscape", { { "futureSetting", true } } } } }
	};
	const auto result = PresetState::Normalize(input);
	REQUIRE(result["activePackId"] == "Landscape");
	REQUIRE(result["baselinePackIds"] == json::array({ "Foundation", "Landscape", "Night" }));
	REQUIRE(result["pipeline"] == input["pipeline"]);
	REQUIRE(result["pipelineRevision"] == input["pipelineRevision"]);
	REQUIRE(result["sceneControl"] == input["sceneControl"]);
	REQUIRE(PresetState::Normalize(result) == result);
}

TEST_CASE("Primary preset files shadow complete fallback documents before parsing", "[presets]")
{
	const auto directory = std::filesystem::temp_directory_path() /
	                       std::format("preset_roots_{}_{}", ::GetCurrentProcessId(), std::chrono::steady_clock::now().time_since_epoch().count());
	struct RemoveDirectory
	{
		std::filesystem::path path;
		~RemoveDirectory()
		{
			std::error_code error;
			std::filesystem::remove_all(path, error);
		}
	} cleanup{ directory };
	const std::array roots{ directory / "primary", directory / "fallback" };
	const std::filesystem::path relative = "Weather/Target/Pack_Settings.json";
	const auto write = [&](const std::filesystem::path& path, std::string_view data) {
		std::filesystem::create_directories(path.parent_path());
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		output << data;
		REQUIRE(output.good());
	};
	write(roots[0] / relative, R"({"Value":1})");
	write(roots[1] / relative, R"({"Value":2,"FallbackOnly":3})");
	const auto primary = PresetState::FindFirstExistingPayload(roots, relative);
	REQUIRE(primary == roots[0] / relative);

	write(primary, "{invalid");
	REQUIRE(PresetState::FindFirstExistingPayload(roots, relative) == primary);
	std::filesystem::remove(primary);
	REQUIRE(PresetState::FindFirstExistingPayload(roots, relative) == roots[1] / relative);
	REQUIRE(PresetState::FindFirstExistingPayload(roots, "missing.json").empty());
	REQUIRE(PresetState::FindFirstExistingPayload(roots, "../outside.json").empty());
	REQUIRE(PresetState::FindFirstExistingPayload(roots, roots[0] / relative).empty());
}

TEST_CASE("Rescans only read preset files that changed", "[presets]")
{
	const auto path = std::filesystem::temp_directory_path() /
	                  std::format("preset_cache_{}_{}.json", ::GetCurrentProcessId(), std::chrono::steady_clock::now().time_since_epoch().count());
	struct RemoveFile
	{
		std::filesystem::path path;
		~RemoveFile()
		{
			std::error_code error;
			std::filesystem::remove(path, error);
		}
	} cleanup{ path };
	const auto write = [&](std::string_view data, std::chrono::seconds age) {
		std::ofstream(path, std::ios::binary | std::ios::trunc) << data;
		std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - age);
	};
	int reads = 0;
	const auto read = [&](const std::filesystem::path& file) -> std::optional<nlohmann::json> {
		++reads;
		std::ifstream input(file);
		auto document = nlohmann::json::parse(input, nullptr, false);
		return document.is_discarded() ? std::nullopt : std::optional(std::move(document));
	};
	PresetState::DocumentCache cache;
	CHECK_FALSE(cache.Read(path, read));

	reads = 0;
	write(R"({"Value":1})", std::chrono::seconds(30));
	CHECK(cache.Read(path, read) == nlohmann::json{ { "Value", 1 } });
	CHECK(cache.Read(path, read) == nlohmann::json{ { "Value", 1 } });
	CHECK(reads == 1);

	write(R"({"Value":2})", std::chrono::seconds(20));
	CHECK(cache.Read(path, read) == nlohmann::json{ { "Value", 2 } });
	CHECK(reads == 2);

	write("{invalid", std::chrono::seconds(10));
	CHECK_FALSE(cache.Read(path, read));
	CHECK_FALSE(cache.Read(path, read));
	CHECK(reads == 4);
}

TEST_CASE("Malformed preset state cannot escape the preset root", "[presets]")
{
	for (const json invalid : { json(nullptr), json(7), json("pack"), json::array() }) {
		const auto result = PresetState::Normalize(invalid);
		REQUIRE(result["activePackId"] == "");
		REQUIRE(result["baselinePackIds"] == json::array());
	}
	const auto normalized = PresetState::Normalize({ { "activePackId", "../outside" },
		{ "baselinePackIds", { "Good Pack", "../outside", ".", "_private", "C:\\outside", "a/b", "a\\b", 1, nullptr, "Good Pack" } } });
	REQUIRE(normalized["activePackId"] == "");
	REQUIRE(normalized["baselinePackIds"] == json::array({ "Good Pack" }));
}

TEST_CASE("Preset state retains opaque provider selections", "[presets]")
{
	for (const auto* id : { "provider:Imported", "legacy:Existing" })
		REQUIRE(PresetState::Normalize({ { "activePackId", id } })["activePackId"] == id);
	for (const auto* id : { ":", "provider:", ":pack", "provider:../outside", "provider:pack:extra", "bad/name:pack", "provider:COM1" })
		REQUIRE(PresetState::Normalize({ { "activePackId", id } })["activePackId"] == "");
}

TEST_CASE("Preset normalization validates provider ids without losing independent fields", "[presets]")
{
	const auto registered = [](std::string_view id) { return id == "provider:library:selection"; };
	const json settings{
		{ "activePackId", 42 },
		{ "baselinePackIds", { "Foundation", "Foundation" } },
		{ "pipeline", "Vanilla" },
		{ "sceneControl", { { "Foundation", { { "enabled", true } } } } }
	};
	const auto normalized = PresetState::Normalize(settings, registered);
	REQUIRE(normalized["activePackId"] == "");
	REQUIRE(normalized["baselinePackIds"] == json::array({ "Foundation" }));
	REQUIRE(normalized["pipeline"] == settings["pipeline"]);
	REQUIRE(normalized["sceneControl"] == settings["sceneControl"]);
	REQUIRE(PresetState::Normalize({ { "activePackId", "provider:library:selection" } }, registered)["activePackId"] == "provider:library:selection");
}

TEST_CASE("Normalized feature edits are distinguished from legacy migration input", "[presets]")
{
	constexpr auto name = "Active Settings";
	REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits(json::object(), name));
	REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits(json(nullptr), name));
	for (const json version : { json(true), json("1"), json(PresetState::kFeatureSettingsVersion + 1) })
		REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits({ { PresetState::kFeatureSettingsVersionKey, version },
																 { PresetState::kNormalizedFeatureNamesKey, { name } } },
			name));
	const json state{ { PresetState::kFeatureSettingsVersionKey, PresetState::kFeatureSettingsVersion }, { "activePackId", "Portable" } };
	REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits(PresetState::Normalize(state), name));
}

TEST_CASE("Saving normalized features retains inactive legacy migration status", "[presets]")
{
	json state{ { "activePackId", "Portable" }, { "futureMetadata", { { "value", 7 } } } };
	PresetState::MarkNormalizedFeatureEdits(state, "Active Settings");
	REQUIRE(PresetState::HasNormalizedFeatureEdits(state, "Active Settings"));
	REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits(state, "Dormant Settings"));
	REQUIRE(state["futureMetadata"]["value"] == 7);

	auto nextSave = PresetState::Normalize(state);
	PresetState::MarkNormalizedFeatureEdits(nextSave, "Other Settings");
	PresetState::MarkNormalizedFeatureEdits(nextSave, "Other Settings");
	REQUIRE(PresetState::HasNormalizedFeatureEdits(nextSave, "Active Settings"));
	REQUIRE(PresetState::HasNormalizedFeatureEdits(nextSave, "Other Settings"));
	REQUIRE_FALSE(PresetState::HasNormalizedFeatureEdits(nextSave, "Dormant Settings"));
	REQUIRE(nextSave[PresetState::kNormalizedFeatureNamesKey].size() == 2);

	PresetState::MarkNormalizedFeatureEdits(nextSave, "Dormant Settings");
	REQUIRE(PresetState::HasNormalizedFeatureEdits(nextSave, "Dormant Settings"));
}

TEST_CASE("Preset identifiers reject Windows device names and ambiguous components", "[presets]")
{
	for (const auto* id : { "CON", "nul.json", "COM1", "LPT9.json", "trailing.", "trailing ", "a\nb", "a\tb" })
		REQUIRE_FALSE(PresetState::IsPackId(id));
	REQUIRE(PresetState::IsPackId("Day and Night"));
	REQUIRE(PresetState::IsPackId("My.Preset"));
}

TEST_CASE("Baseline shape validation accepts partial trees and complete arrays", "[presets]")
{
	const auto accepts = [](const json& values, const json& known) {
		std::vector<std::string> rejected;
		Util::Settings::CollectUnknownSettingKeys(values, known, "", rejected);
		return rejected.empty();
	};
	const json known{
		{ "Lighting", { { "Intensity", 1.0 }, { "Enabled", true } } },
		{ "Tint", { 1.0, 1.0, 1.0 } },
		{ "Asset", "default.dds" }
	};
	REQUIRE(accepts({ { "Lighting", { { "Intensity", 2 } } } }, known));
	REQUIRE(accepts({ { "Tint", { 1, 0.5, 0 } } }, known));
	REQUIRE(accepts({ { "Asset", "preset.dds" } }, known));
	REQUIRE_FALSE(accepts({ { "Lighting", { { "Unknown", 1.0 } } } }, known));
	REQUIRE_FALSE(accepts({ { "Lighting", false } }, known));
	REQUIRE_FALSE(accepts({ { "Tint", { 1.0, 0.5 } } }, known));
	REQUIRE_FALSE(accepts({ { "Tint", { 1.0, "bad", 0.0 } } }, known));
	REQUIRE_FALSE(accepts({ { "Lighting", { { "Enabled", 1 } } } }, known));
}

TEST_CASE("Baseline numeric validation prevents unsafe integer conversions", "[presets]")
{
	const auto accepts = [](const json& values, const json& known) {
		std::vector<std::string> rejected;
		Util::Settings::CollectUnknownSettingKeys(values, known, "", rejected);
		return rejected.empty();
	};
	const json unsignedKnown{ { "Count", std::uint32_t{ 1 } } };
	const json signedKnown{ { "Count", std::int32_t{ 1 } } };
	REQUIRE(accepts({ { "Count", 2 } }, unsignedKnown));
	REQUIRE_FALSE(accepts({ { "Count", -1 } }, unsignedKnown));
	REQUIRE_FALSE(accepts({ { "Count", 1.5 } }, unsignedKnown));
	REQUIRE_FALSE(accepts({ { "Count", 1.5 } }, signedKnown));
	REQUIRE_FALSE(accepts({ { "Count", "2" } }, signedKnown));
	REQUIRE_FALSE(accepts({ { "Count", std::uint64_t{ 4294967296 } } }, unsignedKnown));
	REQUIRE_FALSE(accepts({ { "Count", std::int64_t{ 2147483648 } } }, signedKnown));
}

TEST_CASE("Baseline switching retains personal deltas without serializing pack values", "[presets]")
{
	const json defaults{ { "Intensity", 1.0 }, { "Tint", { 1.0, 1.0, 1.0 } }, { "Enabled", true } };
	auto previousBase = defaults;
	previousBase.update({ { "Intensity", 2.0 } }, true);
	auto current = previousBase;
	current["Enabled"] = false;
	const auto personal = Util::Settings::BuildUserOverride(current, previousBase);
	REQUIRE(personal == json{ { "Enabled", false } });
	auto nextBase = defaults;
	nextBase.update({ { "Intensity", 3.0 }, { "Tint", { 0.2, 0.3, 0.4 } } }, true);
	auto resolved = nextBase;
	resolved.update(personal, true);
	REQUIRE(resolved["Intensity"] == 3.0);
	REQUIRE(resolved["Tint"] == nextBase["Tint"]);
	REQUIRE(resolved["Enabled"] == false);
	REQUIRE(Util::Settings::BuildUserOverride(resolved, nextBase) == personal);
}

TEST_CASE("Saving personal settings retains explicit values equal to the active Baseline", "[presets]")
{
	const json base{ { "Group", { { "Intensity", 2.0 }, { "Contrast", 1.0 } } }, { "Enabled", true } };
	const json savedKeys{ { "Group", { { "Intensity", 2.0 }, { "Removed", 7 } } } };
	const auto saved = Util::Settings::BuildUserOverride(base, base, savedKeys);
	REQUIRE(saved == json{ { "Group", { { "Intensity", 2.0 } } } });
	auto nextBase = base;
	nextBase["Group"]["Intensity"] = 3.0;
	nextBase["Group"]["Contrast"] = 1.5;
	auto resolved = nextBase;
	resolved.update(saved, true);
	REQUIRE(resolved["Group"]["Intensity"] == 2.0);
	REQUIRE(resolved["Group"]["Contrast"] == 1.5);
	REQUIRE(Util::Settings::BuildUserOverride(resolved, nextBase, saved) == saved);
}

TEST_CASE("Saving explicit boot preferences retains intent when the Baseline matches", "[presets]")
{
	const json base{ { "Optional", false }, { "Other", false } };
	const json preference{ { "Optional", false } };
	const auto saved = Util::Settings::BuildUserOverride(base, base, preference);
	REQUIRE(saved == preference);
	auto nextBase = base;
	nextBase["Optional"] = true;
	auto resolved = nextBase;
	resolved.update(saved, true);
	REQUIRE(resolved["Optional"] == false);
	REQUIRE_FALSE(saved.contains("Other"));
}

TEST_CASE("Climate period blending remains normalized through midnight and zero-width transitions", "[presets]")
{
	const std::array boundaries{ 5.0f, 7.5f, 10.0f, 16.0f, 18.5f, 21.0f };
	for (const auto width : { 0.0f, 1.0f, 2.0f }) {
		for (const auto ease : { 0.0f, 0.5f, 1.0f }) {
			for (int tick = 0; tick <= 96; ++tick) {
				const auto factors = PresetState::BlendPeriods(boundaries, width, ease, static_cast<float>(tick) * 0.25f);
				float sum = 0.0f;
				for (const auto factor : factors) {
					REQUIRE(std::isfinite(factor));
					REQUIRE(factor >= 0.0f);
					REQUIRE(factor <= 1.0f);
					sum += factor;
				}
				REQUIRE(sum == Catch::Approx(1.0f));
			}
		}
	}
	REQUIRE(PresetState::BlendPeriods(boundaries, 1.0f, 1.0f, 0.0f)[5] == 1.0f);
	REQUIRE(PresetState::BlendPeriods(boundaries, 1.0f, 1.0f, 12.0f)[2] == 1.0f);
	REQUIRE(PresetState::BlendPeriods(boundaries, 1.0f, 1.0f, 6.0f)[0] == 1.0f);
}

TEST_CASE("Climate period midpoints preview the selected phase", "[presets]")
{
	const std::array boundaries{ 5.0f, 7.5f, 10.0f, 16.0f, 18.5f, 21.0f };
	for (const auto width : { 0.0f, 1.0f, 2.0f }) {
		const auto blended = PresetState::BlendPeriodBoundaries(boundaries, width);
		for (size_t index = 0; index < boundaries.size(); ++index) {
			const auto end = index + 1 < boundaries.size() ? blended.starts[index + 1] : blended.starts.front() + 24.0f;
			const auto hour = std::fmod((blended.starts[index] + end) * 0.5f, 24.0f);
			const auto factors = PresetState::BlendPeriods(boundaries, width, 1.0f, hour);
			REQUIRE(factors[index] == Catch::Approx(1.0f));
		}
	}
}

TEST_CASE("Shipped default presets are never composed together", "[presets]")
{
	PresetActivation::Candidate sky{ "Default Physical Sky", { { "base/PostProcessing", 1 } } };
	PresetActivation::Candidate post{ "Default Post Processing", { { "scene/PostProcessing", 2 } } };
	const PresetActivation::Candidate addon{ "Addon", { { "scene/Other", 3 } } };
	const std::vector<std::string> enabled{ sky.id, post.id, addon.id };
	const std::vector<std::string> order{ addon.id, post.id, sky.id };
	PresetActivation::MarkDefaultAlternative(sky.settings, sky.id);
	PresetActivation::MarkDefaultAlternative(post.settings, post.id);

	const std::vector candidates{ sky, post, addon };
	CHECK(PresetActivation::Select(candidates, enabled, {}, false, order) == std::vector<std::string>{ sky.id, addon.id });
	CHECK(PresetActivation::Select(candidates, {}, {}, true, order) == std::vector{ addon.id });
	const std::array selectedPost{ post.id };
	CHECK(PresetActivation::Select(candidates, selectedPost, {}, true, order) == std::vector{ post.id, addon.id });
}
