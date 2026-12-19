#include "SceneSettingsManager.h"

#include "Globals.h"
#include "SceneSettingsContextRules.h"
#include "SceneSettingsInternal.h"
#include "SceneSettingsLocationTargets.h"

#include <algorithm>
#include <array>
#include <map>
#include <ranges>
#include <set>
#include <tuple>
#include <unordered_set>

using namespace SceneSettingsInternal;
using namespace SceneSettingsLocationTargets;
using namespace SceneSettingsContextRules;

namespace
{
	/** @brief Visits the contexts of the saved set a scene resolves: the flat one, or one per period. */
	template <class Visit>
	void ForEachActiveSetContext(SceneSettingsManager::SceneContextId context, bool timeOfDayEnabled, Visit&& visit)
	{
		if (!timeOfDayEnabled) {
			context.period = SceneSettingsManager::TimeOfDayPeriod::Count;
			visit(context);
			return;
		}
		for (const auto period : SceneSettingsManager::kPeriods) {
			context.period = period;
			visit(context);
		}
	}

	/** @brief Suffixes a scene name with its period; the flat set keeps the bare name. */
	std::string AppendPeriodName(std::string name, SceneSettingsManager::TimeOfDayPeriod period)
	{
		if (period == SceneSettingsManager::TimeOfDayPeriod::Count)
			return name;
		return std::format("{} / {}", name, GetCopyPeriodName(period));
	}

	SceneSettingsManager::SceneContextId CopySourceForDestination(SceneSettingsManager::SceneContextId source,
		const SceneSettingsManager::SceneContextId& destination, bool allSourcePeriods)
	{
		if (allSourcePeriods)
			source.period = destination.period;
		return source;
	}

	/** @brief Compatible candidates, total and per feature; removals carry nothing over, so they do not count. */
	template <class Candidates>
	std::pair<size_t, std::map<std::string, size_t>> CountCompatible(const Candidates& candidates)
	{
		std::pair<size_t, std::map<std::string, size_t>> counts;
		for (const auto& candidate : candidates)
			if (candidate.compatible && !candidate.removes) {
				++counts.first;
				++counts.second[candidate.setting.featureShortName];
			}
		return counts;
	}
}

std::vector<SceneSettingsManager::CopyCandidate> SceneSettingsManager::BuildCopyCandidates(
	const SceneContextId& source, const SceneContextId& destination, std::string_view featureShortName, std::optional<EntrySource> sourceLayer) const
{
	std::vector<CopyCandidate> candidates;
	if (!IsValidSceneContext(source) || !IsValidSceneContext(destination))
		return candidates;
	if (destination.type == SceneContextType::Location &&
		ResolveLocationTargetChain(destination.locationType, destination.locationFormKey).empty())
		return candidates;
	if (sourceLayer != EntrySource::Overwrite && IsSameSceneContext(source, destination))
		return candidates;
	const auto* sourceEntries = GetCopyContextEntries(source);
	if (!sourceEntries)
		return candidates;
	static const std::vector<SettingEntry> empty;
	const auto* destinationEntries = GetCopyContextEntries(destination);
	if (!destinationEntries)
		destinationEntries = &empty;

	// Mod overwrites do not block a copy: a user entry outranks them, as when the box is ticked by hand.
	std::map<SettingIdentity, const SettingEntry*> destinationUserSettings;
	std::set<SettingIdentity> destinationOverwrites;
	std::map<SettingIdentity, const SettingEntry*> destinationTombstones;
	for (const auto& entry : *destinationEntries) {
		if (!EntryBelongsToContext(entry, destination))
			continue;
		SettingIdentity identity{ entry.featureShortName, entry.settingPath, entry.settingKey };
		if (entry.source == EntrySource::Overwrite)
			destinationOverwrites.insert(std::move(identity));
		else if (entry.deleted)
			destinationTombstones.try_emplace(std::move(identity), &entry);
		else
			destinationUserSettings.try_emplace(std::move(identity), &entry);
	}

	auto effectiveEntries = BuildEffectiveContextEntries(*sourceEntries, source, true, sourceLayer);
	const bool copiesUserLayer = sourceLayer != EntrySource::Overwrite;
	std::set<SettingIdentity> sourcePaused;
	// A disabled user entry copies as disabled over an enabled destination one, outranking any mod value beneath it.
	for (const auto& entry : *sourceEntries) {
		if (!copiesUserLayer || entry.source != EntrySource::User || !entry.paused || entry.deleted || !EntryBelongsToContext(entry, source))
			continue;
		SettingIdentity identity{ entry.featureShortName, entry.settingPath, entry.settingKey };
		sourcePaused.insert(identity);
		if (const auto destinationIt = destinationUserSettings.find(identity);
			destinationIt != destinationUserSettings.end() && !destinationIt->second->paused)
			effectiveEntries.insert_or_assign(std::move(identity), &entry);
	}

	const auto displayName = [](const SettingIdentity& identity, const SettingEntry& entry) {
		return entry.displayName.empty() ?
		           GetSceneSettingDisplayName(identity.featureShortName, identity.settingPath, identity.settingKey) :
		           entry.displayName;
	};
	const auto destinationRules = GetSceneContextRules(destination);
	for (const auto& [identity, entry] : effectiveEntries) {
		if (!featureShortName.empty() && identity.featureShortName != featureShortName)
			continue;
		// A tombstone only lands where a mod value is left to suppress.
		if (entry->deleted && (!destinationOverwrites.contains(identity) || destinationTombstones.contains(identity)))
			continue;
		const auto destinationIt = destinationUserSettings.find(identity);
		const bool conflicts = destinationIt != destinationUserSettings.end() || destinationTombstones.contains(identity);
		auto* setting = FindAllowedCatalogSetting(
			identity.featureShortName, identity.settingPath, identity.settingKey, destinationRules.requireNumeric);
		auto rejection = CopyRejection::None;
		if (!setting)
			rejection = destinationRules.requireNumeric && FindAllowedCatalogSetting(identity.featureShortName,
															   identity.settingPath, identity.settingKey) ?
			                CopyRejection::NotBlendable :
			                CopyRejection::NotInCatalog;
		else if (!IsSettingAllowedForType(destinationRules.sceneType, identity.featureShortName,
					 identity.settingPath, identity.settingKey))
			rejection = CopyRejection::NotAllowedInLayer;
		else if (!IsSceneSettingValueAllowed(entry->value, *setting, entry->value, destinationRules.requireNumeric))
			rejection = CopyRejection::ValueRejected;

		const bool compatible = rejection == CopyRejection::None;
		candidates.push_back({
			.setting = identity,
			.displayName = displayName(identity, *entry),
			.value = entry->value,
			.destinationValue = destinationIt != destinationUserSettings.end() ? std::optional{ destinationIt->second->value } : std::nullopt,
			.rejection = rejection,
			.compatible = compatible,
			.conflicts = compatible && conflicts,
			.deleted = entry->deleted,
			.paused = entry->paused,
			.neutralSetting = entry->neutralSetting,
			.transitionSeconds = entry->transitionSeconds,
			.source = source,
		});
	}

	// An overwrite mirrors the source's user layer, so a destination entry the source could hold but leaves unset goes.
	const auto sourceRules = GetSceneContextRules(source);
	const auto addRemoval = [&](const SettingIdentity& identity, const SettingEntry& entry) {
		if ((!featureShortName.empty() && identity.featureShortName != featureShortName) ||
			sourcePaused.contains(identity) || std::ranges::contains(candidates, identity, &CopyCandidate::setting) ||
			!IsSettingAllowedForType(sourceRules.sceneType, identity.featureShortName, identity.settingPath,
				identity.settingKey, sourceRules.requireNumeric))
			return;
		candidates.push_back({
			.setting = identity,
			.displayName = displayName(identity, entry),
			.value = entry.value,
			// A tombstone's value is not what the destination shows, so there is no prior value to render.
			.destinationValue = entry.deleted ? std::nullopt : std::optional{ entry.value },
			.compatible = true,
			.conflicts = true,
			.removes = true,
			.source = source,
		});
	};
	if (copiesUserLayer) {
		for (const auto& [identity, entry] : destinationUserSettings)
			addRemoval(identity, *entry);
		// A source tombstone matching the destination's is no candidate, so presence is checked on the source itself.
		for (const auto& [identity, entry] : destinationTombstones)
			if (!effectiveEntries.contains(identity))
				addRemoval(identity, *entry);
	}

	// An aggregate is all-or-nothing: one unusable component disqualifies the whole control.
	std::map<CopyGroupKey, std::vector<size_t>> candidateGroups;
	for (size_t index = 0; index < candidates.size(); ++index)
		candidateGroups[GetCopyGroupKey(candidates[index].setting)].push_back(index);
	for (const auto& [groupKey, indices] : candidateGroups) {
		if (std::all_of(indices.begin(), indices.end(), [&](size_t index) { return candidates[index].compatible; }))
			continue;
		for (const auto index : indices) {
			// A row with no fault of its own is out purely because a sibling is, which is worth saying.
			if (candidates[index].rejection == CopyRejection::None)
				candidates[index].rejection = CopyRejection::GroupCompanionRejected;
			candidates[index].compatible = false;
			candidates[index].conflicts = false;
		}
	}
	std::sort(candidates.begin(), candidates.end(), [](const auto& lhs, const auto& rhs) {
		return std::tie(lhs.displayName, lhs.setting) < std::tie(rhs.displayName, rhs.setting);
	});
	return candidates;
}

std::vector<SceneSettingsManager::CopyCandidate> SceneSettingsManager::GetCopyCandidates(
	const SceneContextId& source, const SceneContextId& destination, std::string_view featureShortName, const SettingSelection& selection,
	std::optional<EntrySource> sourceLayer, bool allSourcePeriods) const
{
	if (allSourcePeriods && (source.period == TimeOfDayPeriod::Count || destination.period == TimeOfDayPeriod::Count))
		return {};
	auto candidates = BuildCopyCandidates(CopySourceForDestination(source, destination, allSourcePeriods), destination, featureShortName, sourceLayer);
	if (selection)
		std::erase_if(candidates, [&](const CopyCandidate& candidate) { return !selection->contains(candidate.setting); });
	return candidates;
}

std::vector<SceneSettingsManager::CopySource> SceneSettingsManager::GetCopySources(
	const std::optional<SceneContextId>& destination, std::string_view featureShortName, std::optional<EntrySource> sourceLayer) const
{
	if (destination && (!IsValidSceneContext(*destination) ||
						   (destination->type == SceneContextType::Location &&
							   ResolveLocationTargetChain(destination->locationType, destination->locationFormKey).empty())))
		return {};

	std::vector<CopySource> sources;
	// Count via the real copy path so a listed source always copies.
	const auto addSource = [&](const SceneContextId& context) {
		std::pair<size_t, std::map<std::string, size_t>> counts;
		if (destination) {
			counts = CountCompatible(BuildCopyCandidates(context, *destination, featureShortName, sourceLayer));
		} else if (const auto* entries = GetCopyContextEntries(context)) {
			for (const auto& [identity, entry] : BuildEffectiveContextEntries(*entries, context, true, sourceLayer, sourceLayer == EntrySource::User))
				if (featureShortName.empty() || identity.featureShortName == featureShortName) {
					++counts.first;
					++counts.second[identity.featureShortName];
				}
		}
		if (counts.first != 0)
			sources.push_back({ context, GetSceneContextDisplayName(context), counts.first, true,
				IsCurrentSceneContext(context), std::move(counts.second) });
	};
	const auto addPeriodicSceneSources = [&](const SceneContextId& context) {
		addSource(context);
		ForEachActiveSetContext(context, true, addSource);
	};

	addSource({ .type = SceneContextType::Interior, .period = TimeOfDayPeriod::Count });
	ForEachActiveSetContext({ .type = SceneContextType::TimeOfDay }, true, addSource);
	for (const auto weatherId : weatherSceneConfigs | std::views::keys)
		addPeriodicSceneSources({ .type = SceneContextType::Weather, .weatherId = weatherId });
	for (const auto& config : locationSceneConfigs | std::views::values)
		addPeriodicSceneSources({ .type = SceneContextType::Location, .locationType = config.type, .locationFormKey = config.formKey });
	std::sort(sources.begin(), sources.end(), [](const auto& lhs, const auto& rhs) {
		return std::tie(lhs.context.type, lhs.displayName, lhs.context) <
		       std::tie(rhs.context.type, rhs.displayName, rhs.context);
	});
	return sources;
}

std::vector<SceneSettingsManager::CopyCandidate> SceneSettingsManager::GetCopySourceSettings(
	const SceneContextId& source, EntrySource sourceLayer, bool allSourcePeriods) const
{
	std::vector<CopyCandidate> settings;
	if (const auto* sourceEntries = GetCopyContextEntries(source)) {
		std::set<SettingIdentity> included;
		const auto append = [&](const SceneContextId& context) {
			for (const auto& [identity, entry] : BuildEffectiveContextEntries(*sourceEntries, context, true, sourceLayer, sourceLayer == EntrySource::User)) {
				if (allSourcePeriods && !included.insert(identity).second)
					continue;
				settings.push_back({ .setting = identity,
					.displayName = entry->displayName.empty() ?
					                   GetSceneSettingDisplayName(identity.featureShortName, identity.settingPath, identity.settingKey) :
					                   entry->displayName,
					.value = entry->value,
					.deleted = entry->deleted,
					.paused = entry->paused });
			}
		};
		if (allSourcePeriods && source.period != TimeOfDayPeriod::Count)
			ForEachActiveSetContext(source, true, append);
		else
			append(source);
	}
	std::ranges::sort(settings, [](const CopyCandidate& lhs, const CopyCandidate& rhs) {
		return std::tie(lhs.setting.featureShortName, lhs.displayName, lhs.setting) <
		       std::tie(rhs.setting.featureShortName, rhs.displayName, rhs.setting);
	});
	return settings;
}

std::vector<SceneSettingsManager::CopySource> SceneSettingsManager::GetCopyDestinations(
	const SceneContextId& source, std::string_view featureShortName, std::optional<EntrySource> sourceLayer, const SettingSelection& selection,
	bool allSourcePeriods, bool initializeEmptyModes) const
{
	if (!IsValidSceneContext(source) || !GetCopyContextEntries(source))
		return {};

	std::vector<CopySource> destinations;
	// Every candidate is validated through BuildCopyCandidates, the same path a real copy takes, so a
	// destination is only offered when it would actually accept something.
	const auto countCompatible = [&](const SceneContextId& context) {
		const auto candidates = GetCopyCandidates(source, context, featureShortName, selection, sourceLayer, allSourcePeriods);
		return CountCompatible(candidates);
	};
	const auto addDestination = [&](const SceneContextId& context, std::string displayName,
									std::pair<size_t, std::map<std::string, size_t>> counts) {
		auto& [compatibleCount, featureCounts] = counts;
		if (compatibleCount != 0)
			destinations.push_back({ context, std::move(displayName), compatibleCount,
				IsSceneContextAuthored(context), IsCurrentSceneContext(context), std::move(featureCounts) });
	};

	const SceneContextId interiorContext{ .type = SceneContextType::Interior, .period = TimeOfDayPeriod::Count };
	addDestination(interiorContext, GetSceneContextDisplayName(interiorContext), countCompatible(interiorContext));

	const auto forEachDestinationSet = [&](const SceneContextId& context, const auto& visit) {
		if ((initializeEmptyModes && CanInitializeCopyMode(context)) || IsNormalSourceScene(source, context)) {
			if (!allSourcePeriods)
				visit(context);
			ForEachActiveSetContext(context, true, visit);
		} else {
			ForEachActiveSetContext(context, IsSceneTimeOfDayEnabled(context), visit);
		}
	};
	const auto addActiveSetDestinations = [&](const SceneContextId& context) {
		forEachDestinationSet(context, [&](const SceneContextId& setContext) {
			addDestination(setContext, GetSceneContextDisplayName(setContext), countCompatible(setContext));
		});
	};
	addActiveSetDestinations({ .type = SceneContextType::TimeOfDay });

	// Weather has no "already authored" cache to lean on the way locations do, so every loaded
	// weather form is a candidate destination, whether or not it holds any settings yet.
	if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
		for (auto* weather : dataHandler->GetFormArray<RE::TESWeather>()) {
			if (weather)
				addActiveSetDestinations({ .type = SceneContextType::Weather, .weatherId = weather->GetFormID() });
		}
	}

	// An empty location has the same compatibility as any other empty location in that period.
	std::array<std::optional<std::pair<size_t, std::map<std::string, size_t>>>, kPeriodCount + 1> emptyLocationCounts;
	std::unordered_set<std::string> seenLocations;
	const auto addLocation = [&](const LocationTarget& target, bool fromCatalog) {
		const auto key = GetLocationConfigKey(target.type, target.formKey);
		if (!seenLocations.insert(key).second)
			return;
		const SceneContextId context{ .type = SceneContextType::Location,
			.locationType = target.type,
			.locationFormKey = target.formKey };
		forEachDestinationSet(context, [&](const SceneContextId& setContext) {
			std::pair<size_t, std::map<std::string, size_t>> compatible;
			if (fromCatalog && !locationSceneConfigs.contains(key)) {
				auto& cached = emptyLocationCounts[static_cast<size_t>(setContext.period)];
				if (!cached)
					cached = countCompatible(setContext);
				compatible = *cached;
			} else {
				compatible = countCompatible(setContext);
			}
			if (compatible.first)
				addDestination(setContext, AppendPeriodName(std::format("{} / {}", GetCopyLocationTypeName(target.type), target.name), setContext.period), std::move(compatible));
		});
	};
	for (const auto& target : GetCurrentLocationTargets())
		addLocation(target, false);
	for (const auto& target : GetLocationCatalog())
		addLocation(target, true);
	for (const auto& target : GetAuthoredLocationTargets())
		addLocation(target, false);

	std::sort(destinations.begin(), destinations.end(), [](const auto& lhs, const auto& rhs) {
		return std::tie(lhs.context.type, lhs.displayName, lhs.context) <
		       std::tie(rhs.context.type, rhs.displayName, rhs.context);
	});
	return destinations;
}

std::string SceneSettingsManager::GetSceneContextDisplayName(const SceneContextId& context) const
{
	switch (context.type) {
	case SceneContextType::Interior:
		return T("feature.scene_manager.context.interior", "Interior");
	case SceneContextType::TimeOfDay:
		return GetCopyPeriodName(context.period);
	case SceneContextType::Weather:
		return AppendPeriodName(Util::GetFormDisplayName(context.weatherId), context.period);
	case SceneContextType::Location:
		{
			const auto* config = FindLocationConfig(context.locationType, context.locationFormKey);
			// The form key is the fallback identity for targets the game never named.
			const std::string* name = &context.locationFormKey;
			if (config)
				name = config->name.empty() ? &config->formKey : &config->name;
			return AppendPeriodName(
				std::format("{} / {}", GetCopyLocationTypeName(context.locationType), *name), context.period);
		}
	default:
		return {};
	}
}

bool SceneSettingsManager::CopyTouchesPendingEdit(const SceneContextId& destination,
	std::span<const CopyCandidate> candidates, CopyConflictPolicy policy) const
{
	if (!HasAnyPendingContextEdit())
		return false;
	if (policy == CopyConflictPolicy::Cancel && std::ranges::any_of(candidates, [](const auto& candidate) {
			return candidate.compatible && candidate.conflicts;
		}))
		return false;
	std::set<CopyGroupKey> skippedGroups;
	if (policy == CopyConflictPolicy::SkipExisting)
		for (const auto& candidate : candidates)
			if (candidate.conflicts)
				skippedGroups.insert(GetCopyGroupKey(candidate.setting));
	return std::ranges::any_of(candidates, [&](const CopyCandidate& candidate) {
		const auto& feature = candidate.setting.featureShortName;
		return candidate.compatible &&
		       (IsContextEditTarget(destination, feature) || (PreviewOwns(candidate.source, feature) && HasPendingContextEdit())) &&
		       !skippedGroups.contains(GetCopyGroupKey(candidate.setting));
	});
}

SceneSettingsManager::CopyResult SceneSettingsManager::ApplyCopyCandidates(const SceneContextId& destination,
	std::span<const CopyCandidate> candidates, CopyConflictPolicy conflictPolicy)
{
	CopyResult result;
	std::map<CopyGroupKey, std::vector<CopyCandidate>> groups;
	for (const auto& candidate : candidates)
		groups[GetCopyGroupKey(candidate.setting)].push_back(candidate);
	const auto groupIncompatible = [](const std::vector<CopyCandidate>& group) {
		return std::any_of(group.begin(), group.end(), [](const auto& candidate) { return !candidate.compatible; });
	};
	const auto groupConflicts = [](const std::vector<CopyCandidate>& group) {
		return std::any_of(group.begin(), group.end(), [](const auto& candidate) { return candidate.conflicts; });
	};

	for (const auto& [groupKey, group] : groups) {
		if (groupIncompatible(group))
			result.incompatible += group.size();
		else
			result.hadConflicts |= groupConflicts(group);
	}
	if (conflictPolicy == CopyConflictPolicy::Cancel && result.hadConflicts) {
		result.cancelled = true;
		return result;
	}

	std::optional<LocationTarget> destinationLocationTarget;
	if (destination.type == SceneContextType::Location) {
		const auto chain = ResolveLocationTargetChain(destination.locationType, destination.locationFormKey);
		const auto destinationKey = GetLocationConfigKey(destination.locationType, destination.locationFormKey);
		auto targetIt = std::find_if(chain.begin(), chain.end(), [&](const auto& target) {
			return GetLocationConfigKey(target.type, target.formKey) == destinationKey;
		});
		if (targetIt == chain.end())
			return result;
		destinationLocationTarget = *targetIt;
	}

	// The destination list is only created once the copy is known to produce entries.
	std::vector<SettingEntry> emptyDestinationEntries;
	std::vector<SettingEntry>* destinationEntries = nullptr;
	bool destinationNeedsMaterialization = false;
	switch (destination.type) {
	case SceneContextType::Interior:
	case SceneContextType::TimeOfDay:
		destinationEntries = &GetEntriesMut(ContextSceneType(destination.type));
		break;
	case SceneContextType::Weather:
		{
			auto configIt = weatherSceneConfigs.find(destination.weatherId);
			destinationNeedsMaterialization = configIt == weatherSceneConfigs.end();
			destinationEntries = destinationNeedsMaterialization ? &emptyDestinationEntries : &configIt->second.entries;
			break;
		}
	case SceneContextType::Location:
		{
			auto* config = FindLocationConfig(destination.locationType, destination.locationFormKey);
			destinationNeedsMaterialization = !config;
			destinationEntries = config ? &config->entries : &emptyDestinationEntries;
			break;
		}
	default:
		return {};
	}
	if (!destinationEntries)
		return result;

	std::map<SettingIdentity, size_t> destinationUserIndices;
	for (size_t index = 0; index < destinationEntries->size(); ++index) {
		const auto& entry = (*destinationEntries)[index];
		if (entry.source == EntrySource::User && EntryBelongsToContext(entry, destination))
			destinationUserIndices[{ entry.featureShortName, entry.settingPath, entry.settingKey }] = index;
	}

	// New entries need a baseline to derive their original value from, so gather them in one pass.
	std::vector<SettingAddress> candidateAddresses;
	for (const auto& [groupKey, group] : groups) {
		if (groupIncompatible(group) ||
			(conflictPolicy == CopyConflictPolicy::SkipExisting && groupConflicts(group)))
			continue;
		for (const auto& candidate : group)
			if (!destinationUserIndices.contains(candidate.setting))
				candidateAddresses.push_back({ candidate.setting.featureShortName,
					candidate.setting.settingPath, candidate.setting.settingKey });
	}
	std::sort(candidateAddresses.begin(), candidateAddresses.end());
	candidateAddresses.erase(std::unique(candidateAddresses.begin(), candidateAddresses.end()),
		candidateAddresses.end());
	EnsureBaselines(candidateAddresses);

	ResolvedSettingMap lowerLayers;
	if (destination.type == SceneContextType::Location) {
		auto resolvedLowerLayers = BuildLocationLowerLayers(
			destination.locationType, destination.locationFormKey, EntrySource::User);
		if (!resolvedLowerLayers)
			return result;
		lowerLayers = std::move(*resolvedLowerLayers);
	}
	const PeriodSettingMap* timeOfDayValues = destination.type == SceneContextType::Weather ?
	                                              &BuildTimeOfDayValueGroups() :
	                                              nullptr;
	// A flat weather entry spans every period, so it restores to the time of day playing now.
	const auto timeOfDayPeriod = static_cast<int>(
		destination.period == TimeOfDayPeriod::Count ? GetCurrentPeriod() : destination.period);

	struct PendingCopy
	{
		const CopyCandidate* candidate = nullptr;
		std::optional<size_t> destinationIndex;
		json originalValue;
		std::optional<float> transitionSeconds;
	};
	std::vector<PendingCopy> pending;
	for (const auto& [groupKey, group] : groups) {
		if (groupIncompatible(group))
			continue;
		if (groupConflicts(group) && conflictPolicy == CopyConflictPolicy::SkipExisting) {
			result.skipped += group.size();
			continue;
		}

		// One duration covers the whole control: the destination's own wins, else the source's.
		std::optional<float> groupTransitionSeconds;
		if (destination.type == SceneContextType::Location) {
			bool selected = false;
			for (const auto& candidate : group) {
				if (auto indexIt = destinationUserIndices.find(candidate.setting);
					indexIt != destinationUserIndices.end()) {
					groupTransitionSeconds = (*destinationEntries)[indexIt->second].transitionSeconds;
					selected = true;
					break;
				}
			}
			if (!selected)
				for (const auto& candidate : group) {
					if (!candidate.removes) {
						groupTransitionSeconds = candidate.transitionSeconds;
						break;
					}
				}
		}

		std::vector<PendingCopy> groupPending;
		bool groupValid = true;
		for (const auto& candidate : group) {
			std::optional<size_t> destinationIndex;
			if (auto indexIt = destinationUserIndices.find(candidate.setting);
				indexIt != destinationUserIndices.end())
				destinationIndex = indexIt->second;

			const auto& address = candidate.setting;
			auto baselineIt = baselineSettings.find(address);
			json originalValue;
			if (destinationIndex) {
				originalValue = (*destinationEntries)[*destinationIndex].originalValue;
			} else if (destination.type == SceneContextType::Location) {
				if (auto lowerIt = lowerLayers.find(address); lowerIt != lowerLayers.end())
					originalValue = lowerIt->second;
				else if (baselineIt != baselineSettings.end())
					originalValue = baselineIt->second;
			} else if (baselineIt != baselineSettings.end()) {
				originalValue = baselineIt->second;
				// A weather entry sits on the time-of-day layer, which is what it restores to.
				if (timeOfDayValues && SceneBlend::IsBlendable(originalValue)) {
					if (auto valueIt = timeOfDayValues->find(address); valueIt != timeOfDayValues->end())
						originalValue = valueIt->second[timeOfDayPeriod]
						                    .value_or(baselineIt->second);
				}
			}
			if (!destinationIndex && !IsSceneSettingPrimitive(originalValue)) {
				groupValid = false;
				break;
			}
			groupPending.push_back({ &candidate, destinationIndex, std::move(originalValue),
				groupTransitionSeconds });
		}
		if (!groupValid) {
			result.incompatible += group.size();
			continue;
		}
		pending.insert(pending.end(), std::make_move_iterator(groupPending.begin()),
			std::make_move_iterator(groupPending.end()));
	}
	if (pending.empty())
		return result;

	if (destinationNeedsMaterialization) {
		if (destination.type == SceneContextType::Weather) {
			destinationEntries = &GetWeatherConfigMut(destination.weatherId).entries;
		} else if (destination.type == SceneContextType::Location) {
			destinationEntries = &EnsureAuthoredLocationConfig(destination.locationType,
				destination.locationFormKey, destinationLocationTarget->name,
				destinationLocationTarget->cocCode, destinationLocationTarget->editorId)
			                          .entries;
		}
	}

	std::vector<size_t> removedIndices;
	for (auto& copy : pending) {
		if (copy.candidate->removes) {
			assert(copy.destinationIndex);
			removedIndices.push_back(*copy.destinationIndex);
			++result.overwritten;
			continue;
		}
		if (copy.destinationIndex) {
			auto& destinationEntry = (*destinationEntries)[*copy.destinationIndex];
			// The copy carries the source's state: value, tombstone and disabled flag alike.
			destinationEntry.value = copy.candidate->value;
			destinationEntry.deleted = copy.candidate->deleted;
			destinationEntry.paused = copy.candidate->paused;
			destinationEntry.neutralSetting = copy.candidate->neutralSetting;
			if (destination.type == SceneContextType::Location) {
				destinationEntry.transitionSeconds = copy.transitionSeconds;
				destinationEntry.retainSerializedTransition = false;
			}
			++result.overwritten;
			continue;
		}
		assert(!copy.candidate->paused);
		destinationEntries->push_back({
			.featureShortName = copy.candidate->setting.featureShortName,
			.settingPath = copy.candidate->setting.settingPath,
			.settingKey = copy.candidate->setting.settingKey,
			.displayName = copy.candidate->displayName,
			.value = copy.candidate->value,
			.originalValue = std::move(copy.originalValue),
			.paused = false,
			.deleted = copy.candidate->deleted,
			.source = EntrySource::User,
			.neutralSetting = copy.candidate->neutralSetting,
			.period = destination.period,
			.transitionSeconds = copy.transitionSeconds,
		});
		++result.copied;
	}
	// Back to front, so an erase never shifts an index still to come.
	std::ranges::sort(removedIndices, std::greater{});
	for (const auto index : removedIndices)
		destinationEntries->erase(destinationEntries->begin() + static_cast<ptrdiff_t>(index));
	return result;
}

SceneSettingsManager::CopyResult SceneSettingsManager::CopySettings(const SceneContextId& source,
	const SceneContextId& destination, CopyConflictPolicy conflictPolicy, std::string_view featureShortName)
{
	if (!IsValidSceneContext(source) || !IsValidSceneContext(destination) || !IsValidCopyConflictPolicy(conflictPolicy))
		return {};
	if ((source.type == SceneContextType::Weather || destination.type == SceneContextType::Weather) && !TryEnsureWeatherDataLoaded())
		return {};
	if ((source.type == SceneContextType::Location || destination.type == SceneContextType::Location) && !TryEnsureLocationDataLoaded())
		return {};
	PreparedCopy copy{ .destination = destination, .candidates = GetCopyCandidates(source, destination, featureShortName) };
	if (copy.candidates.empty())
		return {};
	return ApplyCopyBatch(std::span{ &copy, 1 }, conflictPolicy);
}

SceneSettingsManager::CopyResult SceneSettingsManager::CopySettingsBatch(const SceneContextId& source,
	std::span<const SceneContextId> destinations, CopyConflictPolicy conflictPolicy, std::string_view featureShortName, const SettingSelection& selection,
	std::optional<EntrySource> sourceLayer, bool allSourcePeriods, bool initializeEmptyModes, const CopyFeatureFilter& features)
{
	std::vector<CopyRequest> requests;
	for (const auto& destination : destinations)
		requests.push_back({ source, destination, selection, allSourcePeriods, initializeEmptyModes });
	return ApplyCopyBatch(PrepareCopyBatch(requests, sourceLayer, featureShortName, features), conflictPolicy);
}

std::vector<SceneSettingsManager::PreparedCopy> SceneSettingsManager::PrepareCopyBatch(std::span<const CopyRequest> requests,
	std::optional<EntrySource> layer, std::string_view featureShortName, const CopyFeatureFilter& features) const
{
	struct DestinationPlan
	{
		size_t index;
		std::map<SettingIdentity, size_t> settings;
	};
	std::map<SceneContextId, DestinationPlan> destinations;
	std::vector<PreparedCopy> copies;
	for (const auto& request : requests) {
		const auto& destination = request.destination;
		const auto source = CopySourceForDestination(request.source, destination, request.allSourcePeriods);
		const bool ownPreset = layer == EntrySource::Overwrite && IsSameSceneContext(source, destination);
		const bool periodic = destination.period != TimeOfDayPeriod::Count;
		const bool initialize = request.initializeEmptyModes && CanInitializeCopyMode(destination);
		if (!initialize && !ownPreset && periodic != IsSceneTimeOfDayEnabled(destination) && !IsNormalSourceScene(request.source, destination))
			continue;
		auto candidates = GetCopyCandidates(request.source, destination, featureShortName, request.selection, layer, request.allSourcePeriods);
		std::erase_if(candidates, [&](const auto& candidate) { return !features.Allows(candidate.setting.featureShortName); });
		if (candidates.empty())
			continue;
		auto [it, inserted] = destinations.try_emplace(destination, copies.size());
		auto& plan = it->second;
		if (inserted)
			copies.push_back({ .destination = destination });
		auto& copy = copies[plan.index];
		copy.initializeMode |= initialize;
		for (auto& candidate : candidates) {
			auto [slot, first] = plan.settings.try_emplace(candidate.setting, copy.candidates.size());
			if (first) {
				copy.candidates.push_back(std::move(candidate));
			} else {
				auto& previous = copy.candidates[slot->second];
				if (candidate.compatible && (!previous.compatible || (previous.removes && !candidate.removes)))
					previous = std::move(candidate);
			}
		}
	}
	return copies;
}

SceneSettingsManager::CopyResult SceneSettingsManager::ApplyCopyBatch(std::span<const PreparedCopy> copies, CopyConflictPolicy conflictPolicy)
{
	CopyResult total;
	if (!IsValidCopyConflictPolicy(conflictPolicy))
		return total;
	const auto includesType = [&](SceneContextType type) {
		return std::ranges::any_of(copies, [type](const auto& copy) {
			return copy.destination.type == type || std::ranges::any_of(copy.candidates, [type](const auto& candidate) { return candidate.source.type == type; });
		});
	};
	if ((includesType(SceneContextType::Weather) && !TryEnsureWeatherDataLoaded()) ||
		(includesType(SceneContextType::Location) && !TryEnsureLocationDataLoaded()))
		return total;
	for (const auto& copy : copies) {
		if (CopyTouchesPendingEdit(copy.destination, copy.candidates, conflictPolicy) || (copy.initializeMode && IsContextEditModeTarget(copy.destination))) {
			total.cancelled = true;
			total.blockedByPendingEdit = true;
			return total;
		}
		if (conflictPolicy == CopyConflictPolicy::Cancel && std::ranges::any_of(copy.candidates, &CopyCandidate::conflicts)) {
			total.cancelled = total.hadConflicts = true;
			return total;
		}
	}
	const bool cleanDraft = contextEdit && !HasPendingContextEdit();
	bool refreshDraft = false;
	for (const auto& copy : copies) {
		const auto& destination = copy.destination;
		const auto result = ApplyCopyCandidates(destination, copy.candidates, conflictPolicy);
		total.copied += result.copied;
		total.skipped += result.skipped;
		total.overwritten += result.overwritten;
		total.incompatible += result.incompatible;
		total.hadConflicts |= result.hadConflicts;
		total.cancelled |= result.cancelled;
		total.blockedByPendingEdit |= result.blockedByPendingEdit;
		if (!result.Changed())
			continue;
		if (cleanDraft) {
			auto scene = destination;
			scene.period = contextEdit->context.period;
			refreshDraft |= IsSameSceneContext(scene, contextEdit->context);
		}
		if (copy.initializeMode)
			RestoreContextUserMode(destination, destination.period != TimeOfDayPeriod::Count);
		MarkContextUserSettingsModified(destination, true);
		// Later destinations derive originalValue from caches keyed on the scene value revision.
		MarkSceneValuesDirty();
	}
	if (!total.Changed())
		return total;

	BumpEntryPresentationRevision();
	// A clean toolbar would serialize its pre-copy snapshot over the new destination entries.
	auto previousDraft = refreshDraft ? std::exchange(contextEdit, std::nullopt) : std::nullopt;
	CommitSceneSettingChanges();
	if (previousDraft && BeginContextEdit(previousDraft->feature, previousDraft->context) && !previousDraft->entries.IsActive())
		SuspendContextEdit();
	return total;
}

bool SceneSettingsManager::IsNormalSourceScene(const SceneContextId& source, SceneContextId target)
{
	if (source.period != TimeOfDayPeriod::Count || (source.type != SceneContextType::Weather && source.type != SceneContextType::Location))
		return false;
	target.period = TimeOfDayPeriod::Count;
	return IsSameSceneContext(source, target);
}

bool SceneSettingsManager::CanInitializeCopyMode(const SceneContextId& context) const
{
	const PeriodicSceneConfig* config = nullptr;
	if (context.type == SceneContextType::Weather) {
		if (const auto it = weatherSceneConfigs.find(context.weatherId); it != weatherSceneConfigs.end())
			config = &it->second;
	} else if (context.type == SceneContextType::Location) {
		config = FindLocationConfig(context.locationType, context.locationFormKey);
	} else {
		return false;
	}
	return !config || (config->entries.empty() && !config->userTimeOfDayEnabled && !config->overwriteTimeOfDayEnabled);
}

bool SceneSettingsManager::IsSceneContextAuthored(const SceneContextId& context) const
{
	switch (context.type) {
	case SceneContextType::Weather:
		return weatherSceneConfigs.contains(context.weatherId);
	case SceneContextType::Location:
		return locationSceneConfigs.contains(GetLocationConfigKey(context.locationType, context.locationFormKey));
	default:
		return true;
	}
}

bool SceneSettingsManager::IsCurrentSceneContext(const SceneContextId& context) const
{
	switch (context.type) {
	case SceneContextType::Weather:
		{
			const auto* sky = globals::game::sky;
			return sky && sky->currentWeather && sky->currentWeather->GetFormID() == context.weatherId;
		}
	case SceneContextType::Location:
		return std::ranges::any_of(GetCurrentLocationTargetKeys(), [&](const auto& target) {
			return IsSameSceneContext(context, { .type = SceneContextType::Location,
												   .period = context.period,
												   .locationType = target.type,
												   .locationFormKey = target.formKey });
		});
	default:
		return false;
	}
}
