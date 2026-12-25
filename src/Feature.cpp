#include "Feature.h"
#include <mutex>

#include <unordered_map>

#include "FeatureIssues.h"
#include "FeatureVersions.h"
#include "Features/AtmosphericOptics.h"
#include "Features/CSEditor.h"
#include "Features/CSUtility.h"
#include "Features/CloudRelight.h"
#include "Features/CloudShadows.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DetailMaps.h"
#include "Features/DeveloperTools.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedHorizon.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/FoliageLighting.h"
#include "Features/FurShells.h"
#include "Features/GrassCollision.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/HDRDisplay.h"
#include "Features/HairSpecular.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LODBlending.h"
#include "Features/LODShadows.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PhysicalSky.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RealRain.h"
#include "Features/ReverseZ.h"
#include "Features/SceneManager.h"
#include "Features/SceneSelector.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePhysicalParticles/PhysicalBlood/PhysicalBlood.h"
#include "Features/ScreenSpacePhysicalParticles/PhysicalLeaves/PhysicalLeaves.h"
#include "Features/ScreenSpacePhysicalParticles/PhysicalSnow/PhysicalSnow.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/SnowDeformation.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/TreeWind.h"
#include "Features/UnifiedWater.h"
#include "Features/Upscaling.h"
#include "Features/VR.h"
#include "Features/VanillaFresnel.h"
#include "Features/ViewAtmosphere.h"
#include "Features/VolumetricLighting.h"
#include "Features/VolumetricShadows.h"
#include "Features/WaterEffects.h"
#include "Features/WetnessEffects.h"
#include "Features/Wind/Wind.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/Format.h"

void Feature::MigrateConfigSettings(json& settings)
{
	for (auto* feature : GetFeatureList())
		feature->MigrateLegacySettings(settings);
}

void Feature::Load(json& o_json)
{
	// AIO ships every feature's ini to every runtime; loaded must stay false
	// here on VR unless dev mode's own test-all-features bypass is active.
	if (globals::game::isVR && !SupportsVR() && !globals::state->IsDeveloperMode()) {
		loaded = false;
		logger::info("{} does not support VR, feature disabled", GetShortName());
		return;
	}

	// Convert string to wstring
	auto ini_filename = std::format("{}.ini", GetShortName());
	std::wstring ini_filename_w;
	std::ranges::copy(ini_filename, std::back_inserter(ini_filename_w));
	auto ini_path = L"Data\\Shaders\\Features\\" + ini_filename_w;

	CSimpleIniA ini;
	ini.SetUnicode();
	SI_Error rc = ini.LoadFile(ini_path.c_str());

	if (rc < 0) {
		if (!FeatureIssues::IsObsoleteFeature(GetShortName())) {
			if (installed)
				logger::warn("{} failed to load, feature disabled", ini_filename);
			else
				logger::info("{} is not installed, feature disabled", ini_filename);
		}
		loaded = false;
		return;
	}

	bool hasError = false;
	std::string errorVersion;
	FeatureIssues::FeatureIssueInfo::IssueType errorType = FeatureIssues::FeatureIssueInfo::IssueType::UNKNOWN;

	if (FeatureIssues::IsObsoleteFeature(GetShortName())) {
		hasError = true;
		errorVersion = "N/A";
		errorType = FeatureIssues::FeatureIssueInfo::IssueType::OBSOLETE;
		failedLoadedMessage = std::format("{} is an obsolete feature that has been removed", GetDisplayName());
	} else if (auto value = ini.GetValue("Info", "Version")) {
		try {
			REL::Version featureVersion(std::regex_replace(value, std::regex("-"), "."));

			// Check if feature exists in minimal versions
			REL::Version minimalFeatureVersion;
			if (!Feature::IsFeatureKnown(GetShortName(), &minimalFeatureVersion)) {
				hasError = true;
				errorVersion = value;
				errorType = FeatureIssues::FeatureIssueInfo::IssueType::UNKNOWN;
				failedLoadedMessage = std::format("{} {} is an unknown feature not supported by this {} version. This may be a feature from a development branch.", GetDisplayName(), value, Plugin::DISPLAY_NAME);
			} else {
				// Version compatibility check
				bool oldFeature = featureVersion.compare(minimalFeatureVersion) == std::strong_ordering::less;
				bool majorVersionMismatch = featureVersion.major() < minimalFeatureVersion.major();

				if (!oldFeature && !majorVersionMismatch) {
					loaded = true;
					logger::info("{} {} successfully loaded", ini_filename, value);
				} else {
					hasError = true;
					errorVersion = value;
					errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;

					std::string minimalVersionString = Util::GetFormattedVersion(minimalFeatureVersion);

					if (IsCore()) {
						failedLoadedMessage = std::format("This feature is already included as part of the core {} installation. Uninstall this feature with your mod manager.", Plugin::DISPLAY_NAME);
					} else if (majorVersionMismatch) {
						failedLoadedMessage = std::format("{} {} is too old, major version incompatibility detected. Required: {}", GetDisplayName(), value, minimalVersionString);
					} else {
						failedLoadedMessage = std::format("{} {} is an old feature version, required: {}", GetDisplayName(), value, minimalVersionString);
					}
				}
			}

			version = value;
		} catch (const std::exception& e) {
			hasError = true;
			errorVersion = value;
			errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;
			failedLoadedMessage = std::format("{} {} has invalid version format: {}", GetDisplayName(), value, e.what());
		}
	} else {
		hasError = true;
		errorVersion = "unknown";
		errorType = FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH;

		// Get the minimum required version to include in the error message
		std::string requiredVersion = Feature::GetFeatureRequiredVersion(GetShortName());

		failedLoadedMessage = std::format("The feature file for {} is missing. This feature is not installed! Version required: {}", GetDisplayName(), requiredVersion);
	}

	if (hasError) {
		loaded = false;
		logger::warn("{}", failedLoadedMessage);

		// Guard against empty shortName to prevent bogus filesystem access
		std::string shortName = GetShortName();
		if (!shortName.empty()) {
			FeatureIssues::FeatureFileInfo fileInfo = FeatureIssues::GetFeatureFileInfo(shortName);

			// For version mismatch, also pass the minimum required version
			std::string minimumVersion;
			if (errorType == FeatureIssues::FeatureIssueInfo::IssueType::VERSION_MISMATCH) {
				minimumVersion = Feature::GetFeatureRequiredVersion(shortName);
			}

			FeatureIssues::AddFeatureIssue(shortName, errorVersion, failedLoadedMessage, errorType, fileInfo, minimumVersion);

		} else {
			logger::error("Feature has empty short name, cannot add to feature issues list");
		}
	} else {
		if (!HasPersonalSettings())
			return;

		// No errors, load settings now
		if (o_json[GetName()].is_structured()) {
			logger::debug("Loading {} settings", GetName());
			try {
				LoadSettings(o_json[GetName()]);
			} catch (...) {
				logger::warn("Invalid settings for {}, using defaults and preset Baselines.", GetName());
				RestoreDefaultSettings();
				if (const auto* base = globals::state->GetFeatureBase(GetName())) {
					try {
						auto values = *base;
						LoadSettings(values);
					} catch (...) {
						logger::warn("Invalid Baseline settings for {}, using default.", GetName());
						RestoreDefaultSettings();
					}
				}
			}
		} else {
			logger::debug("Loading default settings for {}", GetName());
			RestoreDefaultSettings();
		}
	}
}

void Feature::Save(json& o_json)
{
	if (HasPersonalSettings())
		SaveSettings(o_json[GetName()]);
}

bool Feature::ValidateCache(CSimpleIniA& a_ini)
{
	auto name = GetName();
	auto ini_name = GetShortName();

	logger::info("Validating {}", name);

	auto enabledInCache = a_ini.GetBoolValue(ini_name.c_str(), "Enabled", false);
	if (enabledInCache && !loaded) {
		logger::info("Feature was uninstalled");
		return false;
	}
	if (!enabledInCache && loaded) {
		logger::info("Feature was installed");
		return false;
	}

	if (loaded) {
		auto versionInCache = a_ini.GetValue(ini_name.c_str(), "Version");
		if (!versionInCache) {
			logger::info("No cached version found. Installed {}", version);
			return false;
		}
		if (strcmp(versionInCache, version.c_str()) != 0) {
			logger::info("Change in version detected. Installed {} but {} in Disk Cache", version, versionInCache);
			return false;
		} else {
			logger::info("Installed version and cached version match.");
		}
	}

	logger::info("Cached feature is valid");
	return true;
}

void Feature::WriteDiskCacheInfo(CSimpleIniA& a_ini)
{
	auto ini_name = GetShortName();
	a_ini.SetBoolValue(ini_name.c_str(), "Enabled", loaded);
	a_ini.SetValue(ini_name.c_str(), "Version", version.c_str());
}

namespace
{
	/** @brief Every Feature instance Open Shaders knows about, independent of VR filtering. */
	const std::vector<Feature*>& GetAllFeatures()
	{
		static std::vector<Feature*> features = {
			&globals::features::truePBR,
			&globals::features::foliageLighting,
			&globals::features::volumetricShadows,
			&globals::features::grassLighting,
			&globals::features::grassCollision,
			&globals::features::grassOptimizations,
			&globals::features::screenSpaceShadows,
			&globals::features::extendedMaterials,
			&globals::features::wetnessEffects,
			&globals::features::dx12Control,
			&globals::features::lightLimitFix,
			&globals::features::dynamicCubemaps,
			&globals::features::cloudShadows,
			&globals::features::cloudRelight,
			&globals::features::proceduralSun,
			&globals::features::proceduralAurora,
			&globals::features::atmosphericOptics,
			&globals::features::waterEffects,
			&globals::features::screenSpacePhysicalParticles,
			&globals::features::physicalBlood,
			&globals::features::physicalLeaves,
			&globals::features::physicalSnow,
			&globals::features::performanceOverlay,
			&globals::features::subsurfaceScattering,
			&globals::features::lodShadows,
			&globals::features::terrainShadows,
			&globals::features::screenSpaceGI,
			&globals::features::skylighting,
			&globals::features::skySync,
			&globals::features::terrainBlending,
			&globals::features::terrainHelper,
			&globals::features::vanillaFresnel,
			&globals::features::volumetricLighting,
			&globals::features::viewAtmosphere,
			&globals::features::lodBlending,
			&globals::features::hairSpecular,
			&globals::features::interiorSun,
			&globals::features::detailMaps,
			&globals::features::furShells,
			&globals::features::terrainVariation,
			&globals::features::ibl,
			&globals::features::extendedTranslucency,
			&globals::features::upscaling,
			&globals::features::developerTools,
			&globals::features::csEditor,
			&globals::features::sceneSelector,
			&globals::features::csUtility,
			&globals::features::wind,
			&globals::features::sceneManager,
			&globals::features::screenshotFeature,
			&globals::features::linearLighting,
			&globals::features::effects11,
			&globals::features::realRain,
			&globals::features::unifiedWater,
			&globals::features::extendedHorizon,
			&globals::features::treeWind,
			&globals::features::exponentialHeightFog,
			&globals::features::hdrDisplay,
			&globals::features::physicalSky,
			&globals::features::snowCover,
			&globals::features::snowDeformation,
			&globals::features::skin,
			&globals::features::reverseZ,
			&globals::features::postProcessing
		};
		return features;
	}
}

/**
 * @brief Provides access to the registry of all known features.
 * @return A constant reference to the vector of all known feature instances.
 */
const std::vector<Feature*>& Feature::GetFeatureList()
{
	if (globals::game::isVR) {
		// Helper function to build VR feature list
		static auto BuildVRList = []() -> std::vector<Feature*> {
			auto v = GetAllFeatures();
			v.push_back(&globals::features::vr);

			// In developer mode, keep all features for testing
			// In production mode, filter to VR-compatible only
			if (!globals::state->IsDeveloperMode()) {
				std::erase_if(v, [](Feature* a) { return !a->SupportsVR(); });
			}
			return v;
		};

		// Cache the VR feature list but invalidate when developer mode changes
		static std::vector<Feature*> featuresVR;
		static bool cachedDevMode = false;

		bool currentDevMode = globals::state->IsDeveloperMode();
		if (featuresVR.empty() || currentDevMode != cachedDevMode) {
			featuresVR = BuildVRList();
			cachedDevMode = currentDevMode;
		}

		return featuresVR;
	} else {
		return GetAllFeatures();
	}
}

namespace
{
	template <typename Predicate>
	std::vector<Feature*> FilterFeatureList(Predicate&& a_wants)
	{
		std::vector<Feature*> v;
		for (auto* feature : Feature::GetFeatureList()) {
			if (a_wants(feature))
				v.push_back(feature);
		}
		return v;
	}
}

const std::vector<Feature*>& Feature::GetRenderPassHookFeatures()
{
	// Built once from the full feature list; VR developer mode's feature-list toggle (see
	// GetFeatureList() above) won't retroactively add/remove hook features until restart.
	static const std::vector<Feature*> hookFeatures = FilterFeatureList([](Feature* f) { return f->WantsRenderPassHook(); });
	return hookFeatures;
}

void Feature::ApplyDrawHooks()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsDrawHook(); });
	for (auto* feature : features) {
		if (feature->loaded)
			feature->OnDraw();
	}
}

const std::vector<Feature*>& Feature::GetDepthPrepassReadyHookFeatures()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsDepthPrepassReadyHook(); });
	return features;
}

const std::vector<Feature*>& Feature::GetOpaqueRasterReadyHookFeatures()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsOpaqueRasterReadyHook(); });
	return features;
}

const std::vector<Feature*>& Feature::GetPreShadowMapsHookFeatures()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsPreShadowMapsHook(); });
	return features;
}

void Feature::ApplyDepthPrepassReadyHooks()
{
	ForEachLoadedFeature(GetDepthPrepassReadyHookFeatures(), "OnDepthPrepassReady", [](Feature* feature) { feature->OnDepthPrepassReady(); }, true);
}

void Feature::ApplyOpaqueRasterReadyHooks()
{
	ForEachLoadedFeature(GetOpaqueRasterReadyHookFeatures(), "OnOpaqueRasterReady", [](Feature* feature) { feature->OnOpaqueRasterReady(); }, true);
}

void Feature::ApplyPreShadowMapsCompleteHooks()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsPreShadowMapsCompleteHook(); });
	ForEachLoadedFeature(features, "OnPreShadowMapsComplete", [](Feature* feature) { feature->OnPreShadowMapsComplete(); });
}

namespace
{
	const std::vector<Feature*>& WorldCameraHookFeatures()
	{
		static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsWorldCameraHooks(); });
		return features;
	}
}

void Feature::ApplyWorldCameraBuiltHooks(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter)
{
	ForEachLoadedFeature(WorldCameraHookFeatures(), "OnWorldCameraBuilt", [&](Feature* feature) { feature->OnWorldCameraBuilt(a_entry, a_jitter); });
}

void Feature::ApplyWorldCameraPublishedHooks()
{
	ForEachLoadedFeature(WorldCameraHookFeatures(), "OnWorldCameraPublished", [](Feature* feature) { feature->OnWorldCameraPublished(); });
}

void Feature::ApplyFrameJitterReadyHooks()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsFrameJitterReadyHook(); });
	ForEachLoadedFeature(features, "OnFrameJitterReady", [](Feature* feature) { feature->OnFrameJitterReady(); });
}

void Feature::ApplyPreShadowMapsHooks()
{
	ForEachLoadedFeature(GetPreShadowMapsHookFeatures(), "PreShadowMaps", [](Feature* feature) { feature->PreShadowMaps(); }, true);
}

void Feature::ApplyPostShadowMapsHooks()
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsPostShadowMapsHook(); });
	ForEachLoadedFeature(features, "PostShadowMaps", [](Feature* feature) { feature->PostShadowMaps(); }, true);
}

void Feature::ApplyPointLightColorOverrides(float3& a_color)
{
	static const auto features = FilterFeatureList([](Feature* feature) { return feature->WantsPointLightColorOverride(); });
	for (auto* feature : features) {
		if (feature->loaded)
			feature->OverridePointLightColor(a_color);
	}
}

const std::vector<Feature*>& Feature::GetRenderPassValidationFeatures()
{
	static const std::vector<Feature*> validationFeatures = FilterFeatureList([](Feature* f) { return f->loaded && f->WantsRenderPassSkipHook() && f->RequiresEarlyRenderPassValidation(); });
	return validationFeatures;
}

const std::vector<Feature*>& Feature::GetRenderPassSkipFeatures()
{
	static const std::vector<Feature*> skipFeatures = FilterFeatureList([](Feature* f) { return f->WantsRenderPassSkipHook() && !std::ranges::contains(GetRenderPassValidationFeatures(), f); });
	return skipFeatures;
}

const std::vector<Feature*>& Feature::GetFrameBufferFixupFeatures()
{
	static const std::vector<Feature*> fixupFeatures = FilterFeatureList([](Feature* f) { return f->WantsFrameBufferFixup(); });
	return fixupFeatures;
}

const std::vector<Feature*>& Feature::GetGrassMeshHookFeatures()
{
	static const std::vector<Feature*> hookFeatures = FilterFeatureList([](Feature* f) { return f->loaded && f->WantsGrassMeshHooks(); });
	return hookFeatures;
}

bool Feature::IsPixelOnlyShaderDefine(std::string_view name)
{
	return std::ranges::any_of(GetAllFeatures(), [name](Feature* feature) {
		return std::ranges::contains(feature->GetPixelOnlyShaderDefines(), name);
	});
}

Feature* Feature::FindRegisteredFeatureByShortName(const std::string& shortName)
{
	for (auto* feature : GetAllFeatures()) {
		if (feature->GetShortName() == shortName)
			return feature;
	}
	// The VR feature is added to GetFeatureList() dynamically rather than living
	// in the base registry, since it only exists at all when running on VR.
	if (shortName == "VR")
		return &globals::features::vr;
	return nullptr;
}

void Feature::ApplyPerformanceProfileToAll(PerfProfile profile)
{
	for (auto* feature : GetFeatureList()) {
		if (!feature->loaded)
			continue;
		if (feature->PerformanceSectionRequiresVR() && !globals::game::isVR)
			continue;
		// One feature's failure must not abort the broadcast to the rest.
		try {
			feature->ApplyPerformanceProfile(profile);
		} catch (const std::exception& e) {
			logger::error("ApplyPerformanceProfileToAll: {} threw: {}", feature->GetShortName(), e.what());
		} catch (...) {
			logger::error("ApplyPerformanceProfileToAll: {} threw (unknown)", feature->GetShortName());
		}
	}
}

void Feature::NotifyLoadingMenuEvent(bool opening)
{
	static const auto subscribers = FilterFeatureList([](Feature* feature) { return feature->WantsLoadingMenuEvent(); });
	for (auto* feature : subscribers) {
		if (!feature->loaded)
			continue;
		try {
			feature->OnLoadingMenuEvent(opening);
		} catch (const std::exception& error) {
			logger::error("{} loading notification failed: {}", feature->GetShortName(), error.what());
		} catch (...) {
			logger::error("{} loading notification failed", feature->GetShortName());
		}
	}
}

Feature* Feature::FindFeatureByShortName(const std::string& shortName)
{
	const auto& features = GetFeatureList();
	const bool developerMode = globals::game::isVR && globals::state->IsDeveloperMode();
	thread_local const std::vector<Feature*>* indexedFeatureList = nullptr;
	thread_local bool indexedDeveloperMode = false;
	thread_local std::unordered_map<std::string, Feature*> featuresByShortName;

	// Developer Mode rebuilds the VR list in place, so invalidate its name index too.
	if (indexedFeatureList != &features || indexedDeveloperMode != developerMode) {
		featuresByShortName.clear();
		featuresByShortName.reserve(features.size());
		for (auto* feature : features)
			featuresByShortName.emplace(feature->GetShortName(), feature);
		indexedFeatureList = &features;
		indexedDeveloperMode = developerMode;
	}

	const auto it = featuresByShortName.find(shortName);
	return it != featuresByShortName.end() && it->second->loaded ? it->second : nullptr;
}

const Feature::FeatureReplacement* Feature::FindDeclaredReplacement(std::string_view featureShortName) const
{
	for (const auto& replacement : GetFeatureReplacements()) {
		if (replacement.shortName == featureShortName)
			return &replacement;
	}
	return nullptr;
}

bool Feature::IsFeatureReplaced(std::string_view featureShortName, ReplacementState state)
{
	static const auto providers = FilterFeatureList([](Feature* feature) { return !feature->GetFeatureReplacements().empty(); });
	for (auto* provider : providers) {
		if (!provider->FindDeclaredReplacement(featureShortName))
			continue;
		if (state == ReplacementState::Effective ? provider->HasActiveFeatureReplacements() : provider->HasRequestedFeatureReplacements())
			return true;
	}
	return false;
}

const char* Feature::GetSettingsLockReason(std::string_view featureShortName) const
{
	const auto* replacement = FindDeclaredReplacement(featureShortName);
	return replacement && replacement->settingsLockReason && HasActiveFeatureReplacements() ? replacement->settingsLockReason() : nullptr;
}

Feature::SettingsLock Feature::FindSettingsLock(std::string_view featureShortName)
{
	for (auto* feature : GetFeatureList()) {
		if (feature->loaded) {
			if (const auto* reason = feature->GetSettingsLockReason(featureShortName))
				return { feature, reason };
		}
	}
	return {};
}

bool Feature::FindSceneExposure(SceneExposure& a_out)
{
	return FindLoadedFeature([&](Feature* f) { return f->GetSceneExposure(a_out); }) != nullptr;
}

std::vector<std::string> Feature::GetLoadedFeatureNames()
{
	std::vector<std::string> names;
	for (auto* feature : GetFeatureList()) {
		if (feature->loaded)
			names.push_back(feature->GetShortName());
	}
	std::sort(names.begin(), names.end());
	return names;
}

void Feature::DisableForConflict(std::string_view a_conflict)
{
	loaded = false;
	const std::string conflict(a_conflict);
	conflictMessage = std::vformat(T("menu.features.disabled_by_conflict", "This feature is disabled because {} was detected. They cannot be used together."), std::make_format_args(conflict));
	FeatureIssues::AddFeatureIssue(GetShortName(), version, conflictMessage, FeatureIssues::FeatureIssueInfo::IssueType::CONFLICT);
	logger::warn("[{}] {}", GetDisplayName(), conflictMessage);
}

bool Feature::ToggleAtBootSetting()
{
	if (IsAlwaysEnabled())
		return false;
	auto state = globals::state;
	const std::string featureName = GetShortName();
	auto disabled = state->IsFeatureDisabled(featureName);
	state->SetFeatureBootEnabled(featureName, disabled);

	return state->IsFeatureDisabled(featureName);  // Return the new state
}

bool Feature::ReapplyOverrideSettings()
{
	return globals::state->ClearFeatureEditsUnderBaselines(this);
}

json Feature::SelectCurrentPageSettings(const json& settings) const
{
	if (!HasScopedDefaultSettings())
		return settings;
	json selected = json::object();
	for (const auto& key : GetCurrentPageSettingKeys())
		if (const auto value = settings.find(key); value != settings.end())
			selected[key] = *value;
	return selected;
}

bool Feature::RestoreCurrentPageSavedSettings()
{
	return globals::state->RestoreSavedFeatureSettings(this, true);
}

bool Feature::ReapplyCurrentPageOverrideSettings()
{
	if (!HasScopedOverrideSettings())
		return ReapplyOverrideSettings();
	const auto keys = GetCurrentPageSettingKeys();
	if (keys.empty())
		return false;
	const std::vector<std::string_view> views(keys.begin(), keys.end());
	return ReapplyOverrideSettingsForKeys(views);
}

bool Feature::ReapplyOverrideSettingsForKeys(std::span<const std::string_view> settingKeys)
{
	return globals::state->ClearFeatureEditsUnderBaselines(this, settingKeys);
}

std::string Feature::GetDisplayCategory() const
{
	const auto category = GetCategory();
	if (category == FeatureCategories::kCharacters)
		return T("feature.category.characters", "Characters");
	if (category == FeatureCategories::kDisplay)
		return T("feature.category.display", "Display");
	if (category == FeatureCategories::kDX12)
		return T("feature.category.dx12", "DX12");
	if (category == FeatureCategories::kFoliage)
		return T("feature.category.grass", "Foliage");
	if (category == FeatureCategories::kLandscapeAndTextures)
		return T("feature.category.landscape_and_textures", "Landscape & Textures");
	if (category == FeatureCategories::kLighting)
		return T("feature.category.lighting", "Lighting");
	if (category == FeatureCategories::kMaterials)
		return T("feature.category.materials", "Materials");
	if (category == FeatureCategories::kOther)
		return T("feature.category.other", "Other");
	if (category == FeatureCategories::kPostProcessing)
		return T("feature.category.post_processing", "Post-Processing");
	if (category == FeatureCategories::kSky)
		return T("feature.category.sky", "Sky & Atmospherics");
	if (category == FeatureCategories::kUtility)
		return T("feature.category.utility", "Utilities");
	if (category == FeatureCategories::kWater)
		return T("feature.category.water", "Water");

	return std::string(category);
}

std::string Feature::GetReleaseStageTag(ReleaseStage stage)
{
	switch (stage) {
	case ReleaseStage::Alpha:
		return T("menu.features.tag_alpha", "[ALPHA]");
	case ReleaseStage::Beta:
		return T("menu.features.tag_beta", "[BETA]");
	default:
		return {};
	}
}

ImVec4 Feature::GetReleaseStageColor(ReleaseStage stage)
{
	const auto& status = globals::menu->GetTheme().StatusPalette;
	return stage == ReleaseStage::Alpha ? status.Error : status.Warning;
}

void Feature::DrawUnloadedUI()
{
	// Prioritize detailed failure message if available
	if (!failedLoadedMessage.empty()) {
		// Use error color for all failure messages
		auto& themeSettings = Menu::GetSingleton()->GetTheme();
		ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", failedLoadedMessage.c_str());
		return;
	}

	// Fallback: Always show missing file message when no specific failure message exists
	auto& themeSettings = Menu::GetSingleton()->GetTheme();
	// Get the minimum required version to include in the error message
	std::string requiredVersion = Feature::GetFeatureRequiredVersion(GetShortName());

	auto missingFileMessage = std::format("The feature file for {} is missing. This feature is not installed! Version required: {}", GetDisplayName(), requiredVersion);
	ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", missingFileMessage.c_str());

	// Also show feature summary if available
	auto [description, keyFeatures] = GetFeatureSummary();
	if (!description.empty()) {
		ImGui::Spacing();
		ImGui::TextWrapped("%s", description.c_str());
	}

	if (!keyFeatures.empty()) {
		if (description.empty()) {
			ImGui::Spacing();
		}
		ImGui::TextWrapped("%s", T("feature.key_features", "Key features:"));
		for (const auto& feature : keyFeatures) {
			ImGui::BulletText("%s", feature.c_str());
		}
	}
}

std::string Feature::GetFeatureRequiredVersion(const std::string& shortName)
{
	if (shortName.empty()) {
		return "unknown";
	}
	auto iter = FeatureVersions::FEATURE_MINIMAL_VERSIONS.find(shortName);
	if (iter != FeatureVersions::FEATURE_MINIMAL_VERSIONS.end()) {
		return Util::GetFormattedVersion(iter->second);
	}

	return "unknown";
}

std::string Feature::CurrentShortName(const std::string& shortName)
{
	static const auto currentByLegacy = [] {
		std::unordered_map<std::string, std::string> index;
		for (auto* feature : GetAllFeatures())
			if (auto legacy = feature->GetLegacyNames(); !legacy.shortName.empty())
				index.emplace(std::move(legacy.shortName), feature->GetShortName());
		return index;
	}();

	const auto it = currentByLegacy.find(shortName);
	return it != currentByLegacy.end() ? it->second : shortName;
}

bool Feature::IsFeatureKnown(const std::string& shortName, REL::Version* outVersion)
{
	if (shortName.empty()) {
		return false;
	}

	auto iter = FeatureVersions::FEATURE_MINIMAL_VERSIONS.find(shortName);
	if (iter != FeatureVersions::FEATURE_MINIMAL_VERSIONS.end()) {
		if (outVersion) {
			*outVersion = iter->second;
		}
		return true;
	}

	return false;
}
