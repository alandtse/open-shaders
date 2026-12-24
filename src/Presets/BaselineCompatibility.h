#pragma once

#include "BaselineManager.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <span>
#include <string_view>

namespace BaselineCompatibility
{
	struct SettingAlias
	{
		std::string_view sourceKey;
		std::string_view targetKey;
	};

	inline constexpr std::string_view kSourceFeature = "LinearLighting";
	inline constexpr std::string_view kTargetFeature = "CSUtility";
	inline constexpr std::string_view kAmbientKey = "ambientMult";
	inline constexpr SettingAlias kLightingAliases[]{
		{ "directionalLightMult", "directionalLightMult" },
		{ "pointLightMult", "pointLightMult" },
		{ "pointLightMult", "linearPointLightMult" },
	};
	inline constexpr SettingAlias kWetnessAliases[]{
		{ "SkinWetness", "HairWetness" },
	};

	struct FeatureAliases
	{
		std::string_view sourceFeature;
		std::string_view targetFeature;
		std::span<const SettingAlias> settings;
	};

	inline constexpr FeatureAliases kAliases[]{
		{ kSourceFeature, kTargetFeature, kLightingAliases },
		{ "WetnessEffects", "WetnessEffects", kWetnessAliases },
	};

	/** @brief Find the preset keys accepted from a feature before schema validation. */
	inline const FeatureAliases* FindAliases(std::string_view feature)
	{
		const auto group = std::ranges::find(kAliases, feature, &FeatureAliases::sourceFeature);
		return group == std::end(kAliases) ? nullptr : group;
	}

	inline bool IsAlias(std::string_view feature, std::string_view key)
	{
		const auto* group = FindAliases(feature);
		return group && std::ranges::contains(group->settings, key, &SettingAlias::sourceKey);
	}

	/** @brief Whether an explicit value here takes precedence over a preset alias. */
	inline bool IsAliasTarget(std::string_view feature, std::string_view key)
	{
		return std::ranges::any_of(kAliases, [&](const auto& group) {
			return group.targetFeature == feature && std::ranges::contains(group.settings, key, &SettingAlias::targetKey);
		});
	}

	inline bool IsSplitAlias(std::string_view feature, std::string_view key)
	{
		const auto* group = FindAliases(feature);
		return group && std::ranges::count(group->settings, key, &SettingAlias::sourceKey) > 1;
	}

	/** @brief Visits the current destinations of a top-level preset setting. */
	inline void VisitTargets(std::string_view feature, std::string_view key, auto visit)
	{
		bool mapped = false;
		if (const auto* group = FindAliases(feature)) {
			for (const auto& alias : group->settings) {
				if (key != alias.sourceKey)
					continue;
				visit(group->targetFeature, alias.targetKey, false);
				mapped = true;
			}
		}
		// Ambient multiplies both gains, so the original factor must be one after translation.
		if (!mapped || key == kAmbientKey)
			visit(feature, key, mapped);
	}

	/** @brief Resolves one pack before schema pruning, keeping explicit destinations ahead of aliases. */
	inline void ResolvePack(std::vector<BaselineManager::BaselineFile>& files, size_t first = 0)
	{
		const auto pack = std::span(files).subspan(first);
		const auto supplied = [&](std::string_view feature, std::string_view key) {
			return std::ranges::any_of(pack, [&](const auto& file) {
				return file.featureName == feature && file.values.contains(key);
			});
		};
		std::vector<BaselineManager::BaselineFile> translated;
		std::vector<std::pair<nlohmann::json*, nlohmann::json>> renamed;
		for (auto& file : pack) {
			const auto* group = FindAliases(file.featureName);
			if (!group)
				continue;
			nlohmann::json values = nlohmann::json::object();
			for (auto value = file.values.begin(); value != file.values.end();) {
				bool keep = !value->is_number();
				if (!keep) {
					VisitTargets(file.featureName, value.key(), [&](auto feature, auto key, bool neutral) {
						if (feature == file.featureName && key == value.key()) {
							keep = true;
							if (neutral)
								*value = 1.0;
						} else if (!supplied(feature, key))
							values[key] = *value;
					});
				}
				value = keep ? std::next(value) : file.values.erase(value);
			}
			if (values.empty())
				continue;
			if (group->targetFeature == file.featureName)
				renamed.emplace_back(&file.values, std::move(values));
			else {
				auto& target = translated.emplace_back(file);
				target.featureName = group->targetFeature;
				target.values = std::move(values);
			}
		}
		// A translated key must not shadow a later file as an explicit value.
		for (auto& [target, values] : renamed)
			target->update(values);
		for (auto& file : translated)
			files.push_back(std::move(file));
	}

	struct FeatureRule
	{
		std::string_view featureName;
		std::span<const std::string_view> ignoredKeys;
		bool (*shouldIgnore)(const nlohmann::json&) = nullptr;
	};

	inline constexpr std::string_view kUpstreamLocalShadowKeys[]{
		"EnableLocalShadows",
		"LocalShadowFilterScale",
		"LocalShadowResolution",
		"LocalShadowSamples",
		"LocalShadowSlots",
	};

	inline constexpr std::string_view kRetiredVolumetricFogKeys[]{
		"volumetricDepthDistributionScale",
		"volumetricFarGridPixelSize",
		"volumetricFarGridSizeZ",
		"volumetricFogDistance",
		"volumetricGridPixelSize",
		"volumetricGridSizeZ",
		"volumetricHistoryMissSampleCount",
		"volumetricHistoryWeight",
		"volumetricNearGridDistance",
		"volumetricSampleJitterMultiplier",
		"volumetricShadowBias",
		"volumetricUpsampleJitterMultiplier",
	};

	inline constexpr std::string_view kRetiredPostProcessingKeys[]{ "LUT" };

	inline bool HasNoLutPath(const nlohmann::json& lut)
	{
		if (!lut.is_object())
			return false;
		const auto settings = lut.find("settings");
		if (settings == lut.end())
			return true;
		const auto path = settings->find("LutPath");
		return settings->is_object() && (path == settings->end() || *path == "");
	}

	inline constexpr FeatureRule kRules[]{
		{ "LightLimitFix", kUpstreamLocalShadowKeys },
		{ "ExponentialHeightFog", kRetiredVolumetricFogKeys },
		{ "PostProcessing", kRetiredPostProcessingKeys, HasNoLutPath },
	};

	/** @brief Erases the top-level settings ignored for the named feature. */
	template <const auto& Rules = kRules>
	void EraseIgnoredSettings(std::string_view featureName, nlohmann::json& values)
	{
		for (const auto& rule : Rules) {
			if (rule.featureName != featureName)
				continue;
			for (const auto key : rule.ignoredKeys) {
				const auto value = values.find(key);
				if (value != values.end() && (!rule.shouldIgnore || rule.shouldIgnore(*value)))
					values.erase(value);
			}
		}
	}
}
