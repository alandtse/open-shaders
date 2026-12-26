#pragma once

#include "Presets/PresetState.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace UserSettingsUpdates
{
	using nlohmann::json;
	inline constexpr auto kRevisionKey = "OpenShadersSettingsRevision";

	struct Context
	{
		const json& bootDefaults;
		const json& presetBoot;
		const json& sources;
		const json& customizations;
		std::vector<std::string> manualBootFeatures{};
		std::span<const std::string> baselinePackIds{};
	};

	/** @brief Reads the file revision, treating unmarked imports as revision zero. */
	inline unsigned Revision(const json& settings)
	{
		const auto entry = settings.find(kRevisionKey);
		if (entry == settings.end())
			return 0;
		const auto value = entry->is_string() ? entry->get<std::string>() : entry->dump();
		unsigned revision = 0;
		const auto end = value.data() + value.size();
		const auto result = std::from_chars(value.data(), end, revision);
		if (result.ec != std::errc{} || result.ptr != end)
			throw std::invalid_argument("Invalid OpenShadersSettingsRevision");
		return revision;
	}

	/** @brief Aligns boot preferences and active preset overrides with the shipped shader cache. */
	inline void EnableAtBoot(json& settings, const Context& context)
	{
		constexpr auto boot = "Disable at Boot";
		auto custom = context.customizations;
		bool overridesPreset = false;
		for (const auto& [name, disabled] : context.bootDefaults.items()) {
			if (name == "HorizonFix" || std::ranges::contains(context.manualBootFeatures, name))
				continue;
			const auto path = json::json_pointer{} / boot / name;
			if (disabled == true || settings.contains(path))
				settings[path] = false;
			const auto edit = json::json_pointer("/edits") / boot / name;
			if (custom.contains(edit))
				custom[edit] = false;
			if (context.presetBoot.value(name, false)) {
				overridesPreset = true;
				// Reconciliation drops edits unless the active owner and its sources match.
				custom["active"][boot][name] = true;
				custom["sources"][path.to_string()] = context.sources.at(path.to_string());
				custom[edit] = false;
			}
		}
		if (overridesPreset || custom != context.customizations)
			settings["Presets"][PresetState::kBaseSettingsCustomizationsKey] = std::move(custom);
	}

	/** @brief Switches off the Physical Particles menu toggle, including saved preset overrides. */
	inline void DisablePhysicalParticles(json& settings, const Context& context)
	{
		const json::json_pointer path("/Screen Space Physical Particles/Enabled");
		if (settings.contains(path))
			settings[path] = false;

		const auto key = json::json_pointer("/Presets") / PresetState::kBaseSettingsCustomizationsKey;
		const auto& custom = settings.contains(key) ? settings.at(key) : context.customizations;
		const auto edit = json::json_pointer("/edits") / path;
		const auto suppliers = context.sources.find(path.to_string());
		bool presetEnabled = false;
		if (suppliers != context.sources.end()) {
			for (const auto& id : context.baselinePackIds)
				if (suppliers->contains(id))
					presetEnabled = suppliers->at(id) == true;
		}
		if (!presetEnabled && !custom.contains(edit))
			return;
		if (!settings.contains(key))
			settings[key] = custom;
		if (presetEnabled) {
			settings[key]["active"][path] = true;
			settings[key]["sources"][path.to_string()] = *suppliers;
		}
		settings[key / edit] = false;
	}

	// Append only: the file revision counts completed updates.
	inline constexpr std::array kUpdates{ &EnableAtBoot, &DisablePhysicalParticles };
	inline constexpr auto kCurrentRevision = kUpdates.size();

	/** @brief Applies missing updates in order to the complete user document. */
	inline bool Apply(json& settings, const Context& context)
	{
		const auto revision = Revision(settings);
		if (revision >= kCurrentRevision)
			return false;
		for (auto i = revision; i < kCurrentRevision; ++i)
			kUpdates[i](settings, context);
		if (revision == 0) {
			auto& presets = settings["Presets"];
			if (!presets.is_object())
				presets = json::object();
			auto& record = presets[PresetState::kBaseSettingsCustomizationsKey];
			if (!record.is_object())
				record = context.customizations;
			record[PresetState::kImportingKey] = true;
		}
		settings[kRevisionKey] = std::to_string(kCurrentRevision);
		return true;
	}
}
