#include "UnifiedPresetCatalog.h"
#include "PCH.h"

#include "BaselineManager.h"
#include "CSEditor/FormEditSources.h"
#include "CSEditor/SceneManager/PresetExportTransaction.h"
#include "CSEditor/SceneManager/SceneManager.h"
#include "CSEditor/SceneManager/SceneSettingsInternal.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "CSEditor/SceneManager/SceneSettingsUI.h"
#include "CSEditor/WeatherUtils.h"
#include "Feature.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu/ThemeManager.h"
#include "PostProcessingMode.h"
#include "Presets/PostProcessingPresets.h"
#include "Presets/PresetCompatibility.h"
#include "Presets/PresetContent.h"
#include "Presets/PresetPreferences.h"
#include "Presets/PresetState.h"
#include "SettingsOverrideManager.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Notifications.h"
#include "Utils/PathKey.h"
#include "Utils/UI.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <ranges>
#include <span>
#include <stb_image.h>
#include <vector>

using json = nlohmann::json;

namespace
{
	/// Where older builds kept the active pack state, read once if SettingsUser.json has none yet.
	constexpr const char* kLegacyActiveStateFileName = "_active.json";
	/// Matches State::Save, so a state write leaves the file formatted as the user config always is.
	constexpr int kUserSettingsIndent = 1;
	constexpr const char* kBaselinePackIdsKey = "baselinePackIds";
	constexpr const char* kEnabledScenePackIdsKey = "enabledScenePackIds";
	constexpr const char* kLegacyMetaFileName = "preset.json";
	constexpr size_t kMaxDescriptionLength = 400;
	constexpr std::string_view kTruncationSuffix = "...";
	constexpr size_t kMaxScreenshots = 12;
	constexpr int kRgbaChannels = 4;

	using Util::ToLower;

	constexpr const char* kPipelineRevisionKey = "pipelineRevision";
	using PresetActivation::IsDefaultPackId;
	using PresetActivation::kPipelineKey;

	/** @brief Whether every feature runs on this game version and has its .ini on disk. Features are not loaded yet when packs are picked at boot. */
	bool AreFeaturesInstalled(const std::vector<std::string>& shortNames)
	{
		return std::ranges::all_of(shortNames, [](const std::string& shortName) {
			std::error_code ec;
			return std::ranges::contains(Feature::GetFeatureList(), shortName, &Feature::GetShortName) &&
			       std::filesystem::exists(Util::PathHelpers::GetFeatureIniPath(shortName), ec);
		});
	}

	/** @brief Whether startup may enable a pack the user has not applied. */
	bool CanApplyAutomatically(const UnifiedPresetCatalog::PackInfo& pack)
	{
		return pack.compat.versionGap != PresetCompatibility::VersionGap::Major && AreFeaturesInstalled(pack.requiredFeatures);
	}

	/** @brief The Effects 11 preset id a pack switches to, read off the form of its id. */

	std::string GetPayloadPresetId(const std::string& packId)
	{
		const auto* pack = UnifiedPresetCatalog::GetSingleton().FindPack(packId);
		return pack && pack->provider ? pack->provider->GetPresetId(packId) : std::string{};
	}

	std::filesystem::path ResolveRelative(const std::filesystem::path& root, const std::string& rel)
	{
		if (rel.empty())
			return {};
		auto path = root / Util::PathHelpers::FromUtf8(rel);
		std::error_code ec;
		return std::filesystem::exists(path, ec) ? path : std::filesystem::path{};
	}

	/** @brief The first candidate that exists under root, or an empty path. */
	std::filesystem::path FindFirstExisting(const std::filesystem::path& root, std::span<const char* const> candidates)
	{
		for (const char* name : candidates) {
			if (auto path = ResolveRelative(root, name); !path.empty())
				return path;
		}
		return {};
	}

	std::filesystem::path ResolvePackDirectory(const UnifiedPresetCatalog::PackInfo& pack)
	{
		const auto manifest = Util::FileHelpers::ResolveExistingFile(pack.source == UnifiedPresetCatalog::SourceKind::UnifiedPack ?
																		 UnifiedPresetCatalog::GetPackManifestPath(pack.rootPath) :
																		 pack.rootPath / "enbseries.ini");
		if (!manifest.empty())
			return manifest.parent_path();
		std::error_code error;
		for (std::filesystem::recursive_directory_iterator it(pack.rootPath, error), end; !error && it != end; it.increment(error)) {
			std::error_code entryError;
			if (!it->is_regular_file(entryError) || entryError)
				continue;
			auto resolved = Util::FileHelpers::ResolveExistingFile(it->path());
			if (resolved.empty())
				continue;
			for (const auto& component : it->path().lexically_relative(pack.rootPath)) {
				(void)component;
				resolved = resolved.parent_path();
			}
			if (Util::IEquals(Util::PathHelpers::ToUtf8(resolved.filename()), Util::PathHelpers::ToUtf8(pack.rootPath.filename())))
				return resolved;
		}
		return {};
	}

	/** @brief The manifest's declared preset type, matched case-insensitively; null when absent or unrecognized. */
	std::optional<UnifiedPresetCatalog::PresetType> ReadPresetType(const json& manifest, const std::string& packId)
	{
		using PresetType = UnifiedPresetCatalog::PresetType;
		const auto it = manifest.find(UnifiedPresetCatalog::kPresetTypeKey);
		if (it == manifest.end())
			return std::nullopt;
		if (it->is_string()) {
			for (auto type : { PresetType::CS, PresetType::E11, PresetType::Baseline })
				if (Util::IEquals(it->get_ref<const std::string&>(), UnifiedPresetCatalog::GetPresetTypeName(type)))
					return type;
		}
		logger::warn("[Presets] Pack '{}' has unknown type '{}'; grouping by detected payloads", packId, it->dump());
		return std::nullopt;
	}

	/** @brief Whether an id from persisted state is a plain pack folder name, never a path or an orphan id. */
	bool IsPackFolderId(std::string_view id)
	{
		return PresetState::IsPackId(id);
	}

	/** @brief A pack folder, the Legacy Effects 11 install, or an orphan Effects 11 preset. */

	bool IsActivePackId(std::string_view id)
	{
		if (IsPackFolderId(id))
			return true;
		for (auto* provider : UnifiedPresetCatalog::GetProviders())
			for (const auto& entry : provider->ScanLibrary())
				if (entry.id == id)
					return true;
		return false;
	}

	/** @brief Feature short names set by a pack's Baseline folder, sorted and de-duplicated; flags a folder that cannot be listed. */
	std::vector<std::string> ListBaselineFeatures(const std::string& packId, bool& unreadable)
	{
		std::vector<std::string> features;
		for (const auto& packPath : Util::PathHelpers::GetUnifiedPackPaths(packId)) {
			std::error_code ec;
			for (std::filesystem::directory_iterator it(packPath / UnifiedPresetCatalog::kBaselineSubdir, ec), end; !ec && it != end; it.increment(ec)) {
				std::error_code typeEc;
				if (!it->is_regular_file(typeEc))
					continue;
				auto name = Feature::CurrentShortName(BaselineManager::ParseBaselineFeatureName(it->path()));
				if (!name.empty())
					features.push_back(std::move(name));
			}
			unreadable |= ec && ec != std::errc::no_such_file_or_directory;
		}
		std::ranges::sort(features);
		features.erase(std::unique(features.begin(), features.end()), features.end());
		return features;
	}

	bool IsImageExtension(const std::filesystem::path& path)
	{
		static constexpr std::array<std::string_view, 6> kImageExtensions = { ".png", ".jpg", ".jpeg", ".webp", ".bmp", ".dds" };
		return std::ranges::contains(kImageExtensions, ToLower(Util::PathHelpers::ToUtf8(path.extension())));
	}

	std::string InferDescriptionFromReadme(const std::filesystem::path& packRoot)
	{
		static constexpr const char* kReadmeNames[] = {
			"ReadMe.txt", "README.txt", "readme.txt", "ReadMe.md", "README.md", "readme.md"
		};
		for (const char* name : kReadmeNames) {
			const auto path = packRoot / name;
			std::ifstream in(path);
			if (!in)
				continue;
			std::string line;
			std::string result;
			while (std::getline(in, line)) {
				// Trim trailing CR from Windows text files.
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line.empty()) {
					if (!result.empty())
						break;
					continue;
				}
				if (!result.empty())
					result += ' ';
				result += line;
				if (result.size() > kMaxDescriptionLength)
					break;
			}
			if (!result.empty()) {
				if (result.size() > kMaxDescriptionLength) {
					size_t length = kMaxDescriptionLength - kTruncationSuffix.size();
					// A cut inside a UTF-8 sequence would leave an unreadable last character
					while (length > 0 && (static_cast<unsigned char>(result[length]) & 0xC0) == 0x80)
						--length;
					result.resize(length);
					result += kTruncationSuffix;
				}
				return result;
			}
		}
		return {};
	}

	/** @brief Fill unset logo, cover and screenshots from conventional file and folder names in the pack root. */
	void InferMissingArtwork(UnifiedPresetCatalog::PackInfo& pack)
	{
		static constexpr const char* kLogoCandidates[] = {
			"logo.png", "logo.jpg", "logo.jpeg", "logo.webp", "logo.dds",
			"preview.png", "preview.jpg", "thumbnail.png", "thumbnail.jpg", "icon.png"
		};
		static constexpr const char* kCoverCandidates[] = {
			"cover.png", "cover.jpg", "cover.jpeg", "cover.webp", "cover.dds",
			"banner.png", "banner.jpg", "header.png", "header.jpg"
		};
		static constexpr const char* kShotDirs[] = {
			"gallery", "screenshots", "images", "previews"
		};

		if (pack.logoPath.empty())
			pack.logoPath = FindFirstExisting(pack.rootPath, kLogoCandidates);
		if (pack.coverPath.empty())
			pack.coverPath = FindFirstExisting(pack.rootPath, kCoverCandidates);

		if (!pack.screenshotPaths.empty())
			return;

		std::error_code ec;
		for (const char* dirName : kShotDirs) {
			const auto dir = pack.rootPath / dirName;
			if (!std::filesystem::is_directory(dir, ec))
				continue;
			for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
				if (std::error_code fileEc; !it->is_regular_file(fileEc) || !IsImageExtension(it->path()))
					continue;
				pack.screenshotPaths.push_back(it->path());
			}
		}

		// Loose images at pack root (skip logo/cover already chosen).
		ec.clear();
		for (std::filesystem::directory_iterator it(pack.rootPath, ec), end; !ec && it != end; it.increment(ec)) {
			if (std::error_code fileEc; !it->is_regular_file(fileEc) || !IsImageExtension(it->path()))
				continue;
			const auto path = it->path();
			if ((!pack.logoPath.empty() && path == pack.logoPath) ||
				(!pack.coverPath.empty() && path == pack.coverPath))
				continue;
			pack.screenshotPaths.push_back(path);
		}

		std::sort(pack.screenshotPaths.begin(), pack.screenshotPaths.end());
		if (pack.screenshotPaths.size() > kMaxScreenshots)
			pack.screenshotPaths.resize(kMaxScreenshots);
	}

	/** @brief A scene folder name from a footprint address, as the user knows it: a form, a period or a scene type. */
	std::string DescribeSceneFolder(const std::string& folder)
	{
		using SSM = SceneSettingsManager;
		if (const auto key = Util::ParseSpid(folder); key.localFormId != 0 && !key.pluginName.empty())
			if (auto* handler = RE::TESDataHandler::GetSingleton())
				if (const auto* form = handler->LookupForm(key.localFormId, key.pluginName))
					return Util::GetFormDisplayName(form->GetFormID());
		for (const auto period : SSM::kPeriods)
			if (Util::IEquals(folder, SSM::GetPeriodName(period)))
				return SSM::GetPeriodDisplayName(period);
		for (const auto& [name, label] : {
				 std::pair{ "InteriorOnly", T("cs_editor.scene_page_group_interior", "Interior") },
				 // The switch between a scene's flat and per-period values, which decides for every pack.
				 std::pair{ SceneSettingsInternal::kTimeOfDayEnabledKey, T("cs_editor.scene_page_group_time_of_day", "Time of Day") },
				 std::pair{ "TimeOfDay", T("cs_editor.scene_page_group_time_of_day", "Time of Day") },
				 std::pair{ "Weather", T("cs_editor.scene_page_group_weather", "Weather") },
				 std::pair{ "Locations", T("cs_editor.scene_page_group_location", "Location") } })
			if (Util::IEquals(folder, name))
				return label;
		return folder;
	}

	/** @brief "Location, WhiterunBreezehome (165A3): Exponential Height Fog, Fog Density" for a footprint address. */
	std::string DescribeAddress(const std::string& address)
	{
		// The first segment is the footprint's own category.
		auto segments = address | std::views::split('/') | std::views::drop(1) | std::ranges::to<std::vector<std::string>>();
		const auto feature = std::ranges::find_if(segments, [](const std::string& segment) { return Feature::FindFeatureByShortName(segment) != nullptr; });
		std::string context;
		for (const auto& folder : std::ranges::subrange(segments.begin(), feature))
			context += (context.empty() ? "" : ", ") + DescribeSceneFolder(folder);
		if (feature == segments.end() || std::next(feature) == segments.end())
			return context;
		const std::vector<std::string> settingPath(std::next(feature), std::prev(segments.end()));
		return std::format("{}: {}, {}", context, SceneSettingsManager::GetFeatureDisplayName(*feature),
			SceneSettingsInternal::GetSceneSettingDisplayName(*feature, settingPath, segments.back()));
	}
}

UnifiedPresetCatalog& UnifiedPresetCatalog::GetSingleton()
{
	static UnifiedPresetCatalog instance;
	return instance;
}

std::filesystem::path UnifiedPresetCatalog::GetPackManifestPath(const std::filesystem::path& packRoot)
{
	auto manifestPath = packRoot / packRoot.filename();
	manifestPath += ".json";
	std::error_code ec;
	if (!std::filesystem::exists(manifestPath, ec) && std::filesystem::exists(packRoot / kLegacyMetaFileName, ec))
		return packRoot / kLegacyMetaFileName;
	return manifestPath;
}

const char* UnifiedPresetCatalog::GetPresetTypeName(PresetType type)
{
	switch (type) {
	case PresetType::E11:
		return "E11";
	case PresetType::Baseline:
		return "Baseline";
	default:
		return "CS";
	}
}

json UnifiedPresetCatalog::ReadPackManifest(const std::filesystem::path& packRoot, std::string* outError)
{
	const auto manifestPath = GetPackManifestPath(packRoot);
	std::string error;
	if (auto manifest = Util::FileHelpers::ReadJsonFile(manifestPath, "preset pack manifest", PresetState::kMaxDocumentBytes, &error)) {
		if (manifest->is_object())
			return std::move(*manifest);
		error = T("menu.presets.manifest_not_object", "not a JSON object");
	}
	if (outError && !error.empty())
		*outError = I18n::GetSingleton()->Format("menu.presets.invalid_manifest",
			{ { "file", Util::PathHelpers::ToUtf8(manifestPath.filename()) }, { "error", error } }, "Invalid {file}: {error}");
	return json::object();
}

bool UnifiedPresetCatalog::IsPipelineNeutralPack(const std::filesystem::path& packRoot)
{
	const auto manifest = ReadPackManifest(packRoot);
	return ReadPresetType(manifest, Util::PathHelpers::ToUtf8(packRoot.filename())) == PresetType::Baseline &&
	       std::ranges::all_of(GetProviders(), [&](auto* provider) { return provider->ResolvePayloadRoot(packRoot, manifest).empty(); });
}

std::vector<PresetProvider*> UnifiedPresetCatalog::GetProviders()
{
	std::vector<PresetProvider*> providers;
	for (auto* feature : Feature::GetFeatureList())
		if (auto* provider = feature->GetPresetProvider())
			providers.push_back(provider);
	return providers;
}

PresetProvider* UnifiedPresetCatalog::FindHandoffProvider(std::string_view featureShortName)
{
	for (auto* provider : GetProviders())
		if (provider->HandlesFeature(featureShortName))
			return provider;
	return nullptr;
}

PresetProvider* UnifiedPresetCatalog::GetPayloadProvider(PresetType type)
{
	for (auto* provider : GetProviders())
		if (!provider->GetBackendId().empty() && Util::IEquals(provider->GetManifestType(), GetPresetTypeName(type)))
			return provider;
	return nullptr;
}

std::optional<std::string> UnifiedPresetCatalog::GetActivePayloadPresetId(const PresetProvider& provider) const
{
	const auto* pack = FindPack(activePackId);
	return pack && pack->provider == &provider ? std::optional(provider.GetPresetId(activePackId)) : std::nullopt;
}

std::vector<std::filesystem::path> UnifiedPresetCatalog::GetPackRoots(const std::string& id) const
{
	const auto* pack = FindPack(id);
	if (pack && pack->source == SourceKind::LegacyScene)
		return { pack->rootPath };
	return id.empty() || id.contains(':') ? std::vector<std::filesystem::path>{} : Util::PathHelpers::GetUnifiedPackPaths(id);
}

bool UnifiedPresetCatalog::IsScenePackEnabled(const std::string& id) const
{
	return std::ranges::find(enabledScenePackIds, id) != enabledScenePackIds.end();
}

std::vector<std::filesystem::path> UnifiedPresetCatalog::GetActivePackRoots() const
{
	std::vector<std::filesystem::path> roots;
	for (const auto& id : enabledScenePackIds | std::views::reverse)
		for (const auto& root : GetPackRoots(id))
			if (std::ranges::find(roots, root) == roots.end())
				roots.push_back(root);
	return roots;
}

std::filesystem::path UnifiedPresetCatalog::GetActivePackRoot() const
{
	const auto roots = GetPackRoots(activePackId);
	return roots.empty() ? std::filesystem::path{} : roots.front();
}

bool UnifiedPresetCatalog::IsSceneFileEnabled(const std::filesystem::path& path) const
{
	for (const auto& id : enabledScenePackIds) {
		const auto* pack = FindPack(id);
		if (pack && pack->source == SourceKind::LegacyScene) {
			if (std::ranges::find(pack->legacySceneFiles, path) != pack->legacySceneFiles.end())
				return true;
			continue;
		}
		const auto roots = GetPackRoots(id);
		for (const auto& root : roots) {
			const auto relative = path.lexically_relative(root);
			if (!relative.empty() && !relative.has_root_path() && *relative.begin() != ".." &&
				PresetState::FindFirstExistingPayload(roots, relative).lexically_normal() == path.lexically_normal())
				return true;
		}
	}
	return false;
}

void UnifiedPresetCatalog::SortLegacySceneFiles(std::vector<std::filesystem::path>& files) const
{
	for (const auto& id : enabledScenePackIds)
		if (const auto* pack = FindPack(id); pack && pack->source == SourceKind::LegacyScene)
			std::ranges::stable_partition(files, [&](const auto& path) { return std::ranges::contains(pack->legacySceneFiles, path); });
}

bool UnifiedPresetCatalog::GetAutomaticPresets() const
{
	return preservedState.value("automaticPresets", json(true)) != false;
}

bool UnifiedPresetCatalog::SetAutomaticPresets(bool enabled)
{
	const auto previous = preservedState;
	preservedState["automaticPresets"] = enabled;
	if (SaveActiveState())
		return true;
	preservedState = previous;
	return false;
}

std::vector<std::string> UnifiedPresetCatalog::GetConflictingPacks(const std::string& id) const
{
	std::vector<std::string> result;
	const auto own = sceneFootprints.find(id);
	if (own == sceneFootprints.end())
		return result;
	for (const auto& other : enabledScenePackIds | std::views::reverse)
		if (const auto found = sceneFootprints.find(other); other != id && found != sceneFootprints.end() &&
															!PresetActivation::ExcludesEachOther(own->second, found->second) && !GetConflictingSettings(id, other).empty())
			result.push_back(other);
	return result;
}

std::vector<std::string> UnifiedPresetCatalog::GetReplacedPacks(const std::string& id) const
{
	std::vector<std::string> result;
	std::ranges::copy_if(enabledScenePackIds, std::back_inserter(result), [&](const auto& other) { return ExcludesPack(id, other); });
	return result;
}

bool UnifiedPresetCatalog::ExcludesPack(const std::string& id, const std::string& otherId) const
{
	const auto own = sceneFootprints.find(id);
	const auto other = sceneFootprints.find(otherId);
	return id != otherId && own != sceneFootprints.end() && other != sceneFootprints.end() && PresetActivation::ExcludesEachOther(own->second, other->second);
}

bool UnifiedPresetCatalog::WinsOver(const std::string& id, const std::string& otherId) const
{
	return !IsScenePackEnabled(id) || std::ranges::find(loadOrder, id) > std::ranges::find(loadOrder, otherId);
}

const std::vector<std::string>& UnifiedPresetCatalog::GetConflictingSettings(const std::string& id, const std::string& otherId) const
{
	const auto [cached, inserted] = conflictingSettings.try_emplace({ id, otherId });
	const auto own = sceneFootprints.find(id);
	const auto other = sceneFootprints.find(otherId);
	if (inserted && own != sceneFootprints.end() && other != sceneFootprints.end())
		for (const auto& address : PresetActivation::ConflictingAddresses(own->second, other->second))
			cached->second.push_back(DescribeAddress(address));
	return cached->second;
}

std::filesystem::path UnifiedPresetCatalog::ResolveActivePackPath(std::string_view utf8Path) const
{
	const auto path = Util::PathHelpers::FromUtf8(utf8Path);
	std::error_code ec;
	if (path.empty() || path.is_absolute() || std::filesystem::exists(path, ec))
		return path;
	// The active pack wins, so a stacked pack cannot redirect a path the pipeline owner ships.
	auto packRoots = GetPackRoots(activePackId);
	for (auto& root : GetActivePackRoots())
		if (std::ranges::find(packRoots, root) == packRoots.end())
			packRoots.push_back(std::move(root));
	if (const auto packPath = PresetState::FindFirstExistingPayload(packRoots, path); !packPath.empty())
		return packPath;
	return path;
}

void UnifiedPresetCatalog::LoadActiveState()
{
	std::optional<json> state;
	if (const auto settings = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetSettingsUserPath(), "user config")) {
		if (const auto section = settings->find(kUserSettingsKey); section != settings->end() && section->is_object())
			state = *section;
	}
	if (!state)
		state = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetUnifiedPresetsRealPath() / kLegacyActiveStateFileName, "active pack state");
	LoadActiveState(json{ { kUserSettingsKey, state.value_or(json::object()) } });
}

void UnifiedPresetCatalog::LoadActiveState(const json& settings)
{
	activePackId.clear();
	baselinePackIds.clear();
	enabledScenePackIds.clear();
	activePipeline.reset();
	pipelineRevision = 0;
	sceneControlOverrides = json::object();
	const auto section = settings.find(kUserSettingsKey);
	preservedState = PresetState::Normalize(PresetPreferences::Restore(section != settings.end() ? *section : json::object()), IsActivePackId);
	++revision;
	if (const auto overrides = preservedState.find(kSceneControlKey); overrides != preservedState.end() && overrides->is_object()) {
		for (const auto& [packId, choices] : overrides->items())
			if (IsActivePackId(packId) && choices.is_object())
				sceneControlOverrides[packId] = choices;
	}
	activePackId = preservedState.at("activePackId").get<std::string>();
	enabledScenePackIds = PresetState::ReconcileSharedScenes(preservedState);
	const auto previousOrder = PresetState::ReadIds(preservedState, "lastSharedBaselinePackIds");
	auto sortedPrevious = previousOrder;
	auto sortedCurrent = PresetState::ReadIds(preservedState, kBaselinePackIdsKey);
	const auto currentOrder = sortedCurrent;
	PresetState::ReconcileSharedBaselines(preservedState, previousOrder, currentOrder);
	std::ranges::sort(sortedPrevious);
	std::ranges::sort(sortedCurrent);
	if (previousOrder != currentOrder && sortedPrevious == sortedCurrent)
		preservedState["baseSettingsOrderCustomized"] = true;
	baselinePackIds = preservedState.at(kBaselinePackIdsKey).get<std::vector<std::string>>();
	loadOrder = PresetState::ReadLoadOrder(preservedState);
	SyncLoadOrder();
	if (const auto pipeline = preservedState.find(kPipelineKey); pipeline != preservedState.end() && pipeline->is_string())
		activePipeline = magic_enum::enum_cast<PostProcessingMode::Mode>(pipeline->get<std::string>());
	if (const auto storedRevision = preservedState.find(kPipelineRevisionKey);
		storedRevision != preservedState.end() && storedRevision->is_number_unsigned() &&
		storedRevision->get<uint64_t>() <= std::numeric_limits<uint32_t>::max())
		pipelineRevision = storedRevision->get<uint32_t>();
}

json UnifiedPresetCatalog::SerializeActiveState() const
{
	json state = preservedState;
	state["activePackId"] = activePackId;
	state[PresetState::kLoadOrderKey] = PresetActivation::EnabledOrder(loadOrder, baselinePackIds, enabledScenePackIds);
	// Highest priority first, the order builds without a load order read it in.
	state[kEnabledScenePackIdsKey] = enabledScenePackIds | std::views::reverse | std::ranges::to<std::vector>();
	state[kBaselinePackIdsKey] = baselinePackIds;
	state[PresetState::kInstalledOrderKey] = loadOrder;
	state["lastSharedActivePackId"] = activePackId;
	state["lastSharedBaselinePackIds"] = baselinePackIds;
	state.erase(kPipelineKey);
	state.erase(kPipelineRevisionKey);
	state.erase(kSceneControlKey);
	if (activePipeline) {
		state[kPipelineKey] = magic_enum::enum_name(*activePipeline);
		state[kPipelineRevisionKey] = pipelineRevision;
	}
	if (!sceneControlOverrides.empty())
		state[kSceneControlKey] = sceneControlOverrides;
	return state;
}

void UnifiedPresetCatalog::SetBaseSettingsCustomizations(const json& state)
{
	preservedState[PresetState::kBaseSettingsCustomizationsKey] = state;
}

bool UnifiedPresetCatalog::SaveActiveState() const
{
	// Save preset choices and invalidated customizations without saving unrelated live edits.
	const auto path = Util::PathHelpers::GetSettingsUserPath();
	std::error_code ec;
	auto document = std::filesystem::exists(path, ec) ? Util::FileHelpers::ReadJsonObject(path, "user config") :
	                                                    std::optional<json>(json::object());
	if (!document) {
		logger::warn("[Presets] Active pack state not saved: {} could not be read", Util::PathHelpers::ToUtf8(path));
		return false;
	}
	const auto previousDocument = *document;
	try {
		(*document)[kUserSettingsKey] = SerializeActiveState();
		globals::state->PreparePresetSettingsSave(*document);
		if (!Util::FileHelpers::WriteJsonAtomically(path, *document, kUserSettingsIndent, "user config")) {
			logger::warn("[Presets] Failed to save active pack state to {}", Util::PathHelpers::ToUtf8(path));
			return false;
		}
	} catch (const std::exception& e) {
		logger::warn("[Presets] Failed to save active pack state: {}", e.what());
		return false;
	}
	if (!PresetPreferences::Save(SerializeActiveState())) {
		Util::FileHelpers::WriteJsonAtomically(path, previousDocument, kUserSettingsIndent, "preset state rollback");
		return false;
	}
	globals::state->MarkPresetSettingsSaved(*document);
	// Left behind, the old file would come back as the state the next time the user config goes missing.
	std::filesystem::remove(Util::PathHelpers::GetUnifiedPresetsRealPath() / kLegacyActiveStateFileName, ec);
	++revision;
	return true;
}

void UnifiedPresetCatalog::SetActivePackId(const std::string& id)
{
	activePackId = id;
	enabledScenePackIds = id.empty() ? std::vector<std::string>{} : std::vector{ id };
	SyncLoadOrder();
	SaveActiveState();
}

std::string UnifiedPresetCatalog::FindTopScenePackId() const
{
	for (const auto& id : enabledScenePackIds | std::views::reverse)
		if (const auto* pack = FindPack(id); pack && !pack->IsPipelineNeutral())
			return id;
	return enabledScenePackIds.empty() ? std::string{} : enabledScenePackIds.back();
}

void UnifiedPresetCatalog::SyncLoadOrder()
{
	for (const auto* ids : { &baselinePackIds, &enabledScenePackIds })
		for (const auto& id : *ids)
			if (!std::ranges::contains(loadOrder, id))
				loadOrder.push_back(id);
	baselinePackIds = PresetState::OrderEnabledPacks(loadOrder, baselinePackIds);
	enabledScenePackIds = PresetState::OrderEnabledPacks(loadOrder, enabledScenePackIds);
}

bool UnifiedPresetCatalog::UsePackPipeline(PresetProvider& provider, bool active)
{
	// Only a pipeline that took effect is recorded, so the next boot runs what this session does.
	if (!provider.SetPipelineActive(active))
		return false;
	activePipeline = PostProcessingMode::Get();
	++pipelineRevision;
	return true;
}

UnifiedPresetCatalog::PackInfo* UnifiedPresetCatalog::FindPack(const std::string& id)
{
	return const_cast<PackInfo*>(std::as_const(*this).FindPack(id));
}

const UnifiedPresetCatalog::PackInfo* UnifiedPresetCatalog::FindPack(const std::string& id) const
{
	for (const auto& pack : packs) {
		if (pack.id == id)
			return &pack;
	}
	return nullptr;
}

std::string UnifiedPresetCatalog::GetExportPackId(const std::string& name) const
{
	auto packId = Util::FileHelpers::SanitizeFileName(name);
	const auto toKey = [](const std::string& id) { return Util::FileSystemPathKey(Util::PathHelpers::FromUtf8(id)); };
	const auto pack = std::ranges::find(packs, toKey(packId), [&](const PackInfo& info) { return toKey(info.id); });
	return pack != packs.end() ? pack->id : packId;
}

std::vector<std::string> UnifiedPresetCatalog::GetPacksSettingValue(const std::filesystem::path& relative, const json& document) const
{
	std::vector<std::string> result;
	const auto addresses = PresetContent::Describe(relative, document, PresetContent::CanonicalFormKey);
	for (const auto& [id, footprint] : sceneFootprints)
		if (std::ranges::any_of(addresses, [&](const auto& address) {
				const auto found = footprint.find(address.first);
				return address.first.starts_with("scene/") && found != footprint.end() && found->second.at("deleted") != json(true);
			}))
			result.push_back(id);
	return result;
}

void UnifiedPresetCatalog::DiscoverUnifiedPacks()
{
	for (const auto& packRoot : Util::PathHelpers::ListCommunityShaderEntries(Util::PathHelpers::kUnifiedPresetsSubdir, true)) {
		const auto packId = Util::PathHelpers::ToUtf8(packRoot.filename());
		const auto roots = Util::PathHelpers::GetUnifiedPackPaths(packId);

		std::string manifestError;
		const auto meta = ReadPackManifest(packRoot, &manifestError);
		PackInfo pack{ PackManifest::Read(meta, packId) };
		pack.id = packId;
		pack.source = SourceKind::UnifiedPack;
		pack.rootPath = packRoot;
		pack.valid = manifestError.empty();
		pack.invalidReason = std::move(manifestError);
		pack.type = ReadPresetType(meta, packId);
		if (const auto disableAtBoot = meta.find(kDisableAtBootKey); disableAtBoot != meta.end() && disableAtBoot->is_object()) {
			for (auto it = disableAtBoot->begin(); it != disableAtBoot->end(); ++it) {
				if (it.value().is_boolean())
					pack.disableAtBoot[Feature::CurrentShortName(it.key())] = it.value().get<bool>();
			}
		}

		pack.logoPath = PresetState::FindFirstExistingPayload(roots, Util::PathHelpers::FromUtf8(pack.logo));
		pack.coverPath = PresetState::FindFirstExistingPayload(roots, Util::PathHelpers::FromUtf8(pack.cover));
		for (const auto& shot : pack.screenshots) {
			if (auto path = PresetState::FindFirstExistingPayload(roots, Util::PathHelpers::FromUtf8(shot)); !path.empty())
				pack.screenshotPaths.push_back(std::move(path));
		}
		pack.compat = PresetCompatibility::Evaluate(pack.csVersion, pack.requiredFeatures, pack.requiredPlugins);

		for (auto* provider : GetProviders()) {
			for (const auto& source : roots) {
				if (auto root = provider->ResolvePayloadRoot(source, meta); !root.empty()) {
					pack.provider = provider;
					pack.effects11Root = std::move(root);
					pack.hasEffects11 = true;
					break;
				}
			}
			if (pack.provider)
				break;
		}
		pack.hasCSPresets = std::ranges::any_of(roots, SceneSettingsManager::HasScenePayload);
		pack.hasFormEdits = std::ranges::any_of(roots, FormEditSources::HasPackFormFiles);
		bool baselineUnreadable = false;
		pack.baselineFeatures = ListBaselineFeatures(packId, baselineUnreadable);
		pack.hasBaseline = baselineUnreadable || !pack.baselineFeatures.empty() || !pack.disableAtBoot.empty() ||
		                   (pack.type && *pack.type == PresetType::Baseline);

		if (pack.description.empty())
			pack.description = InferDescriptionFromReadme(packRoot);
		InferMissingArtwork(pack);

		if (!pack.hasEffects11 && !pack.hasCSPresets && !pack.hasFormEdits && !pack.hasBaseline) {
			pack.valid = false;
			if (pack.invalidReason.empty())
				pack.invalidReason = T("menu.presets.missing_payload", "No Effects11, CS Presets, Forms or Base Settings payload found");
		}

		packs.push_back(std::move(pack));
	}
}

void UnifiedPresetCatalog::DiscoverProviderPresets()
{
	for (auto* provider : GetProviders()) {
		for (const auto& entry : provider->ScanLibrary()) {
			if (FindPack(entry.id))
				continue;
			PackInfo pack;
			pack.id = entry.id;
			pack.name = entry.name;
			pack.rootPath = entry.rootPath;
			pack.effects11Root = entry.rootPath;
			pack.hasEffects11 = true;
			pack.valid = entry.valid;
			pack.invalidReason = entry.invalidReason;
			pack.provider = provider;
			pack.source = entry.legacy ? SourceKind::Effects11Legacy : SourceKind::Effects11Orphan;
			packs.push_back(std::move(pack));
		}
	}
}

void UnifiedPresetCatalog::DiscoverLegacyBaselines()
{
	auto* legacy = SettingsOverrideManager::GetSingleton();
	legacy->DiscoverOverrides();
	const auto removed = preservedState.value("removedLegacyPackIds", json::array());
	for (const auto& source : legacy->GetBaselinePacks()) {
		if (FindPack(source.id) || (removed.is_array() && std::ranges::find(removed, json(source.id)) != removed.end()))
			continue;
		PackInfo pack;
		pack.id = source.id;
		pack.name = source.name;
		pack.version = source.version;
		pack.description = source.description;
		pack.source = SourceKind::LegacyBaseline;
		pack.type = PresetType::Baseline;
		pack.hasBaseline = true;
		pack.disableAtBoot = source.disableAtBoot;
		pack.rootPath = source.sourcePath;
		for (const auto& [feature, _] : source.documents)
			pack.baselineFeatures.push_back(feature);
		packs.push_back(std::move(pack));
	}
}

void UnifiedPresetCatalog::DiscoverLegacyScenes()
{
	const auto root = Util::PathHelpers::GetSceneSettingsPath();
	std::map<std::string, std::vector<std::filesystem::path>> sources;
	std::error_code error;
	for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, error), end;
		!error && it != end; it.increment(error)) {
		std::error_code entryError;
		if (!it->is_regular_file(entryError) || entryError || !PresetContent::IsSceneFile(it->path().lexically_relative(root)))
			continue;
		const auto stem = Util::PathHelpers::ToUtf8(it->path().stem());
		const auto split = stem.rfind('_');
		const auto name = split == std::string::npos ? stem : stem.substr(0, split);
		if (!name.empty())
			sources[name].push_back(it->path());
	}
	const auto removed = PresetState::ReadIds(preservedState, "removedLegacyPackIds");
	for (auto& [name, files] : sources) {
		const auto id = "Legacy Scene - " + name;
		if (!PresetState::IsPackId(id) || FindPack(id) || std::ranges::find(removed, id) != removed.end())
			continue;
		PackInfo pack;
		pack.id = id;
		pack.name = name;
		pack.source = SourceKind::LegacyScene;
		pack.type = PresetType::CS;
		pack.hasCSPresets = true;
		pack.rootPath = root;
		std::ranges::sort(files);
		pack.legacySceneFiles = std::move(files);
		packs.push_back(std::move(pack));
	}
}

void UnifiedPresetCatalog::DiscoverSceneActivation(bool automatic, std::span<const std::string> previousOrder, std::span<const std::string> returning)
{
	sceneFootprints.clear();
	conflictingSettings.clear();
	std::string_view pipelineFeature;
	for (auto* provider : GetProviders())
		if (provider->IsDefaultPipelineProvider())
			pipelineFeature = provider->GetDedicatedBaselineFeature();
	std::vector<PresetActivation::Candidate> candidates;
	for (auto& pack : packs) {
		if (!pack.valid)
			continue;
		if (!pack.hasCSPresets && !pack.hasFormEdits && !pack.hasEffects11) {
			if (std::ranges::contains(pack.baselineFeatures, pipelineFeature))
				pack.hasBaselinePipelineSettings = std::ranges::any_of(PresetContent::List(pack.id), [&](const auto& file) {
					return PresetContent::HasFeatureSettings(file, pipelineFeature);
				});
			continue;
		}
		auto files = PresetContent::List(pack.id);
		// Overwrite discovery skips these too.
		if (pack.IsPipelineNeutral())
			std::erase_if(files, [](const auto& file) { return PresetContent::IsSceneFile(file.relative) && PresetContent::FeatureName(file) == PostProcessingPresets::kFeatureShortName; });
		bool readable = true;
		for (const auto& file : files) {
			if (!file.document) {
				readable = false;
				break;
			}
			if (PresetContent::HasFeatureSettings(file, pipelineFeature)) {
				if (PresetContent::IsBaselineFile(file.relative))
					pack.hasBaselinePipelineSettings = true;
				else
					pack.hasScenePipelineSettings = true;
			}
		}
		auto footprint = PresetContent::DescribePack(files, PresetContent::CanonicalFormKey);
		if (pack.hasEffects11)
			footprint["exclusive/payload"] = pack.id;
		PresetActivation::MarkPipeline(footprint, pack.hasEffects11 && pack.IsE11(), pack.hasScenePipelineSettings || pack.hasBaselinePipelineSettings);
		if (!readable) {
			pack.valid = false;
			pack.invalidReason = T("menu.presets.file_unreadable", "This file could not be read. Check the log before editing it.");
			continue;
		}
		if (IsDefaultPackId(pack.id))
			PresetActivation::MarkDefaultAlternative(footprint, pack.id);
		sceneFootprints[pack.id] = footprint;
		candidates.push_back({ pack.id, std::move(footprint), !automatic || CanApplyAutomatically(pack) });
	}
	PresetActivation::RetainBlockedChoices(preservedState, sceneFootprints, enabledScenePackIds);
	PresetActivation::PrioritizePipelineBaselines(preservedState, loadOrder, previousOrder, baselinePackIds, automatic, [&](const auto& id) {
		if (const auto scene = sceneFootprints.find(id); scene != sceneFootprints.end())
			return scene->second.contains(kPipelineKey);
		const auto* pack = FindPack(id);
		return pack && pack->valid && pack->hasBaselinePipelineSettings;
	});
	const auto disabled = PresetState::ReadIds(preservedState, "disabledScenePackIds");
	const auto selected = PresetActivation::Select(candidates, enabledScenePackIds, disabled, automatic, loadOrder, returning, previousOrder);
	for (const auto& id : enabledScenePackIds)
		if (!std::ranges::contains(selected, id)) {
			std::erase(baselinePackIds, id);
			if (automatic && sceneFootprints.contains(id) && !std::ranges::contains(startupConflictIds, id))
				startupConflictIds.push_back(id);
		}
	enabledScenePackIds = PresetState::OrderEnabledPacks(loadOrder, selected);
	if (automatic || !IsScenePackEnabled(activePackId))
		activePackId = FindTopScenePackId();
	const auto disabledBases = PresetState::ReadIds(preservedState, "disabledBaselinePackIds");
	PresetActivation::EnableSceneBaselines(baselinePackIds, enabledScenePackIds, disabledBases, [&](const auto& id) {
		const auto* pack = FindPack(id);
		return pack && pack->hasBaseline;
	});
	UpdatePackPipeline();
}

void UnifiedPresetCatalog::UpdatePackPipeline()
{
	using PostProcessingMode::Mode;
	Mode mode = Mode::Vanilla;
	for (const auto& pack : packs) {
		if (!pack.valid)
			continue;
		const bool scene = IsScenePackEnabled(pack.id);
		if (scene && pack.hasEffects11 && pack.IsE11()) {
			activePackId = pack.id;
			mode = Mode::Effects11;
			break;
		}
		if ((scene && pack.hasScenePipelineSettings) || (pack.hasBaselinePipelineSettings && IsBaselineEnabled(pack.id)))
			mode = Mode::PostProcessing;
	}
	if (mode != activePipeline.value_or(Mode::Vanilla)) {
		activePipeline = mode;
		++pipelineRevision;
	}
}

void UnifiedPresetCatalog::Discover(bool allowAutomaticActivation)
{
	LoadActiveState();
	const auto previous = SerializeActiveState();
	ScanInstalledPacks(allowAutomaticActivation && GetAutomaticPresets(), allowAutomaticActivation && startupDiscoveryPending);
	if (SerializeActiveState() != previous && !SaveActiveState()) {
		LoadActiveState(json{ { kUserSettingsKey, previous } });
	} else if (allowAutomaticActivation) {
		startupDiscoveryPending = false;
	}
}

void UnifiedPresetCatalog::ScanInstalledPacks(bool automatic, bool startup)
{
	ReleaseAllArtwork();
	packs.clear();
	Util::FileHelpers::EnsureDirectoryExists(Util::PathHelpers::GetUnifiedPresetsRealPath());

	// Before the scan, so the packs it creates are listed by it.
	for (auto* provider : GetProviders())
		provider->PrepareDiscovery(preservedState);
	DiscoverUnifiedPacks();
	DiscoverLegacyBaselines();
	DiscoverLegacyScenes();
	DiscoverProviderPresets();
	std::vector<std::string> discovered;
	std::vector<std::string> legacyBaselines;
	for (const auto& pack : packs) {
		discovered.push_back(pack.id);
		if (pack.source == SourceKind::LegacyBaseline)
			legacyBaselines.push_back(pack.id);
	}
	std::ranges::sort(discovered, [&](const auto& first, const auto& second) {
		const auto* a = FindPack(first);
		const auto* b = FindPack(second);
		const bool aGlobal = first.starts_with("Legacy (Global) - ");
		const bool bGlobal = second.starts_with("Legacy (Global) - ");
		if (aGlobal != bGlobal)
			return aGlobal;
		const auto aName = Util::ToLowerAscii(a ? a->name : first);
		const auto bName = Util::ToLowerAscii(b ? b->name : second);
		return aName != bName ? aName > bName : first > second;
	});
	PresetState::ApplySubsetOrder(discovered, legacyBaselines);
	const auto isMissing = [&](const std::string& id) {
		const auto* pack = FindPack(id);
		return !pack || (!pack->valid && pack->rootPath.empty());
	};
	if (startup) {
		PresetActivation::RetainInstalledChoices(preservedState, isMissing);
		for (auto it = sceneControlOverrides.begin(); it != sceneControlOverrides.end();)
			it = isMissing(it.key()) ? sceneControlOverrides.erase(it) : std::next(it);
	}
	auto& unavailable = preservedState[PresetState::kUnavailableChoicesKey];
	if (!unavailable.is_object())
		unavailable = json::object();
	if (unavailable.value("fallbackActivePackId", json(activePackId)) != activePackId)
		unavailable.erase("activePackId");
	std::vector<std::string> activeChoice;
	if (!activePackId.empty())
		activeChoice.push_back(activePackId);
	PresetActivation::ReconcileUnavailableChoices(unavailable, "activePackId", activeChoice, isMissing, startup);
	activePackId = activeChoice.empty() ? std::string{} : activeChoice.front();
	PresetActivation::ReconcileUnavailableChoices(unavailable, PresetState::kInstalledOrderKey, loadOrder, isMissing, startup);
	PresetActivation::ReconcileUnavailableChoices(unavailable, kBaselinePackIdsKey, baselinePackIds, isMissing, startup);
	const auto returning = PresetState::ReadIds(unavailable, kEnabledScenePackIdsKey);
	PresetActivation::ReconcileUnavailableChoices(unavailable, kEnabledScenePackIdsKey, enabledScenePackIds, isMissing, startup);
	std::vector<std::string> automaticBaselines;
	for (const auto& id : discovered)
		if (const auto* pack = FindPack(id); pack && pack->valid && pack->hasBaseline && (IsBaselineEnabled(id) || (!IsDefaultPackId(id) && pack->IsBaseline() && !pack->IsCS() && !pack->IsE11() && CanApplyAutomatically(*pack))))
			automaticBaselines.push_back(id);
	auto previousOrder = std::move(loadOrder);
	// A state without any scene order comes from a build that never ranked the other packs, so they must not override the enabled ones.
	if (!enabledScenePackIds.empty() && !preservedState.contains(PresetState::kLoadOrderKey) && !preservedState.contains(PresetState::kScenePackOrderKey)) {
		std::vector<std::string> unranked;
		for (const auto& id : discovered)
			if (FindPack(id)->HasReplaceablePayload() && !std::ranges::contains(previousOrder, id))
				unranked.push_back(id);
		previousOrder.insert(previousOrder.begin(), unranked.begin(), unranked.end());
	}
	loadOrder = PresetState::RetainLoadOrder(previousOrder, {}, discovered);
	const auto automaticState = PresetState::DiscoverBaselines(SerializeActiveState(), automaticBaselines, automatic);
	baselinePackIds = PresetState::ReadIds(automaticState, kBaselinePackIdsKey);
	DiscoverSceneActivation(automatic, previousOrder, returning);
	if (unavailable.contains("activePackId"))
		unavailable["fallbackActivePackId"] = activePackId;
	else
		unavailable.erase("fallbackActivePackId");
	if (unavailable.empty())
		preservedState.erase(PresetState::kUnavailableChoicesKey);
	SyncLoadOrder();

	std::sort(packs.begin(), packs.end(), [](const PackInfo& a, const PackInfo& b) {
		return ToLower(a.name) < ToLower(b.name);
	});

	logger::info("[Presets] Discovered {} pack(s); active='{}'", packs.size(), activePackId.empty() ? "(none)" : activePackId);
}

bool UnifiedPresetCatalog::Refresh(bool allowAutomaticActivation, bool reloadFormEdits)
{
	return ApplyChange([&] {
		const auto previousActive = activePackId;
		LoadActiveState();
		ScanInstalledPacks(allowAutomaticActivation && GetAutomaticPresets());
		const auto* pack = FindPack(activePackId);
		if (!pack || !pack->hasEffects11 || activePackId == previousActive)
			return true;
		const auto payload = GetPayloadPresetId(activePackId);
		return pack->provider && pack->provider->Apply(payload, true);
	},
		{}, reloadFormEdits && FormEditSources::HasPackFormEdits());
}

std::vector<size_t> UnifiedPresetCatalog::Query(std::optional<PresetType> typeFilter, const std::string& search) const
{
	std::vector<size_t> indices;
	indices.reserve(packs.size());

	for (size_t i = 0; i < packs.size(); ++i) {
		const auto& pack = packs[i];
		if (typeFilter && !pack.IsType(*typeFilter))
			continue;

		if (!search.empty()) {
			const bool match = ContainsStringIgnoreCase(pack.name, search) || ContainsStringIgnoreCase(pack.author, search) ||
			                   ContainsStringIgnoreCase(pack.description, search) ||
			                   std::ranges::any_of(pack.tags, [&](const auto& tag) { return ContainsStringIgnoreCase(tag, search); });
			if (!match)
				continue;
		}

		indices.push_back(i);
	}
	std::unordered_map<std::string, size_t> priority;
	for (size_t index = 0; index < loadOrder.size(); ++index)
		priority[loadOrder[index]] = index + 1;
	std::ranges::stable_sort(indices, [&](size_t first, size_t second) {
		const auto& a = packs[first];
		const auto& b = packs[second];
		const auto group = [](const auto& pack) { return pack.HasLayers() ? 1 : pack.IsE11() ? 0 :
			                                                                                   2; };
		if (group(a) != group(b))
			return group(a) < group(b);
		const auto aPriority = priority.contains(a.id) ? priority.at(a.id) : 0;
		const auto bPriority = priority.contains(b.id) ? priority.at(b.id) : 0;
		return aPriority > bPriority;
	});
	return indices;
}

bool UnifiedPresetCatalog::LoadTextureSRV(const std::filesystem::path& path, winrt::com_ptr<ID3D11ShaderResourceView>& outSRV)
{
	outSRV = nullptr;
	std::error_code existsEc;
	if (path.empty() || !std::filesystem::exists(path, existsEc) || !globals::d3d::device)
		return false;

	// Read via filesystem::path so MO2 / Unicode paths work; stbi_load(char*) uses fopen and can fail.
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	if (!file) {
		logger::warn("[Presets] Failed to open artwork '{}'", Util::PathHelpers::ToUtf8(path));
		return false;
	}
	const auto fileSize = file.tellg();
	if (fileSize <= 0) {
		logger::warn("[Presets] Empty artwork '{}'", Util::PathHelpers::ToUtf8(path));
		return false;
	}
	file.seekg(0, std::ios::beg);
	std::vector<unsigned char> bytes(static_cast<size_t>(fileSize));
	if (!file.read(reinterpret_cast<char*>(bytes.data()), fileSize)) {
		logger::warn("[Presets] Failed to read artwork '{}'", Util::PathHelpers::ToUtf8(path));
		return false;
	}

	ID3D11ShaderResourceView* srv = nullptr;
	const auto ext = ToLower(Util::PathHelpers::ToUtf8(path.extension()));
	bool ok = false;
	if (ext == ".dds") {
		DirectX::ScratchImage image;
		const HRESULT hr = DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, image);
		if (FAILED(hr)) {
			logger::warn("[Presets] Could not read DDS artwork '{}' ({:x})", Util::PathHelpers::ToUtf8(path), static_cast<unsigned>(hr));
			return false;
		}
		ok = Util::CreateDDSTextureView(globals::d3d::device, image, Util::PathHelpers::ToUtf8(path), "UnifiedPresetCatalog::Artwork", &srv);
	} else {
		int width = 0, height = 0;
		unsigned char* pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, nullptr, kRgbaChannels);
		if (!pixels) {
			logger::warn("[Presets] stbi failed for '{}': {}", Util::PathHelpers::ToUtf8(path), stbi_failure_reason() ? stbi_failure_reason() : "unknown");
			return false;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = static_cast<UINT>(width);
		desc.Height = static_cast<UINT>(height);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA init = {};
		init.pSysMem = pixels;
		init.SysMemPitch = static_cast<UINT>(width * kRgbaChannels);

		winrt::com_ptr<ID3D11Texture2D> texture;
		const HRESULT hrTex = globals::d3d::device->CreateTexture2D(&desc, &init, texture.put());
		stbi_image_free(pixels);
		if (FAILED(hrTex) || !texture) {
			logger::warn("[Presets] CreateTexture2D failed for '{}' ({:x})", Util::PathHelpers::ToUtf8(path), static_cast<unsigned>(hrTex));
			return false;
		}
		Util::SetResourceName(texture.get(), "UnifiedPresetCatalog::Artwork");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		const HRESULT hrSrv = globals::d3d::device->CreateShaderResourceView(texture.get(), &srvDesc, &srv);
		if (FAILED(hrSrv) || !srv) {
			logger::warn("[Presets] CreateSRV failed for '{}' ({:x})", Util::PathHelpers::ToUtf8(path), static_cast<unsigned>(hrSrv));
			return false;
		}
		Util::SetResourceName(srv, "UnifiedPresetCatalog::Artwork SRV");
		ok = true;
	}
	if (!ok || !srv)
		return false;

	outSRV.attach(srv);
	return true;
}

bool UnifiedPresetCatalog::EnsureArtwork(PackInfo& pack)
{
	if (pack.artworkLoaded)
		return true;

	LoadTextureSRV(pack.logoPath, pack.logoSRV);
	LoadTextureSRV(pack.coverPath, pack.coverSRV);
	// List thumbs need something: fall back to cover when logo is missing/unloadable.
	if (!pack.logoSRV && pack.coverSRV)
		pack.logoSRV = pack.coverSRV;

	pack.screenshotSRVs.clear();
	pack.screenshotSRVs.reserve(pack.screenshotPaths.size());
	for (const auto& shot : pack.screenshotPaths) {
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (LoadTextureSRV(shot, srv))
			pack.screenshotSRVs.push_back(std::move(srv));
	}
	pack.artworkLoaded = true;
	return true;
}

void UnifiedPresetCatalog::ReleaseAllArtwork()
{
	for (auto& pack : packs) {
		pack.logoSRV = nullptr;
		pack.coverSRV = nullptr;
		pack.screenshotSRVs.clear();
		pack.artworkLoaded = false;
	}
}

std::vector<std::filesystem::path> UnifiedPresetCatalog::GetActiveFormPackRoots() const
{
	std::vector<std::filesystem::path> roots;
	for (const auto& id : enabledScenePackIds | std::views::reverse)
		if (const auto* pack = FindPack(id); pack && pack->hasFormEdits)
			for (const auto& root : GetPackRoots(id))
				if (std::ranges::find(roots, root) == roots.end())
					roots.push_back(root);
	return roots;
}

bool UnifiedPresetCatalog::ApplyChange(const std::function<bool()>& change, const std::function<bool()>& rollback, bool forceFormReload)
try {
	if (SceneSettingsManager::GetSingleton()->HasPendingContextEdit()) {
		SceneSettingsUI::WarnPendingContextEdit();
		return false;
	}
	if (forceFormReload && !FormEditSources::CanChangePacks()) {
		logger::warn("[Presets] Save or discard unsaved OS Editor record edits before changing preset record sources");
		return false;
	}
	const json previousState{ { kUserSettingsKey, SerializeActiveState() } };
	const auto previousPipelineRevision = pipelineRevision;
	const auto previousFormRoots = GetActiveFormPackRoots();
	json previousSettings;
	globals::state->SaveToJson(previousSettings);
	const auto previousMode = PostProcessingMode::Get();
	std::vector<std::pair<PresetProvider*, std::string>> previousPayloads;
	for (auto* provider : GetProviders())
		if (const auto selected = provider->GetActivePresetId())
			previousPayloads.emplace_back(provider, *selected);
	std::optional<FormEditSources::ReloadHistoryGuard> history;
	bool formReloadAttempted = false;
	try {
		if (change()) {
			UpdatePackPipeline();
			if (pipelineRevision != previousPipelineRevision && activePipeline) {
				PostProcessingMode::Load(json::object());
				PostProcessingMode::ApplyPending();
			}
			const bool reloadFormEdits = forceFormReload || previousFormRoots != GetActiveFormPackRoots();
			if (reloadFormEdits && !FormEditSources::CanChangePacks())
				throw std::runtime_error("Save or discard unsaved OS Editor record edits before changing preset record sources");
			if (reloadFormEdits)
				history.emplace();
			BaselineManager::GetSingleton()->Refresh();
			if (globals::state->ReapplyPresetLayers()) {
				SceneSettingsManager::GetSingleton()->ReloadOverwrites();
				formReloadAttempted = reloadFormEdits;
				if ((!reloadFormEdits || FormEditSources::ReloadActivePack()) && SaveActiveState()) {
					if (history)
						history->Commit();
					globals::state->CheckSettingsChanged(pipelineRevision != previousPipelineRevision ?
															 PostProcessingMode::PresetSelectionFields() :
															 json::object());
					return true;
				}
			}
		}
	} catch (const std::exception& error) {
		logger::error("[Presets] Selection change failed: {}", error.what());
	} catch (...) {
		logger::error("[Presets] Selection change failed after an unknown exception");
	}
	const auto restore = [](const char* layer, auto&& action) {
		try {
			if (!action())
				logger::error("[Presets] Could not restore {}", layer);
		} catch (const std::exception& error) {
			logger::error("[Presets] Could not restore {}: {}", layer, error.what());
		} catch (...) {
			logger::error("[Presets] Could not restore {} after an unknown exception", layer);
		}
	};
	if (rollback)
		restore("preset files", rollback);
	restore("selection", [&] { LoadActiveState(previousState); return true; });
	restore("saved selection", [&] { return SaveActiveState(); });
	for (const auto& [provider, selected] : previousPayloads)
		restore("payload", [&] { return provider->Apply(selected, false); });
	restore("baseline settings", [&] { BaselineManager::GetSingleton()->Refresh(); return globals::state->ReapplyPresetLayers(); });
	restore("pipeline", [&] { return PostProcessingMode::Set(previousMode); });
	restore("live settings", [&] { globals::state->LoadFromJson(previousSettings); return true; });
	restore("scene settings", [&] { SceneSettingsManager::GetSingleton()->ReloadOverwrites(); return true; });
	if (formReloadAttempted)
		restore("form sources", [] { return FormEditSources::ReloadActivePack(); });
	globals::state->CheckSettingsChanged();
	return false;
} catch (const std::exception& error) {
	logger::error("[Presets] Could not prepare selection change: {}", error.what());
	return false;
} catch (...) {
	logger::error("[Presets] Could not prepare selection change after an unknown exception");
	return false;
}

bool UnifiedPresetCatalog::ApplyPack(const std::string& id, bool saveEffects11Current, bool reloadFormEdits)
{
	auto* pack = FindPack(id);
	if (!pack || !pack->valid)
		return false;
	const bool applied = ApplyChange([&] {
		for (const auto& other : GetReplacedPacks(id))
			if (!DeactivatePack(other))
				return false;
		if (pack->HasReplaceablePayload()) {
			std::erase(loadOrder, id);
			loadOrder.push_back(id);
		}
		bool payloadApplied = false;
		if (pack->hasEffects11) {
			if (!pack->provider || !pack->provider->Apply(pack->provider->GetPresetId(pack->id), saveEffects11Current))
				return false;
			payloadApplied = true;
		}
		const bool hasActivePayload = payloadApplied || pack->hasCSPresets || pack->hasFormEdits;
		if (hasActivePayload) {
			if (!IsScenePackEnabled(id))
				enabledScenePackIds.push_back(id);
			PresetState::SetDisabled(preservedState, "disabledScenePackIds", id, false);
			if (!pack->IsPipelineNeutral() || !IsScenePackEnabled(activePackId))
				activePackId = id;
			const bool providerOwnsPipeline = payloadApplied && (!pack->type ||
																	Util::IEquals(pack->provider->GetManifestType(), GetPresetTypeName(*pack->type)));
			if (providerOwnsPipeline)
				UsePackPipeline(*pack->provider);
		}
		if (pack->hasBaseline)
			EnableBaseline(*pack);
		SyncLoadOrder();
		if (activePipeline == PostProcessingMode::Mode::PostProcessing && (pack->hasScenePipelineSettings || pack->hasBaselinePipelineSettings))
			++pipelineRevision;
		return hasActivePayload || pack->hasBaseline;
	},
		{}, reloadFormEdits);
	if (applied && pack->hasBaseline)
		if (const auto edited = globals::state->FindEditsUnderPack(pack->id); !edited.empty())
			QueueBaselineOverlap(pack->id, edited);
	return applied;
}

bool UnifiedPresetCatalog::DisableActivePack()
{
	if (activePackId.empty())
		return true;
	const auto id = activePackId;
	return ApplyChange([&] {
		if (const auto* pack = FindPack(id); pack && pack->provider)
			if (!UsePackPipeline(*pack->provider, false))
				return false;
		PresetState::SetDisabled(preservedState, "disabledScenePackIds", id, true);
		std::erase(enabledScenePackIds, id);
		activePackId = FindTopScenePackId();
		return true;
	});
}

bool UnifiedPresetCatalog::DisablePack(const std::string& id)
{
	const auto* pack = FindPack(id);
	if (!pack || (!pack->valid && pack->rootPath.empty()))
		return false;
	return ApplyChange([&] {
		MarkDisabled(id);
		return DeactivatePack(id);
	});
}

void UnifiedPresetCatalog::MarkDisabled(const std::string& id)
{
	PresetState::SetDisabled(preservedState, "disabledScenePackIds", id, true);
	PresetState::SetDisabled(preservedState, "disabledBaselinePackIds", id, true);
}

void UnifiedPresetCatalog::RequireManualApply(const std::string& id)
{
	MarkDisabled(id);
	SaveActiveState();
}

void UnifiedPresetCatalog::ShowStartupConflicts() const
{
	std::string names;
	for (const auto& id : startupConflictIds)
		if (const auto* pack = FindPack(id); pack && !IsScenePackEnabled(id))
			names += (names.empty() ? "" : ", ") + (pack->name.empty() ? id : pack->name);
	if (names.empty())
		return;
	const auto message = I18n::GetSingleton()->Format("menu.presets.startup_conflict", { { "packs", names } },
		"Presets not applied because they conflict with another preset: {packs}. Apply the one you want on the Presets page.");
	logger::warn("[Presets] {}", message);
	Util::Notifications::Show(message, Util::Colors::GetWarning(), ThemeManager::Constants::BASELINE_CONFLICT_TOAST_SECONDS);
}

bool UnifiedPresetCatalog::DeactivatePack(const std::string& id)
{
	std::erase(enabledScenePackIds, id);
	if (activePackId == id) {
		if (const auto* pack = FindPack(id); pack && pack->provider)
			if (!UsePackPipeline(*pack->provider, false))
				return false;
		activePackId = FindTopScenePackId();
	}
	std::erase(baselinePackIds, id);
	return true;
}

PresetContent::SettingEditResult UnifiedPresetCatalog::EditPackSetting(const std::string& id, const std::filesystem::path& relative,
	const std::string& path, const json& expected, const json& value)
{
	const std::array edits{ PresetContent::SettingEdit{ id, relative, path, expected, value } };
	return EditPackSettings(edits);
}

PresetContent::SettingEditResult UnifiedPresetCatalog::EditPackSettings(std::span<const PresetContent::SettingEdit> edits)
try {
	using Result = PresetContent::SettingEditResult;
	if (SceneSettingsManager::GetSingleton()->HasPendingContextEdit())
		return Result::Blocked;
	struct Document
	{
		json original;
		json replacement;
		bool written = false;
	};
	std::map<std::filesystem::path, Document> documents;
	std::map<std::string, std::vector<PresetContent::File>> packFiles;
	for (const auto& edit : edits) {
		const auto* pack = FindPack(edit.packId);
		if (!pack)
			return Result::Missing;
		auto [files, inserted] = packFiles.try_emplace(edit.packId);
		if (inserted)
			files->second = PresetContent::List(edit.packId);
		const auto file = std::ranges::find(files->second, edit.relative, &PresetContent::File::relative);
		if (file == files->second.end())
			return Result::Missing;
		const auto physical = Util::FileHelpers::ResolveExistingFile(file->source);
		if (physical.empty())
			return Result::Failed;
		auto [document, loaded] = documents.try_emplace(physical);
		if (loaded) {
			const auto original = Util::FileHelpers::ReadJsonObject(physical, "preset file", PresetState::kMaxDocumentBytes);
			if (!original)
				return Result::Failed;
			document->second.original = *original;
			document->second.replacement = *original;
		}
		std::string actualPath = edit.path;
		if (pack->source == SourceKind::LegacyBaseline && edit.packId.starts_with("Legacy (Global) - ")) {
			auto* feature = Feature::FindRegisteredFeatureByShortName(Util::PathHelpers::ToUtf8(edit.relative.stem()));
			if (!feature)
				return Result::Missing;
			json::json_pointer root;
			root /= feature->GetName();
			actualPath = root.to_string() + edit.path;
		}
		auto& replacement = document->second.replacement;
		Result result;
		if (edit.remove)
			result = PresetContent::RemoveSceneTarget(replacement, edit);
		else if (!edit.targetKey.empty())
			result = PresetContent::ReplaceSceneTarget(replacement, edit);
		else {
			const auto prototype = PresetContent::EditableValue(*file, edit.path);
			result = PresetContent::ReplaceSetting(replacement, actualPath, edit.expected, edit.value,
				&prototype, PresetContent::IsSceneFile(edit.relative));
		}
		if (result != Result::Changed && result != Result::Unchanged)
			return result;
	}
	std::erase_if(documents, [](const auto& document) { return document.second.original == document.second.replacement; });
	if (documents.empty())
		return Result::Unchanged;
	const bool reloadFormEdits = std::ranges::any_of(edits, [](const auto& edit) { return PresetContent::IsRecordFile(edit.relative); });
	const bool changed = ApplyChange([&] {
		for (auto& [path, document] : documents) {
			document.written = true;
			if (!Util::FileHelpers::WriteJsonAtomically(path, document.replacement, kUserSettingsIndent, "preset value"))
				return false;
		}
		Discover(false);
		return true; }, [&] {
		bool restored = true;
		for (const auto& [path, document] : documents)
			if (document.written)
				restored &= Util::FileHelpers::WriteJsonAtomically(path, document.original, kUserSettingsIndent, "preset value rollback");
		return restored; }, reloadFormEdits);
	if (!changed)
		Discover(false);
	return changed ? Result::Changed : Result::Failed;
} catch (const std::exception& error) {
	logger::error("[Presets] Could not edit a preset value: {}", error.what());
	return PresetContent::SettingEditResult::Failed;
}

bool UnifiedPresetCatalog::DeletePackSettings(const std::string& id, const std::filesystem::path& relative,
	std::span<const std::string> paths, bool entireFile)
{
	const auto* pack = FindPack(id);
	if (!pack || SceneSettingsManager::GetSingleton()->HasPendingContextEdit())
		return false;
	const auto files = PresetContent::List(id);
	const auto file = std::ranges::find(files, relative, &PresetContent::File::relative);
	if (file == files.end())
		return false;
	const auto physical = Util::FileHelpers::ResolveExistingFile(file->source);
	if (physical.empty())
		return false;
	if (entireFile) {
		const auto pending = physical.parent_path() / (physical.filename().native() + std::format(L".deleting-{}", ::GetTickCount64()));
		bool moved = false;
		const bool changed = ApplyChange([&] {
			std::error_code error;
			std::filesystem::rename(physical, pending, error);
			if (error) return false;
			moved = true;
			Discover(false);
			return true; }, [&] {
			if (!moved) return true;
			std::error_code error;
			std::filesystem::rename(pending, physical, error);
			return !error; }, PresetContent::IsRecordFile(relative));
		if (changed) {
			std::error_code error;
			std::filesystem::remove(pending, error);
		} else
			Discover(false);
		return changed;
	}
	return DeletePackSettings(id, PresetContent::Selection{ { relative, std::vector<std::string>(paths.begin(), paths.end()) } });
}

bool UnifiedPresetCatalog::DeletePackSettings(const std::string& id, const PresetContent::Selection& selection)
{
	const auto* pack = FindPack(id);
	if (!pack || selection.empty() || SceneSettingsManager::GetSingleton()->HasPendingContextEdit())
		return false;
	const bool reloadFormEdits = std::ranges::any_of(selection, [](const auto& item) { return PresetContent::IsRecordFile(item.first); });
	const auto files = PresetContent::List(id);
	struct Document
	{
		json original;
		json replacement;
		bool written = false;
	};
	std::map<std::filesystem::path, Document> documents;
	for (const auto& [relative, paths] : selection) {
		const auto file = std::ranges::find(files, relative, &PresetContent::File::relative);
		if (file == files.end() || paths.empty())
			return false;
		const auto physical = Util::FileHelpers::ResolveExistingFile(file->source);
		if (physical.empty())
			return false;
		auto [found, inserted] = documents.try_emplace(physical);
		if (inserted) {
			const auto original = Util::FileHelpers::ReadJsonObject(physical, "preset file", PresetState::kMaxDocumentBytes);
			if (!original)
				return false;
			found->second.original = *original;
			found->second.replacement = *original;
		}
		auto actualPaths = paths;
		if (pack->source == SourceKind::LegacyBaseline && id.starts_with("Legacy (Global) - ")) {
			auto* feature = Feature::FindRegisteredFeatureByShortName(Util::PathHelpers::ToUtf8(relative.stem()));
			if (!feature)
				return false;
			json::json_pointer root;
			root /= feature->GetName();
			for (auto& path : actualPaths) path = root.to_string() + path;
		}
		if (!PresetContent::RemoveSettings(found->second.replacement, actualPaths))
			return false;
	}
	const bool changed = ApplyChange([&] {
		for (auto& [path, document] : documents) {
			document.written = true;
			if (!Util::FileHelpers::WriteJsonAtomically(path, document.replacement, kUserSettingsIndent, "preset settings"))
				return false;
		}
		Discover(false);
		return true; }, [&] {
		bool restored = true;
		for (const auto& [path, document] : documents)
			if (document.written)
				restored &= Util::FileHelpers::WriteJsonAtomically(path, document.original, kUserSettingsIndent, "preset settings rollback");
		return restored; }, reloadFormEdits);
	if (!changed)
		Discover(false);
	return changed;
}

bool UnifiedPresetCatalog::CanDeletePack(const std::string& id) const
{
	const auto* pack = FindPack(id);
	if (pack && (pack->source == SourceKind::LegacyBaseline || pack->source == SourceKind::LegacyScene))
		return true;
	if (!pack || pack->source == SourceKind::Effects11Legacy || pack->rootPath.empty())
		return false;
	const auto folder = Util::PathHelpers::ToUtf8(pack->rootPath.filename());
	const auto library = pack->source == SourceKind::UnifiedPack ? Util::PathHelpers::kUnifiedPresetsSubdir : Util::PathHelpers::kEffects11PresetsSubdir;
	return Util::IsSinglePathComponent(folder) &&
	       std::ranges::any_of(Util::PathHelpers::GetCommunityShaderScanRoots(library), [&](const auto& root) {
			   return root.lexically_normal() == pack->rootPath.parent_path().lexically_normal();
		   });
}

bool UnifiedPresetCatalog::DeletePack(const std::string& id)
{
	if (!CanDeletePack(id))
		return false;
	const auto* pack = FindPack(id);
	if ((pack->source == SourceKind::LegacyBaseline || pack->source == SourceKind::LegacyScene)) {
		const bool removed = ApplyChange([&] {
			if (!DeactivatePack(id))
				return false;
			auto& hidden = preservedState["removedLegacyPackIds"];
			if (!hidden.is_array())
				hidden = json::array();
			hidden.push_back(id);
			return true;
		});
		if (removed)
			Discover(false);
		return removed;
	}
	const auto path = ResolvePackDirectory(*pack);
	if (path.empty() || !Util::IEquals(Util::PathHelpers::ToUtf8(path.filename()), Util::PathHelpers::ToUtf8(pack->rootPath.filename())) ||
		!Util::IEquals(Util::PathHelpers::ToUtf8(path.parent_path().filename()), "Presets"))
		return false;
	const auto deletedRoot = path.parent_path() / "_deleted";
	const auto destination = deletedRoot / std::format("{}-{}", Util::PathHelpers::ToUtf8(path.filename()), ::GetTickCount64());
	bool moved = false;
	const bool deleted = ApplyChange([&] {
		if (!DeactivatePack(id))
			return false;
        if (std::ranges::any_of(SettingsOverrideManager::GetSingleton()->GetBaselinePacks(), [&](const auto& source) { return source.id == id; })) {
            auto& hidden = preservedState["removedLegacyPackIds"];
            if (!hidden.is_array())
                hidden = json::array();
            hidden.push_back(id);
        }
		std::error_code error;
		std::filesystem::create_directories(deletedRoot, error);
		if (!error)
			std::filesystem::rename(path, destination, error);
		if (error) {
			logger::error("[Presets] Could not delete '{}': {}", path.string(), error.message());
			return false;
		}
		moved = true;
		return true; }, [&] {
		if (!moved)
			return true;
		std::error_code error;
		std::filesystem::rename(destination, path, error);
		return !error; });
	if (!deleted)
		return false;
	Discover(false);
	return true;
}

bool UnifiedPresetCatalog::IsBaselineEnabled(const std::string& id) const
{
	return std::ranges::find(baselinePackIds, id) != baselinePackIds.end();
}

void UnifiedPresetCatalog::ReapplyIfInUse(const std::string& id)
{
	if (IsScenePackEnabled(id) || IsBaselineEnabled(id))
		ApplyChange([] { return true; });
}

bool UnifiedPresetCatalog::PreparePackExport(const std::string& id) const
{
	const auto* pack = FindPack(id);
	return !pack || pack->source == SourceKind::UnifiedPack;
}

void UnifiedPresetCatalog::EnableBaseline(const PackInfo& pack)
{
	PresetState::SetDisabled(preservedState, "disabledBaselinePackIds", pack.id, false);
	if (!IsBaselineEnabled(pack.id))
		baselinePackIds.push_back(pack.id);
}

void UnifiedPresetCatalog::LoadSceneControl() const
{
	const auto sceneControl = PresetActivation::ResolveSceneControl(enabledScenePackIds, activePackId, sceneControlOverrides, [&](const auto& id) {
		const auto roots = GetPackRoots(id);
		return roots.empty() ? json::object() : ReadPackManifest(roots.front()).value(kSceneControlKey, json::object());
	});
	for (auto* provider : GetProviders())
		provider->ApplySceneControl(sceneControl);
}

bool UnifiedPresetCatalog::SetSceneControl(const std::string& featureShortName, bool handedOff)
try {
	auto previousOverrides = sceneControlOverrides;
	std::vector<std::pair<PresetProvider*, bool>> previousChoices;
	for (auto* provider : GetProviders())
		if (provider->HandlesFeature(featureShortName))
			previousChoices.emplace_back(provider, provider->IsFeatureHandedOff(featureShortName));
	if (previousChoices.empty())
		return false;
	try {
		for (const auto& choice : previousChoices)
			choice.first->SetFeatureHandedOff(featureShortName, handedOff);
		if (activePackId.empty())
			return true;
		sceneControlOverrides[activePackId][featureShortName] = handedOff;
		if (SaveActiveState())
			return true;
	} catch (const std::exception& error) {
		logger::error("[Presets] Could not update scene control for {}: {}", featureShortName, error.what());
	} catch (...) {
		logger::error("[Presets] Could not update scene control for {}", featureShortName);
	}
	sceneControlOverrides = std::move(previousOverrides);
	for (const auto& [provider, previous] : previousChoices) {
		try {
			provider->SetFeatureHandedOff(featureShortName, previous);
		} catch (...) {
			logger::error("[Presets] Could not restore scene control for {}", featureShortName);
		}
	}
	return false;
} catch (const std::exception& error) {
	logger::error("[Presets] Could not prepare scene control update for {}: {}", featureShortName, error.what());
	return false;
} catch (...) {
	logger::error("[Presets] Could not prepare scene control update for {}", featureShortName);
	return false;
}

void UnifiedPresetCatalog::QueueBaselineOverlap(const std::string& packId, const std::vector<Feature*>& features)
{
	if (std::ranges::find(overlapPackIds, packId) == overlapPackIds.end())
		overlapPackIds.push_back(packId);
	for (auto* feature : features)
		if (auto name = feature->GetDisplayName(); std::ranges::find(overlapFeatureNames, name) == overlapFeatureNames.end())
			overlapFeatureNames.push_back(std::move(name));

	std::string names;
	for (const auto& name : overlapFeatureNames)
		names += (names.empty() ? "" : ", ") + name;
	overlapPrompt.title = T("menu.presets.overlap_title", "Use Preset Values?");
	overlapPrompt.message = std::vformat(T("menu.presets.overlap_message",
											 "Use these preset values instead of your edits in {}?"),
		std::make_format_args(names));
	overlapPrompt.confirmLabel = T("menu.presets.overlap_use_preset", "Use Preset Values");
	overlapPrompt.cancelLabel = T("menu.presets.overlap_keep", "Keep My Changes");
	overlapPrompt.focus = Util::ConfirmationPopup::Focus::Cancel;
	overlapPrompt.Request();
}

void UnifiedPresetCatalog::DrawBaselineOverlapPrompt()
{
	if (overlapPrompt.Draw())
		for (const auto& packId : overlapPackIds)
			globals::state->ClearEditsUnderPack(packId);
	if (!overlapPrompt.IsOpen()) {
		overlapPackIds.clear();
		overlapFeatureNames.clear();
	}
}

bool UnifiedPresetCatalog::RemoveBaseline(const std::string& id)
{
	if (!IsBaselineEnabled(id))
		return false;
	return ApplyChange([&] {
		std::erase(baselinePackIds, id);
		PresetState::SetDisabled(preservedState, "disabledBaselinePackIds", id, true);
		return true;
	});
}

bool UnifiedPresetCatalog::MovePack(const std::string& id, bool raise)
{
	const auto target = FindMoveTarget(id, raise);
	if (!target)
		return false;
	return ApplyChange([&] {
		std::erase(loadOrder, id);
		loadOrder.insert(loadOrder.begin() + *target, id);
		SyncLoadOrder();
		preservedState["baseSettingsOrderCustomized"] = true;
		return true;
	});
}

std::optional<size_t> UnifiedPresetCatalog::FindMoveTarget(const std::string& id, bool raise) const
{
	const auto found = std::ranges::find(loadOrder, id);
	if (found == loadOrder.end())
		return std::nullopt;
	// Plain Effects 11 presets hold a slot but share nothing with the packs around them.
	const auto hasLayers = [&](const std::string& other) {
		const auto* pack = FindPack(other);
		return pack && pack->HasLayers();
	};
	if (raise) {
		const auto target = std::find_if(std::next(found), loadOrder.end(), hasLayers);
		return target == loadOrder.end() ? std::nullopt : std::optional<size_t>(target - loadOrder.begin());
	}
	const auto target = std::find_if(std::make_reverse_iterator(found), loadOrder.rend(), hasLayers);
	return target == loadOrder.rend() ? std::nullopt : std::optional<size_t>(loadOrder.rend() - target - 1);
}

bool UnifiedPresetCatalog::EnsureBaselineManifest(const std::filesystem::path& packRoot, const std::string& displayName)
{
	const auto manifestPath = GetPackManifestPath(packRoot);
	std::error_code ec;
	if (std::filesystem::exists(manifestPath, ec))
		return true;

	json manifest{ { PackManifest::kNameKey, displayName }, { kPresetTypeKey, GetPresetTypeName(PresetType::Baseline) } };
	PackManifest{ .version = PackManifest::kDefaultVersion, .csVersion = PresetCompatibility::CurrentCsVersionString() }.WriteDetails(manifest);
	return Util::FileHelpers::WriteJsonAtomically(manifestPath, manifest, 4, "preset pack manifest");
}

bool UnifiedPresetCatalog::OpenPresetsFolder() const
{
	const auto path = Util::PathHelpers::GetUnifiedPresetsRealPath();
	Util::FileHelpers::EnsureDirectoryExists(path);
	return Util::FileHelpers::OpenWithShell(path);
}

bool UnifiedPresetCatalog::OpenPackFolder(const std::string& id) const
{
	const auto* pack = FindPack(id);
	if (!pack)
		return false;

	if (pack->source == SourceKind::LegacyBaseline || pack->source == SourceKind::LegacyScene) {
		const auto source = Util::FileHelpers::ResolveExistingFile(pack->source == SourceKind::LegacyScene && !pack->legacySceneFiles.empty() ? pack->legacySceneFiles.front() : pack->rootPath);
		return !source.empty() && Util::FileHelpers::OpenWithShell(source.parent_path());
	}

	// Explorer is outside MO2's VFS, so resolve the pack's own file rather than the plugin's mod root.
	const auto directory = ResolvePackDirectory(*pack);
	if (directory.empty())
		return pack->source == SourceKind::Effects11Legacy && Util::FileHelpers::OpenWithShell(pack->rootPath);
	constexpr std::wstring_view extendedPrefix = LR"(\\?\)";
	constexpr std::wstring_view uncPrefix = LR"(\\?\UNC\)";
	auto path = directory.native();
	if (path.starts_with(uncPrefix))
		path.replace(0, uncPrefix.size(), LR"(\\)");
	else if (path.starts_with(extendedPrefix))
		path.erase(0, extendedPrefix.size());
	return Util::FileHelpers::OpenWithShell(path);
}

std::string UnifiedPresetCatalog::DuplicatePack(const std::string& id, const std::string& newName)
{
	const auto* pack = FindPack(id);
	const auto newId = Util::FileHelpers::SanitizeFileName(newName);
	if (!pack || pack->source != SourceKind::UnifiedPack || newId.empty() || SceneSettingsManager::IsReservedPresetName(newId) || !Util::PathHelpers::GetUnifiedPackPaths(newId).empty())
		return {};
	const auto packRoots = GetPackRoots(id);
	if (packRoots.empty())
		return {};

	PresetExportTransaction transaction(Util::PathHelpers::GetUnifiedPackPath(newId));
	if (!transaction.Prepare())
		return {};
	const auto& root = transaction.Root();
	const auto renameWithoutOverwrite = [](const std::filesystem::path& from, const std::filesystem::path& to) {
		if (std::filesystem::exists(to))
			throw std::runtime_error("'" + Util::PathHelpers::ToUtf8(to.filename()) + "' already exists in the copy");
		std::filesystem::rename(from, to);
	};
	try {
		for (const auto& packRoot : packRoots)
			std::filesystem::copy(packRoot, root, std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing);
		// The scan returns every scene file, so only <packId>_<feature>.json names carry the old id.
		for (const auto& path : SceneSettingsManager::FindPresetFiles(root, id)) {
			const auto fileName = Util::PathHelpers::ToUtf8(path.filename());
			if (fileName.starts_with(id + "_"))
				renameWithoutOverwrite(path, path.parent_path() / Util::PathHelpers::FromUtf8(newId + fileName.substr(id.size())));
		}
		if (const auto manifestPath = root / Util::PathHelpers::FromUtf8(id + ".json"); std::filesystem::exists(manifestPath))
			renameWithoutOverwrite(manifestPath, root / Util::PathHelpers::FromUtf8(newId + ".json"));

		std::string manifestError;
		auto manifest = ReadPackManifest(root, &manifestError);
		if (!manifestError.empty())
			return {};
		manifest[PackManifest::kNameKey] = newId;
		if (!Util::FileHelpers::WriteJsonAtomically(GetPackManifestPath(root), manifest, 4, "preset pack manifest") || !transaction.Commit())
			return {};
	} catch (const std::exception& e) {
		logger::error("[Presets] Failed to duplicate '{}' as '{}': {}", id, newId, e.what());
		return {};
	}
	RequireManualApply(newId);
	logger::info("[Presets] Duplicated '{}' as '{}'", id, newId);
	return newId;
}
