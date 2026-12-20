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
		{ kAmbientKey, "ambientLightMult" },
	};

	inline bool IsAlias(std::string_view feature, std::string_view key)
	{
		return feature == kSourceFeature && std::ranges::find(kLightingAliases, key, &SettingAlias::sourceKey) != std::end(kLightingAliases);
	}

	inline bool IsSplitAlias(std::string_view feature, std::string_view key)
	{
		return feature == kSourceFeature && std::ranges::count(kLightingAliases, key, &SettingAlias::sourceKey) > 1;
	}

	/** @brief Visits the current destinations of a top-level preset setting. */
	inline void VisitTargets(std::string_view feature, std::string_view key, auto visit)
	{
		bool mapped = false;
		if (feature == kSourceFeature) {
			for (const auto& alias : kLightingAliases) {
				if (key != alias.sourceKey)
					continue;
				visit(kTargetFeature, alias.targetKey, false);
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
		const auto supplied = [&](std::string_view key) {
			return std::ranges::any_of(pack, [&](const auto& file) {
				return file.featureName == kTargetFeature && file.values.contains(key);
			});
		};
		std::vector<BaselineManager::BaselineFile> translated;
		for (auto& file : pack) {
			if (file.featureName != kSourceFeature)
				continue;
			nlohmann::json values = nlohmann::json::object();
			for (auto value = file.values.begin(); value != file.values.end();) {
				bool keep = !value->is_number();
				if (!keep) {
					VisitTargets(file.featureName, value.key(), [&](auto feature, auto key, bool neutral) {
						if (feature == file.featureName) {
							keep = true;
							if (neutral)
								*value = 1.0;
						} else if (!supplied(key))
							values[key] = *value;
					});
				}
				value = keep ? std::next(value) : file.values.erase(value);
			}
			if (!values.empty()) {
				auto& target = translated.emplace_back(file);
				target.featureName = kTargetFeature;
				target.values = std::move(values);
			}
		}
		for (auto& file : translated)
			files.push_back(std::move(file));
	}

	struct FeatureRule
	{
		std::string_view featureName;
		std::span<const std::string_view> ignoredKeys;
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

	inline constexpr FeatureRule kRules[]{
		{ "LightLimitFix", kUpstreamLocalShadowKeys },
		{ "ExponentialHeightFog", kRetiredVolumetricFogKeys },
	};

	/** @brief Erases the top-level settings ignored for the named feature. */
	template <const auto& Rules = kRules>
	void EraseIgnoredSettings(std::string_view featureName, nlohmann::json& values)
	{
		for (const auto& rule : Rules) {
			if (rule.featureName != featureName)
				continue;
			for (const auto key : rule.ignoredKeys)
				values.erase(key);
		}
	}
}
