#pragma once

#include "Presets/PresetState.h"
#include "Utils/SettingsPatch.h"

#include <algorithm>
#include <span>

namespace BaseSettingsCustomization
{
	/** @brief Records installed suppliers at object leaves, treating arrays as complete settings. */
	inline void AddSource(json& sources, const std::string& provider, const json& values, const json::json_pointer& path = json::json_pointer{})
	{
		if (values.is_object()) {
			for (const auto& [key, value] : values.items())
				if (!key.starts_with('_') || (!path.empty() && !path.parent_pointer().empty()))
					AddSource(sources, provider, value, path / key);
		} else if (!path.empty())
			sources[path.to_string()][provider] = values;
	}

	/**
	 * @brief Keeps a supplier on record for the features whose files cannot be read, without replacing values it did supply
	 * @param features Names of the features to keep
	 * @param active Receives the kept settings the supplier owned; null while it is disabled
	 */
	inline void KeepSupplier(json& sources, const json& previous, const std::string& provider, std::span<const std::string> features, json* active)
	{
		const auto recorded = previous.value("sources", json::object());
		json owned = json::object();
		for (const auto& [path, providers] : recorded.items()) {
			const bool kept = std::ranges::any_of(features, [&](const auto& feature) {
				return path.starts_with((json::json_pointer{} / feature).to_string() + "/");
			});
			if (!kept || !providers.contains(provider) || (sources.contains(path) && sources.at(path).contains(provider)))
				continue;
			sources[path][provider] = providers.at(provider);
			owned[json::json_pointer(path)] = true;
		}
		if (active) {
			owned = Util::Settings::SelectSettings(previous.value("active", json::object()), owned);
			owned.update(*active, true);
			*active = std::move(owned);
		}
	}

	struct Reconciled
	{
		json state;
		json removed = json::object();
	};

	/** @brief Invalidates changed suppliers and settings without any remaining enabled owner. */
	inline Reconciled Reconcile(const json& previous, const json& sources, const json& active, bool importing = false)
	{
		Reconciled result{ { { "sources", sources }, { "active", active }, { "edits", json::object() } } };
		const auto oldSources = previous.value("sources", json::object());
		const auto oldActive = previous.value("active", json::object());
		const auto oldEdits = previous.value("edits", json::object());
		const auto remove = [&](const std::string& path) {
			const json::json_pointer pointer(path);
			if (oldActive.contains(pointer) || oldEdits.contains(pointer))
				result.removed[pointer] = true;
		};
		for (const auto& [path, providers] : oldSources.items())
			if (!sources.contains(path) || sources.at(path) != providers)
				remove(path);
		for (const auto& [path, providers] : sources.items())
			if (!oldSources.contains(path) && previous.contains("sources"))
				remove(path);
		json owned = json::object();
		AddSource(owned, "active", oldActive);
		for (const auto& [path, _] : owned.items())
			if (!active.contains(json::json_pointer(path)))
				remove(path);
		// Newly covered values in a shared import still belong to Community Shaders.
		if (!importing && !previous.value(PresetState::kImportingKey, false)) {
			owned.clear();
			AddSource(owned, "active", active);
			for (const auto& [path, _] : owned.items()) {
				const json::json_pointer pointer(path);
				if (!oldActive.contains(pointer))
					result.removed[pointer] = true;
			}
		}
		auto edits = Util::Settings::SelectSettings(oldEdits, active);
		Util::Settings::RestoreSettings(edits, json::object(), result.removed);
		result.state["edits"] = std::move(edits);
		return result;
	}

	/** @brief Separates ordinary saved values from explicit customizations above enabled presets. */
	inline json UserLayer(json settings, const json& state)
	{
		Util::Settings::RestoreSettings(settings, json::object(), state.value("active", json::object()));
		Util::Settings::MergeSettings(settings, state.value("edits", json::object()));
		return settings;
	}

	/**
	 * @brief Captures only post-application edits, removing customizations reset to their preset value
	 * @param base The values in force below the customizations; an unreadable preset is on record but not in force
	 */
	inline json SaveEdits(json state, const json& current, const json& applied, const json& base)
	{
		const auto active = state.value("active", json::object());
		auto edits = Util::Settings::SelectSettings(state.value("edits", json::object()), active);
		const auto pending = Util::Settings::SelectSettings(Util::Settings::BuildUserOverride(current, applied), active);
		Util::Settings::RestoreSettings(edits, Util::Settings::SelectSettings(Util::Settings::BuildSettingsDelta(current, base), pending), pending);
		state["edits"] = std::move(edits);
		return state;
	}
}
