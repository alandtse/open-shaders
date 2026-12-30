#pragma once

#include "BaselineCompatibility.h"
#include "BaselineManager.h"
#include "PresetActivation.h"
#include "Utils/SceneBlend.h"
#include "Utils/SettingsControl.h"
#include "Utils/SettingsPatch.h"

#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>

namespace PresetContent
{
	using BaselineCompatibility::IsSplitAlias;
	using BaselineCompatibility::VisitTargets;
	using Selection = std::map<std::filesystem::path, std::vector<std::string>>;

	/** @brief The neutral factor follows the imported control without becoming a separate editable row. */
	inline const SettingsControl::SettingIdentity* NeutralSetting(std::string_view feature, std::string_view key)
	{
		using namespace BaselineCompatibility;
		if (feature == kTargetFeature)
			for (const auto& alias : kLightingAliases)
				if (alias.sourceKey == kAmbientKey && alias.targetKey == key) {
					static const SettingsControl::SettingIdentity source{ std::string(kSourceFeature), {}, std::string(kAmbientKey) };
					return &source;
				}
		return nullptr;
	}

	/** @brief Visits only authored controls, excluding the implicit neutral factor. */
	inline void VisitSceneTargets(std::string_view feature, std::string_view key, const json& value, auto visit)
	{
		using namespace BaselineCompatibility;
		if (!value.is_number() && (IsAlias(feature, key) || IsAliasTarget(feature, key)))
			return;
		VisitTargets(feature, key, [&](auto target, auto targetKey, bool neutral) {
			if (!neutral)
				visit(target, targetKey, target == feature ? nullptr : NeutralSetting(target, targetKey));
		});
	}

	/** @brief Move saved pauses once, leaving each destination independently resumable. */
	inline auto ResolvePauses(const auto& pauses)
	{
		std::remove_cvref_t<decltype(pauses)> result;
		for (const auto& [file, feature, path, key, period] : pauses) {
			if (!path.empty()) {
				result.emplace(file, feature, path, key, period);
				continue;
			}
			VisitTargets(feature, key, [&](auto target, auto targetKey, bool neutral) {
				if (!neutral)
					result.emplace(file, std::string(target), path, std::string(targetKey), period);
			});
		}
		return result;
	}

	/** @brief Keep legacy pauses readable on rollback while every destination is still paused. */
	inline auto SerializedPauses(const auto& pauses, const auto& previous)
	{
		auto result = pauses;
		for (const auto& source : previous) {
			const auto& [file, feature, path, key, period] = source;
			if (!path.empty() || !BaselineCompatibility::IsAlias(feature, key))
				continue;
			const auto targets = ResolvePauses(std::remove_cvref_t<decltype(pauses)>{ source });
			if (std::ranges::all_of(targets, [&](const auto& target) { return pauses.contains(target); }))
				result.insert(source);
		}
		return result;
	}

	struct SceneAssignment
	{
		json item;
		json source;
	};

	inline constexpr auto kSceneTarget = "targetSetting";

	/** @brief Imports a saved scene's top-level assignments, keeping precedence local to its period. */
	inline std::vector<SceneAssignment> ResolveSceneEntries(const nlohmann::json& entries, bool ignorePeriod, auto valid, auto preserve)
	{
		using namespace BaselineCompatibility;
		const auto topLevel = [](const json& item, auto matches) {
			const auto name = item.find("feature");
			return name != item.end() && name->is_string() &&
			       item.contains("setting") && item.at("setting").is_string() &&
			       matches(name->get_ref<const std::string&>(), item.at("setting").get_ref<const std::string&>()) &&
			       (!item.contains("path") || (item.at("path").is_array() && item.at("path").empty())) &&
			       item.contains("value") && item.at("value").is_number() &&
			       (!item.contains("originalValue") || item.at("originalValue").is_number());
		};
		const auto period = [ignorePeriod](const json& item) -> std::string_view {
			const auto found = item.find("period");
			return !ignorePeriod && found != item.end() && found->is_string() ? found->get_ref<const std::string&>() : std::string_view{};
		};
		std::set<std::tuple<std::string_view, std::string_view, std::string_view>> supplied;
		std::set<std::string_view> neutralPeriods;
		for (const auto& item : entries)
			if (topLevel(item, IsAliasTarget) && valid(item))
				supplied.emplace(period(item), item.at("feature").get_ref<const std::string&>(), item.at("setting").get_ref<const std::string&>());

		std::vector<SceneAssignment> result;
		for (const auto& item : entries) {
			if (!topLevel(item, IsAlias)) {
				result.push_back({ item });
				continue;
			}
			const auto first = result.size();
			std::string_view retained;
			const auto& sourceFeature = item.at("feature").get_ref<const std::string&>();
			VisitSceneTargets(sourceFeature, item.at("setting").get_ref<const std::string&>(), item.at("value"), [&](auto feature, auto key, auto neutral) {
				if (item.contains(kSceneTarget) && (!item.at(kSceneTarget).is_string() || item.at(kSceneTarget).get_ref<const std::string&>() != key))
					return;
				auto translated = item;
				translated.erase(kSceneTarget);
				translated["feature"] = feature;
				translated["setting"] = key;
				const bool accepted = valid(translated);
				if (neutral && accepted)
					neutralPeriods.insert(period(item));
				if (!accepted || supplied.contains({ period(item), feature, key }))
					retained = key;
				else
					result.push_back({ std::move(translated), item });
			});
			if (first == result.size())
				preserve(item);
			else if (!retained.empty()) {
				auto shadowed = item;
				shadowed[kSceneTarget] = retained;
				preserve(shadowed);
				result.back().source = nullptr;
			}
		}
		if (!neutralPeriods.empty())
			for (auto& [item, source] : result)
				if (topLevel(item, NeutralSetting) && neutralPeriods.contains(period(item)) && valid(item))
					item["neutralizeSource"] = true;
		return result;
	}

	/** @brief Round-trip the authored identity and limit split assignments to their surviving destinations. */
	inline void AppendSceneEntry(json& entries, json item, const json& original)
	{
		using namespace BaselineCompatibility;
		const auto* group = original.contains("feature") ? FindAliases(original.at("feature").get_ref<const std::string&>()) : nullptr;
		if (group && item.at("feature").get_ref<const std::string&>() == group->targetFeature &&
			IsAlias(group->sourceFeature, original.at("setting").get_ref<const std::string&>())) {
			const auto& key = original.at("setting").get_ref<const std::string&>();
			if (IsSplitAlias(group->sourceFeature, key))
				item[kSceneTarget] = item.at("setting");
			item["feature"] = group->sourceFeature;
			item["setting"] = key;
			item.erase("neutralizeSource");
			if (item.contains(kSceneTarget) && !entries.empty() && entries.back().contains(kSceneTarget) &&
				entries.back().at(kSceneTarget) != item.at(kSceneTarget)) {
				auto common = item;
				common[kSceneTarget] = entries.back().at(kSceneTarget);
				if (common == entries.back()) {
					entries.back().erase(kSceneTarget);
					return;
				}
			}
		}
		entries.push_back(std::move(item));
	}

	enum class FileFilter
	{
		All,
		Baseline,
		Scene,
		Records
	};

	enum class SettingEditResult
	{
		Changed,
		Unchanged,
		Missing,
		Stale,
		InvalidValue,
		Blocked,
		Failed
	};

	struct File
	{
		std::filesystem::path relative;
		std::filesystem::path source;
		std::optional<nlohmann::json> document;
	};

	struct SettingEdit
	{
		std::string packId;
		std::filesystem::path relative;
		std::string path;
		nlohmann::json expected;
		nlohmann::json value;
		std::string targetKey;
		bool remove = false;
	};

	/** @brief Lists primary payload files without requiring the preset to be enabled. */
	std::vector<File> List(const std::string& packId);
	/** @brief Reads one value using its registered numeric type when available. */
	nlohmann::json EditableValue(const File& file, const std::string& path);
	inline constexpr auto kSceneDefaultsKey = "entryDefaults";
	inline constexpr auto kSceneOverridesKey = "entryOverrides";

	/** @brief Reads a destination override without changing its shared source value. */
	inline const json& SceneValue(const json& document, const std::string& path, std::string_view targetKey, const json& source)
	{
		if (targetKey.empty())
			return source;
		const auto* node = &document;
		for (const std::string_view key : { std::string_view("_metadata"), std::string_view(kSceneOverridesKey), std::string_view(path), targetKey }) {
			const auto found = node->find(key);
			if (found == node->end())
				return source;
			node = &*found;
		}
		if (node->is_number() || node->is_null())
			return *node;
		return source;
	}

	/** @brief Keep independent edits to controls sharing one source in the same file transaction. */
	inline SettingEditResult ReplaceSceneTarget(json& document, const SettingEdit& edit)
	try {
		const json::json_pointer pointer(edit.path);
		if (!document.contains(pointer))
			return SettingEditResult::Missing;
		const auto& source = document.at(pointer);
		if (!source.is_number() || !edit.value.is_number() || !std::isfinite(edit.value.get<double>()))
			return SettingEditResult::InvalidValue;
		const auto& current = SceneValue(document, edit.path, edit.targetKey, source);
		if (current.is_null() || current != edit.expected || current.type() != edit.expected.type())
			return SettingEditResult::Stale;
		if (current == edit.value)
			return SettingEditResult::Unchanged;
		auto& overrides = document["_metadata"][kSceneOverridesKey][edit.path];
		overrides[edit.targetKey] = edit.value.get<double>();
		return SettingEditResult::Changed;
	} catch (const json::exception&) {
		return SettingEditResult::InvalidValue;
	}

	/** @brief Replaces an unchanged value using declared types and preserving unrelated data. */
	inline SettingEditResult ReplaceSetting(nlohmann::json& document, const std::string& path,
		const nlohmann::json& expected, const nlohmann::json& value, const nlohmann::json* prototype = nullptr, bool scene = false)
	try {
		using json = nlohmann::json;
		const json::json_pointer pointer(path);
		if (pointer.empty() || path.find("/_") != std::string::npos || !document.contains(pointer))
			return SettingEditResult::Missing;
		auto& current = document.at(pointer);
		if (current != expected || current.type() != expected.type())
			return SettingEditResult::Stale;
		if (current == value)
			return SettingEditResult::Unchanged;
		json normalized = value;
		const auto normalizeValue = [](auto&& self, const json& original, json& edited) -> bool {
			if (edited.is_discarded() || (edited.is_number_float() && !std::isfinite(edited.get<double>())))
				return false;
			if (!Util::Settings::IsCompatibleSettingValue(original, edited))
				return false;
			if (original.is_number()) {
				if (edited.is_boolean())
					edited = edited.get<bool>() ? 1 : 0;
				if (original.is_number_float())
					edited = edited.get<double>();
				else if (original.is_number_unsigned())
					edited = edited.get<std::uint64_t>();
				else
					edited = edited.get<std::int64_t>();
			} else if (original.is_array() && !original.empty()) {
				for (size_t index = 0; index < edited.size(); ++index)
					if (!self(self, original[original.size() == edited.size() ? index : 0], edited[index]))
						return false;
			} else if (original.is_object()) {
				if (original.size() != edited.size())
					return false;
				for (const auto& [key, member] : original.items())
					if (!edited.contains(key) || !self(self, member, edited[key]))
						return false;
			} else if (edited.is_structured()) {
				for (auto& member : edited)
					if (!self(self, nullptr, member))
						return false;
			}
			return true;
		};
		if (!normalizeValue(normalizeValue, prototype ? *prototype : current, normalized))
			return SettingEditResult::InvalidValue;
		if (scene) {
			const auto metadata = document.find("_metadata");
			if (metadata != document.end() && !metadata->is_null()) {
				if (!metadata->is_object())
					return SettingEditResult::InvalidValue;
				const auto defaults = metadata->find(kSceneDefaultsKey);
				if (defaults != metadata->end() && !defaults->is_object() && !defaults->is_null())
					return SettingEditResult::InvalidValue;
			}
			auto& defaults = document["_metadata"][kSceneDefaultsKey];
			if (!defaults.contains(path))
				defaults[path] = current;
		}
		current = std::move(normalized);
		return SettingEditResult::Changed;
	} catch (const nlohmann::json::exception&) {
		return SettingEditResult::InvalidValue;
	}
	/** @brief Whether a relative file supplies one feature's Base Settings. */
	inline bool IsBaselineFile(const std::filesystem::path& relative)
	{
		return relative.parent_path() == "Baseline" && relative.extension() == ".json";
	}
	/** @brief Removes the retained default when an authored scene value is replaced or removed. */
	inline void ClearSceneDefault(nlohmann::json& metadata, const std::string& path)
	{
		const auto defaults = metadata.find(kSceneDefaultsKey);
		if (defaults != metadata.end() && defaults->is_object()) {
			defaults->erase(path);
			if (defaults->empty())
				metadata.erase(defaults);
		}
	}

	/** @brief Removes selected JSON paths and their per-setting scene metadata. */
	inline bool RemoveSettings(nlohmann::json& document, std::span<const std::string> paths)
	{
		bool changed = false;
		for (const auto& value : paths) {
			const nlohmann::json::json_pointer path(value);
			if (path.empty() || value.starts_with("/_"))
				continue;
			changed |= Util::Settings::EraseSettingPath(document, path);
			if (auto metadata = document.find("_metadata"); metadata != document.end() && metadata->is_object()) {
				ClearSceneDefault(*metadata, value);
				if (auto overrides = metadata->find(kSceneOverridesKey); overrides != metadata->end() && overrides->is_object()) {
					overrides->erase(value);
					if (overrides->empty())
						metadata->erase(overrides);
				}
				for (const auto key : { "entryTransitions", "entryDeletions" })
					if (auto entries = metadata->find(key); entries != metadata->end() && entries->is_object())
						Util::Settings::EraseSettingPath(*entries, path);
			}
		}
		return changed;
	}

	/** @brief Normalizes payload addresses without narrowing Unicode filenames. */
	inline std::string PathKey(const std::filesystem::path& path)
	{
		auto key = Util::PathToUtf8(path);
		std::ranges::replace(key, '\\', '/');
		return Util::ToLowerAscii(key);
	}

	/** @brief Whether a relative file belongs to a native scene context. */
	inline bool IsSceneFile(const std::filesystem::path& relative)
	{
		if (relative.empty() || relative.has_root_path() || std::ranges::any_of(relative, [](const auto& part) { return part == ".."; }) || relative.extension() != ".json")
			return false;
		const auto first = Util::PathToUtf8(*relative.begin());
		return first == "InteriorOnly" || first == "TimeOfDay" || first == "Weather" || first == "Locations";
	}
	/** @brief Whether a relative file identifies one OS Editor record document. */
	inline bool IsRecordFile(const std::filesystem::path& relative)
	{
		return !relative.empty() && !relative.has_root_path() && relative.extension() == ".json" &&
		       std::distance(relative.begin(), relative.end()) == 3 && *relative.begin() == "Forms" &&
		       std::ranges::none_of(relative, [](const auto& part) { return part == "." || part == ".."; });
	}
	/** @brief Selects JSON payloads by the file groups exposed in Manage Preset. */
	inline bool MatchesFileFilter(const std::filesystem::path& relative, FileFilter filter)
	{
		if (relative.empty() || relative.has_root_path() || std::ranges::any_of(relative, [](const auto& part) { return part == ".."; }) || relative.extension() != ".json")
			return false;
		const bool baseline = IsBaselineFile(relative);
		const bool scene = IsSceneFile(relative);
		const bool record = IsRecordFile(relative);
		switch (filter) {
		case FileFilter::Baseline:
			return baseline;
		case FileFilter::Scene:
			return scene;
		case FileFilter::Records:
			return record;
		default:
			return baseline || scene || record;
		}
	}
	/** @brief Reads a scene payload's declared feature or its legacy filename suffix. */
	inline std::string SceneFeatureName(const std::filesystem::path& relative, const nlohmann::json& document)
	{
		if (const auto feature = document.find("_feature"); feature != document.end()) {
			if (!feature->is_string())
				return {};
			if (!feature->get_ref<const std::string&>().empty())
				return feature->get<std::string>();
		}
		const auto stem = Util::PathToUtf8(relative.stem());
		const auto split = stem.rfind('_');
		return split == std::string::npos ? std::string{} : stem.substr(split + 1);
	}

	/** @brief Whether a scene document sets a top-level control under one of its old names. */
	inline bool HasAliasOf(std::string_view documentFeature, const json& document, std::string_view feature, std::string_view key)
	{
		bool found = false;
		for (const auto& [name, value] : document.items())
			if (BaselineCompatibility::IsAlias(documentFeature, name) && (documentFeature != feature || name != key))
				VisitSceneTargets(documentFeature, name, value, [&](auto target, auto targetKey, auto) {
					found |= target == feature && targetKey == key;
				});
		return found;
	}

	/** @brief Whether two scene files belong to one pack; legacy packs share a folder and an empty id, so their file name prefix decides. */
	inline bool IsSamePack(std::string_view packId, const std::filesystem::path& file, std::string_view otherPackId, const std::filesystem::path& otherFile)
	{
		const auto prefix = [](const auto& path) {
			const auto stem = Util::PathToUtf8(path.stem());
			return stem.substr(0, stem.rfind('_'));
		};
		return packId == otherPackId && (!packId.empty() || prefix(file) == prefix(otherFile));
	}

	/** @brief Identifies the feature targeted by a baseline or scene document. */
	inline std::string FeatureName(const File& file)
	{
		if (IsBaselineFile(file.relative))
			return BaselineManager::ParseBaselineFeatureName(file.relative);
		return file.document && IsSceneFile(file.relative) ? SceneFeatureName(file.relative, *file.document) : std::string{};
	}

	/** @brief A null destination excludes just that control until the last sibling is removed. */
	inline SettingEditResult RemoveSceneTarget(json& document, const SettingEdit& edit)
	{
		const json::json_pointer pointer(edit.path);
		if (!IsSceneFile(edit.relative) || pointer.empty() || !document.contains(pointer))
			return SettingEditResult::Missing;
		const auto& source = document.at(pointer);
		const auto& current = SceneValue(document, edit.path, edit.targetKey, source);
		if (current != edit.expected || current.type() != edit.expected.type())
			return SettingEditResult::Stale;
		if (!edit.targetKey.empty()) {
			const auto feature = SceneFeatureName(edit.relative, document);
			if (!pointer.parent_pointer().empty() || !IsSplitAlias(feature, pointer.back()) || !current.is_number())
				return SettingEditResult::InvalidValue;
			bool matched = false;
			bool keep = false;
			VisitSceneTargets(feature, pointer.back(), source, [&](auto, auto key, auto) {
				if (key == edit.targetKey)
					matched = true;
				else if (!SceneValue(document, edit.path, key, source).is_null())
					keep = true;
			});
			if (!matched)
				return SettingEditResult::Missing;
			if (keep) {
				document["_metadata"][kSceneOverridesKey][edit.path][edit.targetKey] = nullptr;
				return SettingEditResult::Changed;
			}
		}
		return RemoveSettings(document, std::span(&edit.path, 1)) ? SettingEditResult::Changed : SettingEditResult::Missing;
	}

	/** @brief Checks for feature settings in a baseline or scene document, ignoring metadata. */
	inline bool HasFeatureSettings(const File& file, std::string_view feature)
	{
		if (feature.empty() || !file.document || !file.document->is_object() || FeatureName(file) != feature)
			return false;
		for (const auto& [key, value] : file.document->items())
			if (!key.starts_with('_') && !value.empty())
				return true;
		return false;
	}

	inline constexpr size_t kMaxDocumentDepth = 32;

	/** @brief Flattens setting objects while keeping arrays and scalar values indivisible, and state blends too when atomicBlends. */
	inline void CollectValues(const nlohmann::json& values, const std::string& prefix, PresetActivation::Footprint& result,
		bool root = true, bool atomicBlends = false, size_t depth = 0)
	{
		if (!values.is_object() || (atomicBlends && !root && SceneBlend::IsValid(values))) {
			result[prefix] = values;
			return;
		}
		if (depth >= kMaxDocumentDepth)
			return;
		for (const auto& [key, value] : values.items())
			if (!root || !key.starts_with('_')) {
				nlohmann::json::json_pointer pointer;
				pointer /= key;
				CollectValues(value, prefix + pointer.to_string(), result, false, atomicBlends, depth + 1);
			}
	}

	/** @brief A form key spelled the way scene discovery keys its context, so equivalent spellings share addresses. */
	std::string CanonicalFormKey(const std::string& formKey);

	/** @brief Maps a form key folder to its canonical spelling. */
	using FormKeyCanonicalizer = std::string (*)(const std::string&);

	/** @brief The lowercase address of the first count folders of a scene file, with its Weather or Locations form folder re-spelled by canonicalize. */
	inline std::string SceneContextKey(const std::filesystem::path& folders, size_t count, FormKeyCanonicalizer canonicalize)
	{
		std::vector<std::string> parts;
		for (const auto& part : folders)
			parts.push_back(Util::PathToUtf8(part));
		if (canonicalize && parts.size() > 1 && (parts[0] == "Weather" || parts[0] == "Locations"))
			parts[1] = canonicalize(parts[1]);
		std::string key;
		for (size_t index = 0; index < std::min(count, parts.size()); ++index)
			key += (index ? "/" : "") + parts[index];
		return Util::ToLowerAscii(key);
	}

	struct SceneFallbacks
	{
		PresetActivation::Footprint values;
		std::map<std::string, std::string> neutralOwners;
	};

	/** @brief Returns the exact setting and record addresses a native payload supplies. */
	inline PresetActivation::Footprint Describe(const std::filesystem::path& relative, const nlohmann::json& document,
		FormKeyCanonicalizer canonicalize = nullptr, SceneFallbacks* fallbacks = nullptr)
	{
		PresetActivation::Footprint result;
		if (!document.is_object() || relative.empty() || relative.has_root_path())
			return result;
		const auto first = Util::PathToUtf8(*relative.begin());
		if (first == "Baseline")
			CollectValues(document, "base/" + Util::PathToUtf8(relative.stem()), result, true, true);
		else if (first == "Forms")
			result["record/" + PathKey(relative)] = document;
		else if (IsSceneFile(relative)) {
			const auto featureName = SceneFeatureName(relative, document);
			if (featureName.empty())
				return result;
			const auto folders = relative.parent_path();
			const auto context = SceneContextKey(folders, std::string::npos, canonicalize);
			const auto metadata = document.find("_metadata");
			if (metadata != document.end() && metadata->contains("entryDeletions") && !metadata->at("entryDeletions").is_object())
				return result;
			PresetActivation::Footprint values;
			CollectValues(document, "", values, true, true);
			for (const auto& [path, value] : values) {
				nlohmann::json state{ { "value", value }, { "deleted", false }, { "transition", nullptr } };
				if (metadata != document.end() && metadata->is_object()) {
					for (const auto& [key, field] : { std::pair{ "entryDeletions", "deleted" }, std::pair{ "entryTransitions", "transition" } })
						if (const auto entries = metadata->find(key); entries != metadata->end() && entries->is_object()) {
							const nlohmann::json::json_pointer pointer(path);
							if (entries->contains(pointer))
								state[field] = entries->at(pointer);
						}
				}
				if (!state["deleted"].is_boolean())
					continue;
				const auto prefix = "scene/" + context + "/";
				if (path.find('/', 1) != std::string::npos) {
					result[prefix + featureName + path] = std::move(state);
					continue;
				}
				const auto key = std::string_view(path).substr(1);
				VisitSceneTargets(featureName, key, value, [&](auto target, auto targetKey, auto neutral) {
					auto& entries = fallbacks && (featureName != target || key != targetKey) ? fallbacks->values : result;
					if (featureName != target) {
						state["value"] = SceneValue(document, path, targetKey, value);
						if (state["value"].is_null())
							return;
					}
					const auto address = prefix + std::string(target) + "/" + std::string(targetKey);
					entries.try_emplace(address, state);
					if (neutral) {
						const auto factor = prefix + neutral->featureShortName + "/" + neutral->settingKey;
						if (fallbacks)
							fallbacks->neutralOwners.try_emplace(factor, address);
						else {
							result[factor] = state;
							result[factor]["value"] = 1.0;
						}
					}
				});
			}
			if (metadata != document.end() && metadata->is_object()) {
				const auto depth = static_cast<size_t>(std::distance(folders.begin(), folders.end()));
				const auto owner = SceneContextKey(folders, (first == "Weather" || first == "Locations") && depth > 2 ? depth - 1 : depth, canonicalize);
				for (const auto key : { "timeOfDayEnabled", "targetType" })
					if (metadata->contains(key))
						result["context/" + owner + "/" + key] = metadata->at(key);
			}
		}
		return result;
	}

	/** @brief Compute the same effective scene addresses for discovery and pending pack edits. */
	inline PresetActivation::Footprint DescribePack(std::span<const File> files, FormKeyCanonicalizer canonicalize = nullptr)
	{
		PresetActivation::Footprint result;
		SceneFallbacks fallbacks;
		for (const auto& file : files)
			if (file.document)
				result.merge(Describe(file.relative, *file.document, canonicalize, &fallbacks));
		result.merge(fallbacks.values);
		for (const auto& [factor, owner] : fallbacks.neutralOwners) {
			result[factor] = result.at(owner);
			result[factor]["value"] = 1.0;
		}
		return result;
	}
}
