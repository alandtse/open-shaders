#pragma once

#include "BaselineCompatibility.h"
#include "BaselineManager.h"
#include "PresetActivation.h"
#include "Utils/SceneBlend.h"
#include "Utils/SettingsPatch.h"

#include <cmath>
#include <map>
#include <set>

namespace PresetContent
{
	using BaselineCompatibility::VisitTargets;
	using Selection = std::map<std::filesystem::path, std::vector<std::string>>;

	/** @brief Imports a saved scene's top-level assignments, keeping precedence local to its period. */
	inline nlohmann::json ResolveSceneEntries(const nlohmann::json& entries, bool ignorePeriod = false)
	{
		using namespace BaselineCompatibility;
		const auto topLevel = [](const json& item, std::string_view feature) {
			const auto name = item.find("feature");
			return name != item.end() && name->is_string() && name->get_ref<const std::string&>() == feature &&
			       item.contains("setting") && item.at("setting").is_string() &&
			       (!item.contains("path") || (item.at("path").is_array() && item.at("path").empty())) &&
			       item.contains("value") && item.at("value").is_number() &&
			       (!item.contains("originalValue") || item.at("originalValue").is_number());
		};
		const auto period = [ignorePeriod](const json& item) -> std::string_view {
			const auto found = item.find("period");
			return !ignorePeriod && found != item.end() && found->is_string() ? found->get_ref<const std::string&>() : std::string_view{};
		};
		std::set<std::pair<std::string_view, std::string_view>> supplied;
		for (const auto& item : entries)
			if (topLevel(item, kTargetFeature))
				supplied.emplace(period(item), item.at("setting").get_ref<const std::string&>());

		auto result = json::array();
		for (const auto& item : entries) {
			if (!topLevel(item, kSourceFeature)) {
				result.push_back(item);
				continue;
			}
			VisitTargets(kSourceFeature, item.at("setting").get_ref<const std::string&>(), [&](auto feature, auto key, bool neutral) {
				if (feature == kTargetFeature && supplied.contains({ period(item), key }))
					return;
				auto& translated = result.emplace_back(item);
				translated["feature"] = feature;
				translated["setting"] = key;
				if (neutral) {
					translated["value"] = 1.0;
					if (translated.contains("originalValue"))
						translated["originalValue"] = 1.0;
				}
			});
		}
		return result;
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
		Conflict,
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
	};

	/** @brief Lists primary payload files without requiring the preset to be enabled. */
	std::vector<File> List(const std::string& packId);
	/** @brief Reads one value using its registered numeric type when available. */
	nlohmann::json EditableValue(const File& file, const std::string& path);
	inline constexpr auto kSceneDefaultsKey = "entryDefaults";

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

	/** @brief Identifies the feature targeted by a baseline or scene document. */
	inline std::string FeatureName(const File& file)
	{
		if (IsBaselineFile(file.relative))
			return BaselineManager::ParseBaselineFeatureName(file.relative);
		return file.document && IsSceneFile(file.relative) ? SceneFeatureName(file.relative, *file.document) : std::string{};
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

	/** @brief Returns the exact setting and record addresses a native payload supplies. */
	inline PresetActivation::Footprint Describe(const std::filesystem::path& relative, const nlohmann::json& document,
		FormKeyCanonicalizer canonicalize = nullptr, PresetActivation::Footprint* fallbacks = nullptr)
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
				const auto prefix = "scene/" + context + "/";
				if (path.find('/', 1) != std::string::npos) {
					result[prefix + featureName + path] = std::move(state);
					continue;
				}
				const auto key = std::string_view(path).substr(1);
				VisitTargets(featureName, key, [&](auto target, auto targetKey, bool neutral) {
					auto& entries = fallbacks && (featureName != target || key != targetKey) ? *fallbacks : result;
					if (neutral && value.is_number())
						state["value"] = 1.0;
					entries.try_emplace(prefix + std::string(target) + "/" + std::string(targetKey), state);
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
}
