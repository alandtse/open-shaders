#pragma once

#include "PresetState.h"

#include <map>
#include <set>

namespace PresetActivation
{
	using Footprint = std::map<std::string, nlohmann::json>;
	inline constexpr const char* kDefaultAlternative = "exclusive/default-pack";
	inline constexpr const char* kPipelineKey = "pipeline";

	struct Candidate
	{
		std::string id;
		Footprint settings;
		/// Automatic activation leaves the pack off unless it is already enabled.
		bool automaticAllowed = true;
	};

	struct Selection
	{
		std::vector<std::string> enabled;
		std::map<std::string, std::vector<std::string>> blocked;
	};

	/** @brief Whether a pack id names one of the shipped default packs. */
	inline bool IsDefaultPackId(std::string_view id)
	{
		/// Shipped packs that enable Beta features, so automatic activation never picks one the user has not enabled.
		constexpr std::array<std::string_view, 2> kDefaultPackIds = { "Default Physical Sky", "Default Post Processing" };
		return std::ranges::contains(kDefaultPackIds, id);
	}

	/** @brief Adds Baselines from active scenes while preserving separate opt-in for shipped defaults. */
	inline void EnableSceneBaselines(std::vector<std::string>& baselines, std::span<const std::string> scenes,
		std::span<const std::string> disabled, auto hasBaseline)
	{
		for (const auto& id : scenes)
			if (!IsDefaultPackId(id) && !std::ranges::contains(baselines, id) && !std::ranges::contains(disabled, id) && hasBaseline(id))
				baselines.push_back(id);
	}

	/** @brief Whether scene, record or exclusive payloads conflict, independent of Base Settings priority. */
	inline bool Conflicts(const Footprint& first, const Footprint& second)
	{
		for (const auto& [key, value] : first)
			if (const auto other = second.find(key); !key.starts_with("base/") && other != second.end() && (key.starts_with("exclusive/") || value != other->second))
				return true;
		return false;
	}

	/** @brief Claims a pipeline only for packs that supply it. */
	inline void MarkPipeline(Footprint& footprint, bool usesEffects11, bool hasPostProcessing)
	{
		if (usesEffects11 || hasPostProcessing)
			footprint[kPipelineKey] = usesEffects11 ? "E11" : "CS";
	}

	/** @brief Upgrades the old automatic Base Settings order separately from each new group. */
	inline void PrioritizePipelineBaselines(nlohmann::json& state, std::span<std::string> order, std::span<const std::string> previous,
		std::span<const std::string> enabled, bool automatic, auto hasPipeline)
	{
		const bool first = state.emplace(PresetState::kBaselineOrderVersionKey, PresetState::kBaselineOrderVersion).second;
		if (!automatic)
			return;
		const bool migrate = first && state.contains("baselinePackOrder") && state.value("baseSettingsOrderCustomized", nlohmann::json(false)) == false;
		std::vector<std::string> legacy;
		std::vector<std::string> added;
		for (const auto& id : order) {
			if (IsDefaultPackId(id))
				continue;
			if (!std::ranges::contains(previous, id))
				added.push_back(id);
			else if (migrate && std::ranges::contains(enabled, id))
				legacy.push_back(id);
		}
		const auto prioritize = [&](auto& group) {
			if (group.size() > 1) {
				std::ranges::stable_partition(group, [&](const auto& id) { return !hasPipeline(id); });
				PresetState::ApplyBaselineSubsetOrder(order, group);
			}
		};
		prioritize(legacy);
		prioritize(added);
	}

	/** @brief Combines enabled pack defaults before applying the active pack's saved handoffs. */
	inline nlohmann::json ResolveSceneControl(std::span<const std::string> enabled, const std::string& activePackId,
		const nlohmann::json& sceneControlOverrides, auto readDefaults)
	{
		auto sceneControl = nlohmann::json::object();
		for (const auto& id : enabled)
			if (const auto defaults = readDefaults(id); defaults.is_object())
				sceneControl.update(defaults);
		// The pack's choices are its defaults; the user's own win.
		if (const auto overrides = sceneControlOverrides.find(activePackId); overrides != sceneControlOverrides.end())
			sceneControl.update(*overrides);
		return sceneControl;
	}

	/** @brief Marks a shipped default pack as an alternative to the others, so only one of them is composed. */
	inline void MarkDefaultAlternative(Footprint& footprint, const std::string& id)
	{
		footprint[kDefaultAlternative] = id;
	}

	/** @brief Gives the most recently confirmed conflict winner first choice on subsequent startups. */
	inline void RecordConflictChoice(nlohmann::json& state, const std::string& id)
	{
		const auto key = state.contains(PresetState::kScenePackOrderKey) ? PresetState::kScenePackOrderKey : PresetState::kPreferredScenePacksKey;
		auto preferred = PresetState::ReadIds(state, key);
		std::erase(preferred, id);
		preferred.insert(preferred.begin(), id);
		state[key] = std::move(preferred);
	}

	/** @brief Drops manual enable and disable choices when their pack is uninstalled. */
	inline void RetainInstalledChoices(nlohmann::json& state, auto isMissing)
	{
		for (const auto key : { PresetState::kScenePackOrderKey, PresetState::kPreferredScenePacksKey, "disabledScenePackIds", "disabledBaselinePackIds" }) {
			if (const auto stored = state.find(key); stored != state.end()) {
				auto ids = PresetState::ReadIds(state, key);
				std::erase_if(ids, isMissing);
				*stored = std::move(ids);
			}
		}
	}

	/** @brief Places newly installed scenes ahead of prior choices, preserving the current selection on upgrade. */
	inline std::vector<std::string> UpdateScenePackOrder(nlohmann::json& state, const std::map<std::string, Footprint>& installed,
		std::span<const std::string> enabled, bool automatic)
	{
		const auto stored = state.find(PresetState::kScenePackOrderKey);
		const bool migrating = stored == state.end() || !stored->is_array();
		auto order = PresetState::ReadIds(state, migrating ? PresetState::kPreferredScenePacksKey : PresetState::kScenePackOrderKey);
		if (migrating)
			for (const auto& id : enabled)
				if (installed.contains(id) && !std::ranges::contains(order, id))
					order.push_back(id);
		std::vector<std::string> added;
		for (const auto& [id, _] : installed)
			if (!std::ranges::contains(order, id))
				added.push_back(id);
		if (automatic && added.size() > 1)
			std::ranges::stable_partition(added, [&](const auto& id) { return installed.at(id).contains(kPipelineKey); });
		order.insert(migrating ? order.end() : order.begin(), added.begin(), added.end());
		state[PresetState::kScenePackOrderKey] = order;
		state.erase(PresetState::kPreferredScenePacksKey);
		return order;
	}

	/** @brief Restores returning choices to their slots and holds absent choices until the next startup. */
	inline void ReconcileUnavailableChoices(nlohmann::json& unavailable, const char* key, std::vector<std::string>& choices,
		auto isMissing, bool startup)
	{
		if (const auto slots = unavailable.find(key); slots != unavailable.end() && slots->is_array()) {
			for (size_t i = 0; i < slots->size(); ++i) {
				const auto& item = (*slots)[i];
				if (const auto* id = item.get_ptr<const std::string*>(); id && !id->empty() && PresetState::IsCatalogId(*id) && !std::ranges::contains(choices, *id))
					choices.insert(choices.begin() + std::min(i, choices.size()), *id);
			}
		}
		unavailable.erase(key);
		if (!startup)
			for (size_t i = 0; i < choices.size(); ++i)
				if (isMissing(choices[i]))
					unavailable[key][i] = choices[i];
		std::erase_if(choices, isMissing);
	}

	/** @brief Resolves installed presets using confirmed conflict choices and stable automatic defaults. */
	inline Selection Select(std::vector<Candidate> candidates, std::span<const std::string> enabled,
		std::span<const std::string> disabled, bool automatic, std::span<const std::string> preferred = {},
		std::span<const std::string> returning = {})
	{
		Selection result;
		std::vector<const Candidate*> accepted;
		const auto consider = [&](const Candidate& candidate) {
			if (std::ranges::find(disabled, candidate.id) != disabled.end())
				return;
			if (automatic && (!candidate.automaticAllowed || candidate.settings.contains(kDefaultAlternative)) && !std::ranges::contains(enabled, candidate.id))
				return;
			std::vector<std::string> conflicts;
			for (const auto* other : accepted)
				if (Conflicts(candidate.settings, other->settings))
					conflicts.push_back(other->id);
			if (conflicts.empty()) {
				accepted.push_back(&candidate);
				result.enabled.push_back(candidate.id);
			} else {
				result.blocked.emplace(candidate.id, std::move(conflicts));
			}
		};
		if (automatic)
			std::ranges::sort(candidates, {}, &Candidate::id);
		auto order = automatic ? preferred : enabled;
		std::vector<std::string> manualOrder;
		if (!automatic && !returning.empty()) {
			manualOrder.assign(enabled.begin(), enabled.end());
			std::ranges::stable_partition(manualOrder, [&](const auto& id) { return !std::ranges::contains(returning, id); });
			order = manualOrder;
		}
		for (const auto& id : order)
			if (const auto it = std::ranges::find(candidates, id, &Candidate::id); it != candidates.end())
				consider(*it);
		if (automatic) {
			for (const auto& candidate : candidates)
				if (std::ranges::find(preferred, candidate.id) == preferred.end())
					consider(candidate);
		} else if (!manualOrder.empty()) {
			std::ranges::sort(result.enabled, {}, [&](const auto& id) { return std::ranges::find(enabled, id); });
		}
		return result;
	}

	/** @brief Blocked packs that were enabled until now or are newly installed, so a standing conflict is reported once. */
	inline std::vector<std::string> FindNewlyBlocked(const Selection& selection, std::span<const std::string> previouslyEnabled,
		std::span<const std::string> previousOrder)
	{
		std::vector<std::string> result;
		for (const auto& [id, _] : selection.blocked)
			if (std::ranges::contains(previouslyEnabled, id) || !std::ranges::contains(previousOrder, id))
				result.push_back(id);
		return result;
	}
}
