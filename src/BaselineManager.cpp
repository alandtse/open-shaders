#include "BaselineManager.h"

#include "Feature.h"
#include "FeatureIssues.h"
#include "I18n/I18n.h"
#include "Presets/BaseSettingsCustomization.h"
#include "Presets/BaselineCompatibility.h"
#include "Presets/PresetState.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "SettingsOverrideManager.h"
#include "State.h"
#include "Util.h"
#include "Utils/FileSystem.h"
#include "Utils/SettingsCatalog.h"
#include "Utils/SettingsPatch.h"

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>

using namespace SKSE;

namespace
{
	constexpr size_t MAX_BASELINE_FILE_SIZE = 1024 * 1024;
	constexpr int kBaselineJsonIndent = 2;

	/** @brief Parses a Baseline file without the discovery-time filename and sanitization passes. */
	std::optional<json> ReadBaselineDocument(const std::filesystem::path& path)
	{
		return Util::FileHelpers::ReadJsonObject(path, "Baseline file", MAX_BASELINE_FILE_SIZE);
	}

	/** @brief Tooltip line naming the file a preset notice is about. */
	std::string NoticeFileLine(const std::string& filePath)
	{
		return I18n::GetSingleton()->Format("menu.issues.notice_file", { { "path", filePath } }, "File: {path}");
	}
}

size_t BaselineManager::DiscoverFiles()
{
	FeatureIssues::ClearPresetFileNotices();
	files.clear();
	featureFileMap.clear();
	++revision;

	// Each enabled pack in layering order: later files win merge conflicts.
	for (const auto& packId : UnifiedPresetCatalog::GetSingleton().GetBaselinePackIds()) {
		missingSettings.erase(packId);
		const auto first = files.size();
		const auto* pack = UnifiedPresetCatalog::GetSingleton().FindPack(packId);
		if (pack && pack->source == UnifiedPresetCatalog::SourceKind::LegacyBaseline) {
			for (const auto& legacy : SettingsOverrideManager::GetSingleton()->GetBaselinePacks()) {
				if (legacy.id != packId)
					continue;
				for (const auto& [name, document] : legacy.documents) {
					if (!IsValidDocument(document, pack->rootPath))
						continue;
					BaselineFile file;
					file.packId = packId;
					file.featureName = name;
					file.values = document;
					file.filePath = Util::PathHelpers::ToUtf8(legacy.documentSources.at(name));
					files.push_back(std::move(file));
				}
			}
		} else {
			for (const auto& packPath : Util::PathHelpers::GetUnifiedPackPaths(packId))
				DiscoverDirectory(packPath / UnifiedPresetCatalog::kBaselineSubdir, packId);
		}
		BaselineCompatibility::ResolvePack(files, first);
		for (size_t index = first; index < files.size(); ++index)
			if (!files[index].values.empty())
				featureFileMap[files[index].featureName].push_back(index);
	}

	discovered = true;
	logger::info("Discovered {} Baseline files", files.size());
	return files.size();
}

size_t BaselineManager::DiscoverDirectory(const std::filesystem::path& directory, const std::string& packId)
{
	if (!std::filesystem::exists(directory)) {
		logger::debug("Baseline directory does not exist: {}", Util::PathHelpers::ToUtf8(directory));
		return 0;
	}

	logger::debug("Discovering Baseline files in: {}", Util::PathHelpers::ToUtf8(directory));

	size_t filesProcessed = 0;
	size_t filesLoaded = 0;
	size_t maxFilesToProcess = 1000;  // Prevent processing too many files

	try {
		// Sorted by name so a pack's files layer in the same order on every machine; a later file wins conflicts.
		std::vector<std::filesystem::directory_entry> entries;
		for (const auto& entry : std::filesystem::directory_iterator(directory)) {
			// Safety check to prevent infinite loops or DoS
			if (entries.size() >= maxFilesToProcess) {
				logger::warn("Reached maximum file processing limit ({}), stopping discovery", maxFilesToProcess);
				break;
			}
			entries.push_back(entry);
		}
		std::ranges::sort(entries, {}, [](const auto& entry) { return entry.path().filename(); });
		const auto roots = Util::PathHelpers::GetUnifiedPackPaths(packId);

		for (const auto& entry : entries) {
			filesProcessed++;

			// Skip if not a regular file or not a JSON file
			if (!entry.is_regular_file() || entry.path().extension() != ".json") {
				continue;
			}
			const auto relative = std::filesystem::path(UnifiedPresetCatalog::kBaselineSubdir) / entry.path().filename();
			if (PresetState::FindFirstExistingPayload(roots, relative).lexically_normal() != entry.path().lexically_normal())
				continue;

			// Check filename length to prevent overly long names
			std::string filename = Util::PathHelpers::ToUtf8(entry.path().filename());
			if (filename.length() > MAX_STRING_LENGTH) {
				logger::warn("Skipping Baseline file with overly long name: {}", filename.substr(0, 50) + "...");
				continue;
			}

			// Skip hidden files or files starting with special characters
			if (filename.empty() || filename[0] == '.' || filename[0] == '~') {
				logger::debug("Skipping hidden/temporary file: {}", filename);
				continue;
			}

			// Pack files are per-feature only; this is what keeps Advanced/General/Menu keys (e.g. compiler threads) unshippable.
			// Checked against the build rather than load state: discovery runs before features load at boot.
			const auto featureName = Feature::CurrentShortName(ParseBaselineFeatureName(entry.path()));
			if (!Feature::IsFeatureKnown(featureName)) {
				const auto path = Util::PathHelpers::ToUtf8(entry.path());
				logger::warn("Baseline file {} targets '{}', which is not a feature in this build; skipping", path, featureName);
				const auto message = [packId, featureName] {
					return I18n::GetSingleton()->Format("menu.issues.notice_missing_feature", { { "preset", packId }, { "feature", featureName } },
						"{preset}: skipped {feature}, which this version doesn't have.");
				};
				FeatureIssues::AddPresetNotice({ .message = message, .details = [path] { return NoticeFileLine(path); } });
				continue;
			}

			try {
				auto baselineFile = LoadFile(entry.path(), packId);
				if (baselineFile && !baselineFile->enabled) {
					logger::info("Skipping Baseline file {}: its _metadata disables it", Util::PathHelpers::ToUtf8(entry.path()));
				} else if (baselineFile) {
					if (baselineFile->values.empty())
						continue;
					files.push_back(std::move(*baselineFile));
					filesLoaded++;
					logger::debug("Loaded Baseline file: {} for {}", packId, files.back().featureName);
				} else {
					ReportFailure(packId, featureName, "The file is damaged or not a valid preset file.", entry.path());
				}
			} catch (const std::exception& e) {
				logger::warn("Error loading Baseline file {}: {}", Util::PathHelpers::ToUtf8(entry.path()), e.what());
				ReportFailure(packId, featureName, e.what(), entry.path());
				continue;
			}
		}
	} catch (const std::filesystem::filesystem_error& e) {
		logger::warn("Error accessing Baseline directory: {}", e.what());
	} catch (const std::exception& e) {
		logger::warn("Unexpected error during Baseline discovery: {}", e.what());
	}

	logger::info("Loaded {} Baseline files from {} ({} processed)", filesLoaded, Util::PathHelpers::ToUtf8(directory), filesProcessed);
	return filesProcessed;
}

size_t BaselineManager::ApplyBaselines(const std::string& featureName, json& featureJson, std::span<const std::string> packIds)
{
	if (!discovered) {
		return 0;
	}

	size_t appliedCount = 0;

	// Each file is pruned against the shape the feature started with, not one earlier files have merged into.
	const json canonicalShape = featureJson;
	auto it = featureFileMap.find(featureName);
	if (it != featureFileMap.end()) {
		auto order = it->second;
		if (!packIds.empty()) {
			order.clear();
			for (const auto& packId : packIds)
				std::ranges::copy_if(it->second, std::back_inserter(order), [&](size_t index) { return files[index].packId == packId; });
		}
		for (size_t index : order) {
			auto& file = files[index];
			PruneUnknownKeys(file, canonicalShape);
			try {
				Util::Settings::MergeSettings(featureJson, file.values);
				appliedCount++;
			} catch (const std::exception& e) {
				logger::warn("Failed to apply Baseline file from {} to {}: {}", file.packId, featureName, e.what());
				ReportFailure(file.packId, featureName, e.what(), Util::PathHelpers::FromUtf8(file.filePath));
			}
		}
	}

	if (appliedCount)
		if (const auto* feature = Feature::FindRegisteredFeatureByShortName(featureName))
			Util::Settings::FillEmptySettingMapEntries(featureJson, canonicalShape, feature->GetSettingMapEntrySchemas());
	return appliedCount;
}

json BaselineManager::BuildCustomizationSources(const json& previous, json* active)
{
	json sources = json::object();
	missingSettings.clear();
	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto add = [&](const std::string& id, const std::string& shortName, const json& values) {
		auto* feature = Feature::FindRegisteredFeatureByShortName(shortName);
		const auto* defaults = feature ? globals::state->GetFeatureDefaults(feature->GetName()) : nullptr;
		if (!defaults || defaults->empty())
			return;
		auto recognized = values;
		const auto mapEntries = feature->GetSettingMapEntrySchemas();
		const auto schema = Util::Settings::BuildSettingsSchema(*defaults, values, mapEntries);
		BaselineCompatibility::PruneSettings(shortName, recognized, schema, missingSettings[id]);
		Util::Settings::FillEmptySettingMapEntries(recognized, *defaults, mapEntries);
		if (!recognized.empty())
			BaseSettingsCustomization::AddSource(sources, id, json{ { feature->GetName(), recognized } });
	};
	for (const auto& pack : catalog.GetPacks()) {
		if (!pack.valid)
			continue;
		std::vector<BaselineFile> suppliers;
		std::vector<std::string> unreadable;
		bool targetUnreadable = false;
		if (pack.source == UnifiedPresetCatalog::SourceKind::LegacyBaseline) {
			for (const auto& legacy : SettingsOverrideManager::GetSingleton()->GetBaselinePacks())
				if (legacy.id == pack.id) {
					for (const auto& [name, key] : legacy.retiredKeys)
						missingSettings[pack.id][name].insert(key);
					for (const auto& [name, values] : legacy.documents)
						suppliers.push_back({ .featureName = name, .values = values });
				}
		} else {
			const auto roots = catalog.GetPackRoots(pack.id);
			for (const auto& root : roots) {
				const auto directory = root / "Baseline";
				std::error_code error;
				if (!std::filesystem::exists(directory, error) && !error)
					continue;
				std::vector<std::filesystem::path> paths;
				for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
					std::error_code typeError;
					if ((it->is_regular_file(typeError) || typeError) && it->path().extension() == ".json" && Feature::IsFeatureKnown(Feature::CurrentShortName(ParseBaselineFeatureName(it->path()))))
						paths.push_back(it->path());
				}
				if (error) {
					logger::warn("Could not read Baseline directory {}: {}", Util::PathHelpers::ToUtf8(directory), error.message());
					for (auto* feature : Feature::GetFeatureList())
						unreadable.push_back(feature->GetName());
				}
				std::ranges::sort(paths);
				for (const auto& path : paths) {
					const auto relative = std::filesystem::path("Baseline") / path.filename();
					if (PresetState::FindFirstExistingPayload(roots, relative).lexically_normal() != path.lexically_normal())
						continue;
					auto file = LoadFile(path, pack.id);
					if (file) {
						if (file->enabled)
							suppliers.push_back(std::move(*file));
						continue;
					}
					const auto name = Feature::CurrentShortName(ParseBaselineFeatureName(path));
					if (auto* feature = Feature::FindRegisteredFeatureByShortName(name))
						unreadable.push_back(feature->GetName());
					targetUnreadable |= name == BaselineCompatibility::kTargetFeature;
					if (name == BaselineCompatibility::kSourceFeature)
						if (auto* feature = Feature::FindRegisteredFeatureByShortName(std::string(BaselineCompatibility::kTargetFeature)))
							unreadable.push_back(feature->GetName());
				}
			}
		}
		BaselineCompatibility::ResolvePack(suppliers);
		// The damaged file may set these itself, so aliases must not replace its recorded values.
		if (targetUnreadable)
			std::erase_if(suppliers, [](const auto& file) { return file.featureName == BaselineCompatibility::kTargetFeature; });
		for (const auto& file : suppliers)
			add(pack.id, file.featureName, file.values);
		for (const auto& [name, disabled] : pack.disableAtBoot)
			BaseSettingsCustomization::AddSource(sources, pack.id, json{ { "Disable at Boot", { { name, disabled } } } });
		if (!unreadable.empty())
			BaseSettingsCustomization::KeepSupplier(sources, previous, pack.id, unreadable, std::ranges::contains(catalog.GetBaselinePackIds(), pack.id) ? active : nullptr);
	}
	return sources;
}

const BaselineManager::MissingSettings& BaselineManager::GetMissingSettings(const std::string& packId) const
{
	static const MissingSettings empty;
	const auto found = missingSettings.find(packId);
	return found == missingSettings.end() ? empty : found->second;
}

json BaselineManager::BuildFeatureBaseline(const std::string& featureName, const json& known, std::string_view packId)
{
	json result = json::object();
	const auto found = featureFileMap.find(featureName);
	if (found == featureFileMap.end())
		return result;
	for (const auto index : found->second) {
		auto& file = files[index];
		if (!packId.empty() && file.packId != packId)
			continue;
		PruneUnknownKeys(file, known);
		Util::Settings::MergeSettings(result, file.values);
	}
	if (auto* feature = Feature::FindRegisteredFeatureByShortName(featureName))
		if (const auto* defaults = globals::state->GetFeatureDefaults(feature->GetName()))
			Util::Settings::FillEmptySettingMapEntries(result, *defaults, feature->GetSettingMapEntrySchemas());
	return result;
}

std::vector<const BaselineManager::BaselineFile*> BaselineManager::GetFeatureFiles(const std::string& featureName) const
{
	std::vector<const BaselineFile*> result;

	auto it = featureFileMap.find(featureName);
	if (it != featureFileMap.end()) {
		for (size_t index : it->second) {
			result.push_back(&files[index]);
		}
	}

	return result;
}

bool BaselineManager::HasFeatureFiles(const std::string& featureName) const
{
	if (!discovered) {
		return false;
	}

	auto it = featureFileMap.find(featureName);
	return it != featureFileMap.end() && !it->second.empty();
}

bool BaselineManager::HasSettings(const std::string& featureName, std::span<const std::string> keys) const
{
	if (!discovered)
		return false;
	return std::ranges::any_of(files, [&](const auto& file) {
		return (featureName.empty() || file.featureName == featureName) && file.enabled &&
		       !file.values.empty() && IsApplicable(file) && (keys.empty() || std::ranges::any_of(keys, [&](const auto& key) { return file.values.contains(key); }));
	});
}

void BaselineManager::Refresh()
{
	discovered = false;
	DiscoverFiles();
}

std::unique_ptr<BaselineManager::BaselineFile> BaselineManager::LoadFile(const std::filesystem::path& filePath, const std::string& packId)
{
	const auto fileJson = ReadBaselineDocument(filePath);
	if (!fileJson || !IsValidDocument(*fileJson, filePath))
		return nullptr;

	auto baselineFile = std::make_unique<BaselineFile>();
	baselineFile->packId = packId;
	baselineFile->featureName = Feature::CurrentShortName(ParseBaselineFeatureName(filePath));
	assert(Feature::IsFeatureKnown(baselineFile->featureName));
	baselineFile->filePath = Util::PathHelpers::ToUtf8(filePath);

	// ValidateFormat has checked the metadata fields' types and lengths.
	if (const auto metadata = fileJson->find("_metadata"); metadata != fileJson->end()) {
		baselineFile->version = metadata->value("version", "");
		baselineFile->description = metadata->value("description", "");
		baselineFile->enabled = metadata->value("enabled", true);
	}

	const auto* feature = Feature::FindRegisteredFeatureByShortName(baselineFile->featureName);
	baselineFile->values = SanitizeJsonData(*fileJson, feature ? feature->GetSettingMapEntrySchemas() : json{});
	Util::Settings::EraseMetadataKeys(baselineFile->values);
	return baselineFile;
}

bool BaselineManager::ValidateFormat(const json& fileJson, const std::string& filePath)
{
	try {
		// Basic validation - must be an object
		if (!fileJson.is_object()) {
			if (!filePath.empty()) {
				logger::warn("Baseline file must contain a JSON object: {}", filePath);
			}
			return false;
		}

		// Check object size limits
		if (fileJson.size() > MAX_OBJECT_SIZE) {
			if (!filePath.empty()) {
				logger::warn("Baseline file contains too many top-level properties (max {}): {}", MAX_OBJECT_SIZE, filePath);
			}
			return false;
		}

		// Must have at least one non-metadata field
		bool hasNonMetadata = false;
		for (const auto& [key, value] : fileJson.items()) {
			if (key.length() == 0 || key[0] != '_') {
				hasNonMetadata = true;
				break;
			}
		}

		if (!hasNonMetadata) {
			if (!filePath.empty()) {
				logger::warn("Baseline file contains only metadata, no settings: {}", filePath);
			}
			return false;
		}

		// Validate metadata section if present
		if (fileJson.contains("_metadata")) {
			const auto& metadata = fileJson["_metadata"];
			if (!metadata.is_object()) {
				if (!filePath.empty()) {
					logger::warn("_metadata must be an object in Baseline file: {}", filePath);
				}
				return false;
			}

			// Validate metadata fields
			for (const auto& [key, value] : metadata.items()) {
				if (key == "version" || key == "description") {
					if (!value.is_string()) {
						if (!filePath.empty()) {
							logger::warn("Metadata field '{}' must be a string in Baseline file: {}", key, filePath);
						}
						return false;
					}
					if (value.get<std::string>().length() > MAX_STRING_LENGTH) {
						if (!filePath.empty()) {
							logger::warn("Metadata field '{}' too long (max {} chars) in Baseline file: {}", key, MAX_STRING_LENGTH, filePath);
						}
						return false;
					}
				} else if (key == "enabled") {
					if (!value.is_boolean()) {
						if (!filePath.empty()) {
							logger::warn("Metadata field 'enabled' must be a boolean in Baseline file: {}", filePath);
						}
						return false;
					}
				} else if (key == "modName") {
					// Allow modName in metadata but validate it
					if (!value.is_string()) {
						if (!filePath.empty()) {
							logger::warn("Metadata field 'modName' must be a string in Baseline file: {}", filePath);
						}
						return false;
					}
				} else {
					// Unknown metadata field - warn but don't fail
					if (!filePath.empty()) {
						logger::warn("Unknown metadata field '{}' in Baseline file: {}", key, filePath);
					}
				}
			}
		}

		return true;

	} catch (const json::exception& e) {
		if (!filePath.empty()) {
			logger::warn("JSON error during validation of Baseline file {}: {}", filePath, e.what());
		}
		return false;
	} catch (const std::exception& e) {
		if (!filePath.empty()) {
			logger::warn("Error during validation of Baseline file {}: {}", filePath, e.what());
		}
		return false;
	}
}

bool BaselineManager::ValidateJsonDataTypes(const json& jsonData, const std::string& path, const std::string& filePath, size_t depth)
{
	try {
		// Counted rather than read off the path, which arrays extend without a dot: this recursion is the stack.
		if (depth > MAX_JSON_DEPTH) {
			if (!filePath.empty()) {
				logger::warn("JSON nesting too deep at '{}' (max {}) in Baseline file: {}", path, MAX_JSON_DEPTH, filePath);
			}
			return false;
		}

		if (jsonData.is_object()) {
			if (jsonData.size() > MAX_OBJECT_SIZE) {
				if (!filePath.empty()) {
					logger::warn("JSON object too large at '{}' (max {} properties) in Baseline file: {}", path, MAX_OBJECT_SIZE, filePath);
				}
				return false;
			}

			for (const auto& [key, value] : jsonData.items()) {
				// Validate key length
				if (key.length() > MAX_STRING_LENGTH) {
					if (!filePath.empty()) {
						logger::warn("JSON property name too long at '{}' (max {} chars) in Baseline file: {}", path + "." + key, MAX_STRING_LENGTH, filePath);
					}
					return false;
				}

				// Recursively validate value
				std::string newPath = path.empty() ? key : path + "." + key;
				if (!ValidateJsonDataTypes(value, newPath, filePath, depth + 1)) {
					return false;
				}
			}
		} else if (jsonData.is_array()) {
			if (jsonData.size() > MAX_ARRAY_SIZE) {
				if (!filePath.empty()) {
					logger::warn("JSON array too large at '{}' (max {} elements) in Baseline file: {}", path, MAX_ARRAY_SIZE, filePath);
				}
				return false;
			}

			for (size_t i = 0; i < jsonData.size(); ++i) {
				std::string newPath = path + "[" + std::to_string(i) + "]";
				if (!ValidateJsonDataTypes(jsonData[i], newPath, filePath, depth + 1)) {
					return false;
				}
			}
		} else if (jsonData.is_string()) {
			if (jsonData.get<std::string>().length() > MAX_STRING_LENGTH) {
				if (!filePath.empty()) {
					logger::warn("JSON string too long at '{}' (max {} chars) in Baseline file: {}", path, MAX_STRING_LENGTH, filePath);
				}
				return false;
			}
		} else if (jsonData.is_number()) {
			double value = jsonData.get<double>();
			if (value > MAX_NUMERIC_VALUE || value < MIN_NUMERIC_VALUE) {
				if (!filePath.empty()) {
					logger::warn("JSON numeric value out of range at '{}' ({} to {}) in Baseline file: {}", path, MIN_NUMERIC_VALUE, MAX_NUMERIC_VALUE, filePath);
				}
				return false;
			}

			// Check for NaN and infinity
			if (std::isnan(value) || std::isinf(value)) {
				if (!filePath.empty()) {
					logger::warn("JSON numeric value is NaN or infinity at '{}' in Baseline file: {}", path, filePath);
				}
				return false;
			}
		}
		// Boolean and null values are always valid

		return true;

	} catch (const json::exception& e) {
		if (!filePath.empty()) {
			logger::warn("JSON error during data type validation at '{}' in Baseline file {}: {}", path, filePath, e.what());
		}
		return false;
	} catch (const std::exception& e) {
		if (!filePath.empty()) {
			logger::warn("Error during data type validation at '{}' in Baseline file {}: {}", path, filePath, e.what());
		}
		return false;
	}
}

json BaselineManager::SanitizeJsonData(const json& jsonData, const json& mapEntries)
{
	try {
		json sanitized = jsonData;

		// Remove any potentially dangerous keys that start with system prefixes
		std::vector<std::string> dangerousPrefixes = { "__", "System", "Windows", "HKEY_", "C:\\" };

		std::function<void(json&, bool)> sanitizeRecursive = [&](json& data, bool namedEntries) {
			if (data.is_object()) {
				auto it = data.begin();
				while (it != data.end()) {
					const std::string& key = it.key();

					// Check for dangerous key prefixes
					bool isDangerous = false;
					for (const auto& prefix : dangerousPrefixes) {
						if (key.length() >= prefix.length() &&
							key.substr(0, prefix.length()) == prefix) {
							isDangerous = true;
							break;
						}
					}

					if (isDangerous && !namedEntries) {
						logger::warn("Removing potentially dangerous key from file: {}", key);
						it = data.erase(it);
					} else {
						// Recursively sanitize the value
						sanitizeRecursive(it.value(), &data == &sanitized && mapEntries.contains(key));
						++it;
					}
				}
			} else if (data.is_array()) {
				for (auto& element : data) {
					sanitizeRecursive(element, false);
				}
			} else if (data.is_string()) {
				// Lengths and numeric ranges were checked by ValidateJsonDataTypes; only control characters remain to strip.
				auto& str = data.get_ref<std::string&>();
				std::erase_if(str, [](char c) { return c >= 0 && c < 32 && c != '\t' && c != '\n' && c != '\r'; });
			}
		};

		sanitizeRecursive(sanitized, false);
		return sanitized;

	} catch (const std::exception& e) {
		logger::warn("Error during JSON sanitization: {}", e.what());
		return json::object();  // Return empty object on error
	}
}

void BaselineManager::PruneUnknownKeys(BaselineFile& file, const json& featureJson)
{
	// The merge would carry unknown keys through silently; an empty target has no shape to prune against.
	if (!featureJson.is_object() || featureJson.empty())
		return;
	auto* feature = Feature::FindRegisteredFeatureByShortName(file.featureName);
	const auto schema = Util::Settings::BuildSettingsSchema(featureJson, file.values, feature ? feature->GetSettingMapEntrySchemas() : json{});
	const auto pruned = BaselineCompatibility::PruneSettings(file.featureName, file.values, schema, missingSettings[file.packId]);
	if (pruned.empty())
		return;
	std::string keys;
	for (const auto& key : pruned)
		keys += (keys.empty() ? "" : ", ") + key;
	logger::warn("Invalid setting values in Baseline file from {} to {}: {}", file.packId, file.featureName, keys);
	const auto message = [feature, packId = file.packId, featureName = file.featureName] {
		return I18n::GetSingleton()->Format("menu.issues.notice_skipped_settings",
			{ { "preset", packId }, { "feature", feature ? feature->GetDisplayName() : featureName } },
			"{preset}: skipped some outdated {feature} settings.");
	};
	const auto details = [keys, path = file.filePath] {
		return std::format("{}\n{}", NoticeFileLine(path),
			I18n::GetSingleton()->Format("menu.issues.notice_skipped_list", { { "settings", keys } }, "Skipped: {settings}"));
	};
	FeatureIssues::AddPresetNotice({ .message = message, .details = details });
}

void BaselineManager::ReportFailure(const std::string& packId, const std::string& featureName, const std::string& errorMessage,
	const std::filesystem::path& filePath)
{
	FeatureIssues::FeatureFileInfo fileInfo;
	fileInfo.featureName = featureName;

	std::error_code ec;
	if (!filePath.empty() && std::filesystem::exists(filePath, ec)) {
		const auto* pack = UnifiedPresetCatalog::GetSingleton().FindPack(packId);
		fileInfo.hasINI = !pack || pack->source != UnifiedPresetCatalog::SourceKind::LegacyBaseline;
		fileInfo.iniPath = Util::PathHelpers::ToUtf8(filePath);

		fileInfo.latestTimestamp = std::filesystem::last_write_time(filePath, ec);
		fileInfo.latestTimestampFile = Util::PathHelpers::ToUtf8(filePath);
		fileInfo.timestampDisplay = ec ? "Unknown" : FeatureIssues::FormatFileTimestamp(fileInfo.latestTimestamp);
	}

	FeatureIssues::AddFeatureIssue(
		packId + "_" + featureName,  // Combined name as shortName
		"unknown",                   // version
		errorMessage,
		FeatureIssues::FeatureIssueInfo::IssueType::BASELINE_FAILED,
		fileInfo);
}

bool BaselineManager::IsApplicable(const BaselineFile& info) const
{
	const auto* feature = Feature::FindFeatureByShortName(info.featureName);
	return feature && feature->UsesMainSettings();
}

bool BaselineManager::IsValidDocument(const json& document, const std::filesystem::path& filePath)
{
	const auto path = Util::PathHelpers::ToUtf8(filePath);
	return ValidateFormat(document, path) && ValidateJsonDataTypes(document, "", path);
}

std::filesystem::path BaselineManager::GetExportDestination(const std::string& packName, const std::string& featureName) const
{
	const auto safeName = Util::FileHelpers::SanitizeFileName(packName);
	if (safeName.empty()) {
		return {};
	}
	// Resolves through the Data (VFS) path so new files land in the MO2 overwrite folder.
	return Util::PathHelpers::GetUnifiedPackPath(safeName) / UnifiedPresetCatalog::kBaselineSubdir / std::format("{}.json", featureName);
}

std::optional<json> BaselineManager::ReadExportTarget(const std::filesystem::path& destination)
{
	std::error_code ec;
	if (!std::filesystem::exists(destination, ec)) {
		return json::object();
	}
	return ReadBaselineDocument(destination);
}

bool BaselineManager::ExportSettings(const std::string& packName, const std::string& featureName,
	std::span<const std::string> settingPaths, const json& featureSettings, std::span<const std::string> removePaths)
{
	const auto destination = GetExportDestination(packName, featureName);
	auto* feature = Feature::FindFeatureByShortName(featureName);
	if (destination.empty() || (settingPaths.empty() && removePaths.empty()) || !feature || !feature->UsesMainSettings()) {
		return false;
	}
	const auto packId = Util::FileHelpers::SanitizeFileName(packName);
	if (!UnifiedPresetCatalog::GetSingleton().PreparePackExport(packId))
		return false;

	const auto available = Util::Settings::GetExportSettings(featureName, featureSettings);
	for (const auto& paths : { settingPaths, removePaths }) {
		for (const auto& path : paths) {
			if (std::ranges::find(available, path, &Util::Settings::ExportSetting::path) == available.end()) {
				logger::error("Cannot export unknown setting '{}' of {}", path, featureName);
				return false;
			}
		}
	}

	const auto selected = Util::Settings::SelectSettingPaths(featureSettings, { settingPaths.begin(), settingPaths.end() });
	if (selected.empty() && !settingPaths.empty()) {
		return false;
	}

	// Merge into an existing file of the same name so repeated exports accumulate rather than truncate,
	// reading it raw so any _metadata the author wrote survives.
	auto document = ReadExportTarget(destination);
	if (!document) {
		logger::error("Refusing to overwrite unreadable Baseline file {}", Util::PathHelpers::ToUtf8(destination));
		return false;
	}
	for (const auto& path : removePaths) {
		Util::Settings::EraseSettingPath(*document, json::json_pointer(path));
	}
	document->update(selected, true);

	if (!IsValidDocument(*document, destination)) {
		return false;
	}

	const auto packRoot = destination.parent_path().parent_path();
	Util::FileHelpers::EnsureDirectoryExists(destination.parent_path());
	if (!UnifiedPresetCatalog::EnsureBaselineManifest(packRoot, packName)) {
		return false;
	}

	// Atomic so a failed export cannot leave a pack's Baseline file truncated.
	if (!Util::FileHelpers::WriteJsonAtomically(destination, *document, kBaselineJsonIndent, "Baseline file")) {
		return false;
	}

	logger::info("Exported {} setting(s) of {} to {}, removed {}", settingPaths.size(), featureName, Util::PathHelpers::ToUtf8(destination), removePaths.size());
	return true;
}
