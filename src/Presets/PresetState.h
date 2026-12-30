#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Utils/StringUtils.h"

namespace PresetState
{
	inline constexpr std::uintmax_t kMaxDocumentBytes = 1024 * 1024;
	inline constexpr const char* kFeatureSettingsVersionKey = "featureSettingsVersion";
	inline constexpr int kFeatureSettingsVersion = 1;
	inline constexpr const char* kNormalizedFeatureNamesKey = "normalizedFeatureNames";
	inline constexpr const char* kBootPreferencesVersionKey = "bootPreferencesVersion";
	inline constexpr int kBootPreferencesVersion = 1;
	inline constexpr const char* kBaseSettingsCustomizationsKey = "baseSettingsCustomizations";
	/** @brief Set in the customization record until the first load of an imported document is saved. */
	inline constexpr const char* kImportingKey = "importing";
	inline constexpr const char* kBaselineOrderVersionKey = "baselineOrderVersion";
	inline constexpr int kBaselineOrderVersion = 1;
	/// Enabled packs only, lowest priority first, as upstream reads it.
	inline constexpr const char* kLoadOrderKey = "loadOrder";
	/// Every installed pack, so a disabled one keeps its slot. Older builds list only packs with Base Settings here.
	inline constexpr const char* kInstalledOrderKey = "baselinePackOrder";
	inline constexpr const char* kPreferredScenePacksKey = "preferredScenePackIds";
	inline constexpr const char* kScenePackOrderKey = "scenePackOrder";
	inline constexpr const char* kUnavailableChoicesKey = "unavailablePresetChoices";
	inline constexpr const char* kImportedLegacyPresetIds = "importedLegacyPresetIds";
	inline constexpr std::array kPrivateKeys{
		"featureSettingsVersion", "normalizedFeatureNames", "baseSettingsCustomizations",
		kImportedLegacyPresetIds, "removedLegacyPackIds", "disabledBaselinePackIds", "enabledScenePackIds",
		"disabledScenePackIds", kPreferredScenePacksKey, kScenePackOrderKey, kUnavailableChoicesKey, "automaticPresets", "lastSharedActivePackId", "lastSharedBaselinePackIds", "baseSettingsOrderCustomized", "baselinePackOrder", kBaselineOrderVersionKey
	};

	/** @brief Keeps parsed preset files, so a rescan only reads the ones whose size or modification time changed. */
	class DocumentCache
	{
	public:
		/** @param read Reads and parses the file; a failed read is retried on the next call. */
		std::optional<nlohmann::json> Read(const std::filesystem::path& path, auto read)
		{
			std::error_code error;
			const std::filesystem::directory_entry file(path, error);
			const auto modified = file.last_write_time(error);
			const auto size = error ? 0 : file.file_size(error);
			if (error)
				return read(path);
			const std::scoped_lock lock(mutex);
			auto& entry = entries[path.native()];
			if (!entry.document || entry.modified != modified || entry.size != size)
				entry = { modified, size, read(path) };
			return entry.document;
		}

	private:
		struct Entry
		{
			std::filesystem::file_time_type modified;
			std::uintmax_t size = 0;
			std::optional<nlohmann::json> document;
		};
		std::mutex mutex;
		std::unordered_map<std::filesystem::path::string_type, Entry> entries;
	};

	/** @brief Reads explicit boot preferences and drops copied defaults from legacy settings. */
	inline nlohmann::json NormalizeBootPreferences(const nlohmann::json& saved,
		const nlohmann::json& defaults, const nlohmann::json& presetState)
	{
		auto preferences = nlohmann::json::object();
		if (!saved.is_object() || !defaults.is_object())
			return preferences;
		const bool explicitPreferences = presetState.is_object() &&
		                                 presetState.value(kBootPreferencesVersionKey, nlohmann::json{}) == kBootPreferencesVersion;
		for (const auto& [feature, disabled] : saved.items()) {
			const auto fallback = defaults.find(feature);
			if (fallback != defaults.end() && disabled.is_boolean() &&
				(explicitPreferences || disabled != *fallback))
				preferences[feature] = disabled;
		}
		return preferences;
	}

	/** @brief Restores OS-only fields omitted by an upstream preset-state save. */
	inline nlohmann::json RestorePrivateState(nlohmann::json state, const nlohmann::json& saved)
	{
		if (!state.is_object())
			state = nlohmann::json::object();
		if (saved.is_object())
			for (const auto key : kPrivateKeys)
				if (!state.contains(key) && saved.contains(key))
					state[key] = saved.at(key);
		if (!state.contains("baselinePackIds")) {
			if (const auto previous = state.find("lastSharedBaselinePackIds"); previous != state.end() && previous->is_array())
				state["baselinePackIds"] = *previous;
		}
		return state;
	}

	/** @brief Whether this feature's fields are normalized edits instead of unmigrated legacy settings. */
	inline bool HasNormalizedFeatureEdits(const nlohmann::json& state, std::string_view featureName)
	{
		if (!state.is_object())
			return false;
		const auto version = state.find(kFeatureSettingsVersionKey);
		const auto names = state.find(kNormalizedFeatureNamesKey);
		return version != state.end() && version->is_number_integer() && *version == kFeatureSettingsVersion &&
		       names != state.end() && names->is_array() && std::ranges::any_of(*names, [&](const nlohmann::json& name) {
				   return name.is_string() && name.get_ref<const std::string&>() == featureName;
			   });
	}

	/** @brief Records a serialized feature without marking preserved inactive legacy roots as normalized. */
	inline void MarkNormalizedFeatureEdits(nlohmann::json& state, const std::string& featureName)
	{
		if (!state.is_object())
			state = nlohmann::json::object();
		const auto version = state.find(kFeatureSettingsVersionKey);
		const bool currentVersion = version != state.end() && version->is_number_integer() && *version == kFeatureSettingsVersion;
		auto& names = state[kNormalizedFeatureNamesKey];
		if (!currentVersion || !names.is_array())
			names = nlohmann::json::array();
		if (std::ranges::find(names, nlohmann::json(featureName)) == names.end())
			names.push_back(featureName);
		state[kFeatureSettingsVersionKey] = kFeatureSettingsVersion;
	}

	/** @brief Resolves the first existing payload without falling through malformed primary files. */
	inline std::filesystem::path FindFirstExistingPayload(std::span<const std::filesystem::path> roots, const std::filesystem::path& relative)
	{
		const auto normalized = relative.lexically_normal();
		if (normalized.empty() || normalized.has_root_path() || *normalized.begin() == "..")
			return {};
		for (const auto& root : roots) {
			const auto path = root / normalized;
			std::error_code error;
			if (std::filesystem::exists(path, error) || error)
				return path;
		}
		return {};
	}

	/** @brief Whether an identifier names one visible preset folder. */
	inline bool IsPackId(std::string_view id)
	{
		if (!Util::IsSinglePathComponent(id) || id.front() == '_' || id.front() == '.' ||
			id.back() == '.' || id.back() == ' ' || id.find_first_of("*?\"<>|") != std::string_view::npos ||
			std::ranges::any_of(id, [](unsigned char value) { return value < 32 || value == 127; }))
			return false;
		const auto stem = Util::ToLowerAscii(id.substr(0, id.find('.')));
		if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "conin$" || stem == "conout$")
			return false;
		return !(stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem.back() >= '1' && stem.back() <= '9');
	}

	/** @brief Accepts a visible pack name or an opaque provider selection without path traversal. */
	inline bool IsCatalogId(std::string_view id)
	{
		if (id.empty() || IsPackId(id))
			return true;
		const auto separator = id.find(':');
		return separator != std::string_view::npos && separator > 0 && separator + 1 < id.size() &&
		       id.find(':', separator + 1) == std::string_view::npos &&
		       IsPackId(id.substr(0, separator)) && IsPackId(id.substr(separator + 1));
	}

	/** @brief Preserves unknown state while normalizing the active pack and ordered Baselines. */
	inline nlohmann::json Normalize(const nlohmann::json& state, bool (*validActiveId)(std::string_view) = IsCatalogId)
	{
		auto result = state.is_object() ? state : nlohmann::json::object();
		result.erase("knownScenePackIds");
		result.erase("knownBaselinePackIds");
		const auto active = result.find("activePackId");
		if (active == result.end() || !active->is_string() || !validActiveId(active->get_ref<const std::string&>()))
			result["activePackId"] = "";
		std::vector<std::string> ids;
		if (const auto baselines = result.find("baselinePackIds"); baselines != result.end() && baselines->is_array())
			for (const auto& id : *baselines)
				if (id.is_string() && IsPackId(id.get_ref<const std::string&>()) &&
					std::ranges::find(ids, id.get_ref<const std::string&>()) == ids.end())
					ids.push_back(id.get<std::string>());
		result["baselinePackIds"] = std::move(ids);
		return result;
	}

	/** @brief Reads distinct valid pack identifiers from a preference array. */
	inline std::vector<std::string> ReadIds(const nlohmann::json& state, const char* key)
	{
		std::vector<std::string> result;
		const auto values = state.find(key);
		if (values != state.end() && values->is_array())
			for (const auto& value : *values)
				if (value.is_string() && IsCatalogId(value.get_ref<const std::string&>()) && !value.get_ref<const std::string&>().empty() &&
					std::ranges::find(result, value.get_ref<const std::string&>()) == result.end())
					result.push_back(value.get<std::string>());
		return result;
	}

	/** @brief Records an explicit disabled choice without duplicate preference entries. */
	inline void SetDisabled(nlohmann::json& state, const char* key, const std::string& id, bool disabled)
	{
		auto ids = ReadIds(state, key);
		std::erase(ids, id);
		if (disabled)
			ids.push_back(id);
		state[key] = std::move(ids);
	}

	/** @brief Imports the scene packs Community Shaders enabled; it does not know the disabled list, so they may still be on it. */
	inline std::vector<std::string> ReconcileSharedScenes(nlohmann::json& state)
	{
		const auto active = state.at("activePackId").get<std::string>();
		auto enabled = ReadIds(state, "enabledScenePackIds");
		if (!state.contains("enabledScenePackIds") || state.value("lastSharedActivePackId", nlohmann::json(active)) != active) {
			// Builds that write a load order also list every pack they stack beside the active one.
			if (!state.contains(kLoadOrderKey) || !std::ranges::contains(enabled, active))
				enabled = active.empty() ? std::vector<std::string>{} : std::vector{ active };
		}
		for (const auto& id : enabled)
			SetDisabled(state, "disabledScenePackIds", id, false);
		return enabled;
	}

	/** @brief Imports Base Settings changes saved by Community Shaders. */
	inline void ReconcileSharedBaselines(nlohmann::json& state, std::span<const std::string> previous, std::span<const std::string> current)
	{
		const auto shared = state.find("lastSharedBaselinePackIds");
		if (shared == state.end() || !shared->is_array())
			return;
		// CS drops unavailable packs on discovery but records Remove Baseline in defaultPacksSeen.
		const auto seen = ReadIds(state, "defaultPacksSeen");
		const auto scenes = ReadIds(state, "enabledScenePackIds");
		for (const auto& id : previous)
			if (!std::ranges::contains(current, id) && (std::ranges::contains(seen, id) || std::ranges::contains(scenes, id)))
				SetDisabled(state, "disabledBaselinePackIds", id, true);
		for (const auto& id : current)
			if (!std::ranges::contains(previous, id))
				SetDisabled(state, "disabledBaselinePackIds", id, false);
	}

	/** @brief Enables overlapping Base Settings in application order unless explicitly disabled. */
	inline nlohmann::json DiscoverBaselines(const nlohmann::json& state, std::span<const std::string> discovered, bool automatic = true)
	{
		auto result = Normalize(state);
		const auto disabled = ReadIds(result, "disabledBaselinePackIds");
		const auto previous = ReadIds(result, "baselinePackIds");
		std::vector<std::string> enabled;
		const bool customized = result.value("baseSettingsOrderCustomized", nlohmann::json(false)) == true;
		if (customized)
			for (const auto& id : previous)
				if (std::ranges::find(discovered, id) != discovered.end() && std::ranges::find(disabled, id) == disabled.end())
					enabled.push_back(id);
		for (const auto& id : discovered)
			if ((automatic || std::ranges::find(previous, id) != previous.end()) && IsPackId(id) &&
				std::ranges::find(disabled, id) == disabled.end() && std::ranges::find(enabled, id) == enabled.end())
				enabled.push_back(id);
		result["baselinePackIds"] = std::move(enabled);
		return result;
	}

	/** @brief Orders enabled presets without discarding selections whose files are temporarily absent. */
	inline std::vector<std::string> OrderEnabledPacks(std::span<const std::string> order, std::span<const std::string> enabled)
	{
		std::vector<std::string> result;
		for (const auto& id : order)
			if (std::ranges::find(enabled, id) != enabled.end())
				result.push_back(id);
		for (const auto& id : enabled)
			if (std::ranges::find(result, id) == result.end())
				result.push_back(id);
		return result;
	}

	/** @brief Reorders a subset of installed presets within its existing priority slots. */
	inline void ApplySubsetOrder(std::span<std::string> installed, std::span<const std::string> subset)
	{
		auto next = subset.begin();
		for (auto& id : installed)
			if (std::ranges::find(subset, id) != subset.end())
				id = *next++;
	}

	/** @brief Keeps disabled presets in their priority slots while accepting upstream changes to enabled order. */
	inline std::vector<std::string> RetainLoadOrder(std::span<const std::string> previous, std::span<const std::string> enabled,
		std::span<const std::string> discovered)
	{
		std::vector<std::string> result;
		for (const auto source : { previous, discovered })
			for (const auto& id : source)
				if (std::ranges::find(discovered, id) != discovered.end() && std::ranges::find(result, id) == result.end())
					result.push_back(id);
		std::vector<std::string> active;
		for (const auto& id : enabled)
			if (std::ranges::find(result, id) != result.end())
				active.push_back(id);
		ApplySubsetOrder(result, active);
		return result;
	}

	/** @brief Reads the load order, lowest priority first, converting states saved before scene packs shared it. */
	inline std::vector<std::string> ReadLoadOrder(const nlohmann::json& state)
	{
		const bool shared = state.contains(kLoadOrderKey) && state.at(kLoadOrderKey).is_array();
		const auto enabled = ReadIds(state, shared ? kLoadOrderKey : "baselinePackIds");
		const auto installed = ReadIds(state, kInstalledOrderKey);
		auto known = installed;
		known.insert(known.end(), enabled.begin(), enabled.end());
		auto order = RetainLoadOrder(installed, enabled, known);
		if (shared)
			return order;
		// Older states list Base Settings last-wins but scene packs first-wins, so a scene-only pack goes below every scene pack listed before it.
		std::vector<std::string> scenes;
		for (const auto key : { kScenePackOrderKey, kPreferredScenePacksKey, "enabledScenePackIds" })
			for (const auto& id : ReadIds(state, key))
				if (std::ranges::find(scenes, id) == scenes.end())
					scenes.push_back(id);
		auto lowest = order.end();
		for (const auto& id : scenes) {
			const auto found = std::ranges::find(order, id);
			lowest = found == order.end() ? order.insert(lowest, id) : std::min(lowest, found);
		}
		return order;
	}

	/** @brief Blends linear progress toward the upstream smootherstep transition. */
	inline float Ease(float progress, float weight)
	{
		progress = std::clamp(progress, 0.0f, 1.0f);
		const auto smooth = progress * progress * progress * (progress * (progress * 6.0f - 15.0f) + 10.0f);
		return std::lerp(progress, smooth, std::clamp(weight, 0.0f, 1.0f));
	}

	struct BlendedPeriods
	{
		std::array<float, 6> starts;
		float blendHours;
	};

	/** @brief Fits transition windows inside their periods and applies the upstream boundary shifts. */
	inline BlendedPeriods BlendPeriodBoundaries(std::array<float, 6> boundaries, float blendHours)
	{
		constexpr std::array offsets{ 0.5f, 0.0f, -0.5f, 0.5f, 0.0f, -0.5f };
		for (size_t index = 0; index < boundaries.size(); ++index) {
			const auto next = (index + 1) % boundaries.size();
			const float end = next ? boundaries[next] : boundaries.front() + 24.0f;
			const float needed = 1.0f + offsets[index] - offsets[next];
			if (needed > 0.0f)
				blendHours = std::min(blendHours, (end - boundaries[index]) / needed);
		}
		for (size_t index = 0; index < boundaries.size(); ++index) boundaries[index] += offsets[index] * blendHours;
		return { boundaries, blendHours };
	}

	/** @brief Computes six period weights from climate boundaries, blend width and game hour. */
	inline std::array<float, 6> BlendPeriods(std::array<float, 6> boundaries, float blendHours, float ease, float hour)
	{
		const auto blended = BlendPeriodBoundaries(boundaries, blendHours);
		boundaries = blended.starts;
		blendHours = blended.blendHours;
		hour -= blendHours * 0.5f;
		if (hour < 0.0f)
			hour += 24.0f;
		std::array<float, 6> factors{};
		for (size_t index = 0; index < boundaries.size(); ++index) {
			const auto next = (index + 1) % boundaries.size();
			const float end = next ? boundaries[next] : boundaries.front() + 24.0f;
			const float current = end > 24.0f && hour < boundaries[index] ? hour + 24.0f : hour;
			if (current < boundaries[index] || current >= end)
				continue;
			const float toEnd = end - current;
			factors[index] = toEnd >= blendHours ? 1.0f : Ease(toEnd / blendHours, ease);
			factors[next] = 1.0f - factors[index];
			return factors;
		}
		factors[2] = 1.0f;
		return factors;
	}
}
