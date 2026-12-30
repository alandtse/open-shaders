#pragma once

#include "PresetState.h"

#include <map>
#include <ranges>
#include <string>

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

	/** @brief Whether two packs cannot be enabled together: both replace the same payload, or they need different pipelines. */
	inline bool ExcludesEachOther(const Footprint& first, const Footprint& second)
	{
		constexpr std::string_view exclusive = "exclusive/";
		for (auto it = first.lower_bound(std::string(exclusive)); it != first.end() && it->first.starts_with(exclusive); ++it)
			if (second.contains(it->first))
				return true;
		const auto own = first.find(kPipelineKey);
		const auto other = second.find(kPipelineKey);
		return own != first.end() && other != second.end() && own->second != other->second;
	}

	/** @brief The scene and record addresses both set to different values; Base Settings and exclusive payloads are left out. */
	inline auto ConflictingAddresses(const Footprint& first, const Footprint& second)
	{
		return first | std::views::filter([&second](const auto& entry) {
			const auto other = second.find(entry.first);
			return !entry.first.starts_with("base/") && !entry.first.starts_with("exclusive/") && entry.first != kPipelineKey &&
			       other != second.end() && entry.second != other->second;
		}) | std::views::keys;
	}

	/** @brief The packs with an enabled layer, in load order. */
	inline std::vector<std::string> EnabledOrder(std::span<const std::string> loadOrder, std::span<const std::string> baselines, std::span<const std::string> scenes)
	{
		std::vector<std::string> enabled(baselines.begin(), baselines.end());
		enabled.insert(enabled.end(), scenes.begin(), scenes.end());
		return PresetState::OrderEnabledPacks(loadOrder, enabled);
	}

	/** @brief The slot of the nearest pack in that direction that canPass accepts, or null when there is none. */
	inline std::optional<size_t> FindMoveTarget(std::span<const std::string> loadOrder, const std::string& id, bool raise, auto canPass)
	{
		const auto found = std::ranges::find(loadOrder, id);
		if (found == loadOrder.end())
			return std::nullopt;
		if (raise) {
			const auto target = std::find_if(std::next(found), loadOrder.end(), canPass);
			return target == loadOrder.end() ? std::nullopt : std::optional<size_t>(target - loadOrder.begin());
		}
		const auto target = std::find_if(std::make_reverse_iterator(found), loadOrder.rend(), canPass);
		return target == loadOrder.rend() ? std::nullopt : std::optional<size_t>(loadOrder.rend() - target - 1);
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
				PresetState::ApplySubsetOrder(order, group);
			}
		};
		prioritize(legacy);
		prioritize(added);
	}

	/** @brief Combines enabled pack defaults, in load order so a later pack wins, before applying the active pack's saved handoffs. */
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

	/** @brief Keeps packs off that builds without one load order left out because they conflicted with an enabled pack. */
	inline void RetainBlockedChoices(nlohmann::json& state, const std::map<std::string, Footprint>& installed, std::span<const std::string> enabled)
	{
		// Without either order there is no record of which packs had been left out.
		const bool unranked = !state.contains(PresetState::kLoadOrderKey) && !state.contains(PresetState::kScenePackOrderKey);
		const auto ranked = PresetState::ReadIds(state, PresetState::kScenePackOrderKey);
		const auto preferred = PresetState::ReadIds(state, PresetState::kPreferredScenePacksKey);
		for (const auto& [id, footprint] : installed) {
			if (std::ranges::contains(enabled, id) || !(unranked || std::ranges::contains(ranked, id) || std::ranges::contains(preferred, id)))
				continue;
			if (std::ranges::any_of(enabled, [&](const auto& other) {
					const auto found = installed.find(other);
					return found != installed.end() && (ExcludesEachOther(footprint, found->second) || !ConflictingAddresses(footprint, found->second).empty());
				}))
				PresetState::SetDisabled(state, "disabledScenePackIds", id, true);
		}
		state.erase(PresetState::kScenePackOrderKey);
		state.erase(PresetState::kPreferredScenePacksKey);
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

	/** @brief The packs to enable, highest priority first: only one of several that cannot be enabled together, the rest stack.
	 *  @param known Packs installed before this discovery, which never replace an enabled one by themselves. */
	inline std::vector<std::string> Select(std::span<const Candidate> candidates, std::span<const std::string> enabled,
		std::span<const std::string> disabled, bool automatic, std::span<const std::string> loadOrder, std::span<const std::string> returning = {},
		std::span<const std::string> known = {})
	{
		std::vector<std::string> order(loadOrder.rbegin(), loadOrder.rend());
		if (!automatic)
			std::ranges::stable_partition(order, [&](const auto& id) { return !std::ranges::contains(returning, id); });
		std::vector<const Candidate*> accepted;
		const auto excludesAccepted = [&](const Candidate& candidate) {
			return std::ranges::any_of(accepted, [&](const auto* other) { return ExcludesEachOther(candidate.settings, other->settings); });
		};
		const auto isReplaced = [&](const Candidate& candidate) {
			return !std::ranges::contains(enabled, candidate.id) && std::ranges::contains(known, candidate.id) &&
			       std::ranges::any_of(candidates, [&](const auto& other) {
					   return std::ranges::contains(enabled, other.id) && !std::ranges::contains(disabled, other.id) &&
					          ExcludesEachOther(candidate.settings, other.settings) && !excludesAccepted(other);
				   });
		};
		std::vector<std::string> result;
		for (const auto& id : order) {
			const auto candidate = std::ranges::find(candidates, id, &Candidate::id);
			if (candidate == candidates.end() || std::ranges::contains(disabled, id))
				continue;
			if (!std::ranges::contains(enabled, id) && (!automatic || !candidate->automaticAllowed || candidate->settings.contains(kDefaultAlternative)))
				continue;
			if (isReplaced(*candidate) || excludesAccepted(*candidate))
				continue;
			accepted.push_back(&*candidate);
			result.push_back(id);
		}
		return result;
	}
}
