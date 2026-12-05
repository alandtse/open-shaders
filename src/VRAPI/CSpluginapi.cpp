#include "VRAPI/CSpluginapi.h"

#include "CSEditor/EditorWindow.h"
#include "Feature.h"
#include "Features/CSEditor.h"
#include "Features/Effects11.h"
#if defined(ENABLE_EFFECTS11)
#	include "Features/Effects11/Editor/Effects11Editor.h"
#endif
#include "Features/LightLimitFix.h"
#include "Features/PerformanceOverlay.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/Upscaling.h"
#include "Features/VolumetricLighting.h"
#include "Features/Wind/Wind.h"
#include "Globals.h"
#include "Menu.h"
#include "Menu/HomePageRenderer.h"
#include "Menu/MenuActionControls.h"
#include "PostProcessingMode.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/SettingsPatch.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <new>
#include <optional>

namespace CSPluginAPI
{
	namespace
	{
		constexpr const char* kFeatureUpscaling = "Upscaling";
		constexpr const char* kFeatureScreenSpaceGI = "ScreenSpaceGI";
		constexpr const char* kFeatureScreenSpaceShadows = "ScreenSpaceShadows";
		constexpr const char* kFeatureLightLimitFix = "LightLimitFix";
		constexpr const char* kFeatureVolumetricLighting = "VolumetricLighting";

		// Reserved staging key. The target field depends on Streamline's DLSS availability,
		// which isn't final until the D3D device-creation hook runs -- later than the
		// kPostLoad handshake a consumer may call from -- so resolution is deferred to
		// ProcessStagedSettings on the render thread instead of read at stage time.
		constexpr const char* kDeferredUpscaleMethod = "__deferredUpscaleMethod";

		std::mutex stagedMutex;
		// Per-feature coalesced patches: a later write to the same key supersedes the
		// earlier one, and the whole map lands at the next frame boundary.
		std::map<std::string, json> stagedPatches;

		CSInterface001 g_interface001;
		constexpr std::size_t kMenuActionCount = static_cast<std::size_t>(MenuAction::kEffects11Editor) + 1;
		MenuActionControls<MenuActionState, kMenuActionCount> menuActions;
		std::atomic<bool> publishMenuActions{ false };

		MenuActionState ToActionState(bool active)
		{
			return active ? MenuActionState::kActive : MenuActionState::kInactive;
		}

		MenuActionState ReadMenuActionState(const Menu& menu, MenuAction action)
		{
			switch (action) {
			case MenuAction::kMainMenu:
				return ToActionState(menu.IsOpen());
			case MenuAction::kEditor:
				if (const auto* editor = EditorWindow::GetSingleton(); editor && globals::features::csEditor.loaded)
					return ToActionState(editor->open);
				break;
			case MenuAction::kPerformanceOverlay:
				if (auto& overlay = globals::features::performanceOverlay; overlay.loaded)
					return ToActionState(overlay.IsOverlayVisible());
				break;
			case MenuAction::kEffects:
				if (const auto* cache = globals::shaderCache)
					return ToActionState(cache->IsEnabled());
				break;
			case MenuAction::kEffects11:
#if defined(ENABLE_EFFECTS11)
				if (globals::features::effects11.loaded)
					return ToActionState(PostProcessingMode::Get() == PostProcessingMode::Mode::Effects11);
#endif
				break;
			case MenuAction::kEffects11Editor:
#if defined(ENABLE_EFFECTS11)
				if (globals::features::effects11.loaded)
					return ToActionState(Effects11Editor::GetSingleton().IsOpen());
#endif
				break;
			}
			return MenuActionState::kUnavailable;
		}

		void ApplyMenuAction(Menu& menu, MenuAction action, bool active)
		{
			const auto state = ReadMenuActionState(menu, action);
			if (state == MenuActionState::kUnavailable || state == ToActionState(active))
				return;

			switch (action) {
			case MenuAction::kMainMenu:
				{
					const auto* editor = EditorWindow::GetSingleton();
					if (!active || !editor || !editor->open)
						menu.SetVisible(active);
					break;
				}
			case MenuAction::kEditor:
				if (active) {
					if (!HomePageRenderer::ShouldShowFirstTimeSetup())
						CSEditor::ToggleEditorWindow();
				} else if (auto* editor = EditorWindow::GetSingleton()) {
					if (editor->IsInPreviewMode())
						editor->ExitPreviewMode();
					editor->RequestClose();
				}
				break;
			case MenuAction::kPerformanceOverlay:
				globals::features::performanceOverlay.SetShowInOverlay(active);
				break;
			case MenuAction::kEffects:
				globals::shaderCache->SetEnabled(active);
				break;
			case MenuAction::kEffects11:
#if defined(ENABLE_EFFECTS11)
				globals::features::effects11.ToggleEnabled();
#endif
				break;
			case MenuAction::kEffects11Editor:
#if defined(ENABLE_EFFECTS11)
				if (!active || !HomePageRenderer::ShouldShowFirstTimeSetup())
					Effects11Editor::GetSingleton().Toggle();
#endif
				break;
			}
		}

		bool IsValidInterfaceRequest(const SKSE::MessagingInterface::Message* message)
		{
			return message &&
			       message->type == CSMessage::kMessage_GetInterface &&
			       message->data &&
			       message->dataLen >= sizeof(CSMessage);
		}

		// kHoshipa/kUltraQuality are ABI-valid but have no matching quality mode in this
		// build; values 0-4 map 1:1 onto Upscaling::QualityMode.
		std::optional<uint32_t> UpscalePresetToQualityMode(UpscalePreset preset)
		{
			switch (preset) {
			case UpscalePreset::kNativeAA:
			case UpscalePreset::kQuality:
			case UpscalePreset::kBalanced:
			case UpscalePreset::kPerformance:
			case UpscalePreset::kUltraPerformance:
				return static_cast<uint32_t>(preset);
			case UpscalePreset::kHoshipa:
			case UpscalePreset::kUltraQuality:
				logger::warn("[CS API] Upscaler preset {} is not supported by this build; ignoring", static_cast<uint32_t>(preset));
				return std::nullopt;
			default:
				logger::warn("[CS API] Ignoring invalid upscaler preset value {}", static_cast<uint32_t>(preset));
				return std::nullopt;
			}
		}

		// API kJ..kM map to presetDLSS combo slots 1..4 (slot 0 = Default/auto).
		// kF is ABI-valid but this build's DLSS integration has no preset F.
		std::optional<uint32_t> DLSSProfileToPresetDLSS(DLSSProfile profile)
		{
			switch (profile) {
			case DLSSProfile::kJ:
				return 1u;
			case DLSSProfile::kK:
				return 2u;
			case DLSSProfile::kL:
				return 3u;
			case DLSSProfile::kM:
				return 4u;
			case DLSSProfile::kF:
				logger::warn("[CS API] DLSS profile F is not supported by this build; ignoring");
				return std::nullopt;
			default:
				logger::warn("[CS API] Ignoring invalid DLSS profile value {}", static_cast<uint32_t>(profile));
				return std::nullopt;
			}
		}

		DLSSProfile PresetDLSSToDLSSProfile(uint32_t presetDLSS)
		{
			switch (presetDLSS) {
			case 2:
				return DLSSProfile::kK;
			case 3:
				return DLSSProfile::kL;
			case 4:
				return DLSSProfile::kM;
			default:
				// 1 = J; 0 = Default, whose Streamline auto-selection also resolves to J.
				return DLSSProfile::kJ;
			}
		}

		// API and internal UpscaleMethod enums share values 0-3; validate rather than trust.
		std::optional<uint32_t> ValidateUpscaleMethod(UpscaleMethod method)
		{
			switch (method) {
			case UpscaleMethod::kNone:
			case UpscaleMethod::kTAA:
			case UpscaleMethod::kFSR:
			case UpscaleMethod::kDLSS:
				return static_cast<uint32_t>(method);
			default:
				logger::warn("[CS API] Ignoring invalid upscaler method value {}", static_cast<uint32_t>(method));
				return std::nullopt;
			}
		}

		UpscaleMethod FromInternalUpscaleMethod(Upscaling::UpscaleMethod method)
		{
			switch (method) {
			case Upscaling::UpscaleMethod::kTAA:
				return UpscaleMethod::kTAA;
			case Upscaling::UpscaleMethod::kFSR:
				return UpscaleMethod::kFSR;
			case Upscaling::UpscaleMethod::kDLSS:
				return UpscaleMethod::kDLSS;
			case Upscaling::UpscaleMethod::kNONE:
			default:
				return UpscaleMethod::kNone;
			}
		}

		void StagePatch(const char* a_shortName, const json& a_patch)
		{
			if (!a_patch.is_object())
				return;
			std::scoped_lock lock(stagedMutex);
			auto& slot = stagedPatches[a_shortName];
			// Merge into a temporary: a throwing merge must not leave a half-built
			// patch in the map for the next drain to apply.
			json merged = slot;
			merged.merge_patch(a_patch);
			slot = std::move(merged);
		}

		// Rewrites kDeferredUpscaleMethod to the field it actually targets, now that
		// Streamline's DLSS availability is known. Mirrors GetUpscaleMethod()'s
		// no-PerfMode branch: without DLSS the no-DLSS preference is the live field,
		// and DLSS there coerces to FSR.
		void ResolveDeferredKeys(json& a_patch)
		{
			const auto it = a_patch.find(kDeferredUpscaleMethod);
			if (it == a_patch.end())
				return;
			const auto method = it->get<uint32_t>();
			a_patch.erase(it);
			if (globals::features::upscaling.streamline.featureDLSS)
				a_patch["upscaleMethod"] = method;
			else
				a_patch["upscaleMethodNoDLSS"] = std::min(method, static_cast<uint32_t>(UpscaleMethod::kFSR));
		}
	}

	void* GetApi(unsigned int revisionNumber)
	{
		// Accept revision 0 as "latest" and keep older revisions available for
		// already-compiled consumers. New revisions only append vtable entries.
		if (revisionNumber != 0 &&
			revisionNumber != CSInterfaceRevision001 &&
			revisionNumber != CSInterfaceRevision002 &&
			revisionNumber != CSInterfaceRevision003 &&
			revisionNumber != CSInterfaceRevision004 &&
			revisionNumber != CSInterfaceRevision) {
			return nullptr;
		}

		if (revisionNumber == 0 || revisionNumber == CSInterfaceRevision005)
			publishMenuActions.store(true, std::memory_order_relaxed);
		return &g_interface001;
	}

	void PublishMenuActionStates(Menu& menu)
	{
		if (!publishMenuActions.load(std::memory_order_relaxed))
			return;
		for (std::size_t index = 0; index < kMenuActionCount; ++index)
			menuActions.Publish(index, ReadMenuActionState(menu, static_cast<MenuAction>(index)));
	}

	bool IsNativeMenuHotkeyEnabled(MenuAction action)
	{
		return menuActions.IsHotkeyEnabled(static_cast<std::size_t>(action));
	}

	MenuActionState CSInterface001::GetMenuActionState(MenuAction action)
	{
		return menuActions.Read(static_cast<std::size_t>(action));
	}

	bool CSInterface001::SetMenuActionActive(MenuAction action, bool active)
	{
		if (GetMenuActionState(action) == MenuActionState::kUnavailable)
			return false;
		auto* menu = Menu::GetSingleton();
		menu->RequestRenderTask([menu, action, active]() { ApplyMenuAction(*menu, action, active); });
		return true;
	}

	bool CSInterface001::IsMenuHotkeyEnabled(MenuAction action)
	{
		return IsNativeMenuHotkeyEnabled(action);
	}

	bool CSInterface001::SetMenuHotkeyEnabled(MenuAction action, bool enabled)
	{
		return menuActions.SetHotkeyEnabled(static_cast<std::size_t>(action), enabled);
	}

	void ModMessageHandler(SKSE::MessagingInterface::Message* message)
	{
		if (!IsValidInterfaceRequest(message)) {
			return;
		}

		auto* csMessage = static_cast<CSMessage*>(message->data);
		csMessage->GetApiFunction = GetApi;
		logger::info("Provided Community Shaders plugin interface to {}", message->sender ? message->sender : "<unknown>");
	}

	void ProcessStagedSettings()
	{
		std::map<std::string, json> pending;
		{
			std::scoped_lock lock(stagedMutex);
			if (stagedPatches.empty())
				return;
			pending.swap(stagedPatches);
		}
		State::SettingsLayerGuard settingsLayerGuard;
		for (auto& [shortName, patch] : pending) {
			auto* feature = Feature::FindFeatureByShortName(shortName);
			if (!feature) {
				logger::warn("[CS API] Dropping staged settings for unloaded feature '{}'", shortName);
				continue;
			}
			std::vector<std::string> unknown;
			try {
				ResolveDeferredKeys(patch);
				if (!Util::Settings::ApplyPatch(*feature, patch, unknown)) {
					std::string keys;
					for (const auto& key : unknown)
						keys += (keys.empty() ? "" : ", ") + key;
					logger::warn("[CS API] Dropped staged settings for '{}': unrecognized key(s) {}", shortName, keys);
				}
			} catch (const std::exception& e) {
				logger::error("[CS API] Applying staged settings for '{}' threw: {}", shortName, e.what());
			}
		}
	}

	unsigned int CSInterface001::getBuildNumber()
	{
		return CSBuildNumber;
	}

	bool CSInterface001::GetSSSEnabled()
	{
		return globals::features::screenSpaceShadows.bendSettings.Enable != 0;
	}

	void CSInterface001::SetSSSEnabled(bool enabled)
	{
		StagePatch(kFeatureScreenSpaceShadows, { { "Enable", enabled ? 1u : 0u } });
	}

	bool CSInterface001::GetSSGIEnabled()
	{
		return globals::features::screenSpaceGI.settings.Enabled;
	}

	void CSInterface001::SetSSGIEnabled(bool enabled)
	{
		StagePatch(kFeatureScreenSpaceGI, { { "Enabled", enabled } });
	}

	bool CSInterface001::GetVolumetricLightingExteriorEnabled()
	{
		return globals::features::volumetricLighting.settings.ExteriorEnabled;
	}

	void CSInterface001::SetVolumetricLightingExteriorEnabled(bool enabled)
	{
		StagePatch(kFeatureVolumetricLighting, { { "ExteriorEnabled", enabled } });
	}

	UpscalePreset CSInterface001::GetUpscalePreset()
	{
		auto& upscaling = globals::features::upscaling;
		// While PerfMode's render-target hook is active the boot-latched preset is the
		// one actually rendering; report it rather than a pending selection.
		const uint32_t mode = upscaling.perfMode.IsHookActive() ?
		                          upscaling.bootSnapshot.Boot(&Upscaling::Settings::qualityMode) :
		                          upscaling.settings.qualityMode;
		return static_cast<UpscalePreset>(std::min(mode, static_cast<uint32_t>(Upscaling::QualityMode::kUltraPerformance)));
	}

	void CSInterface001::SetUpscalePreset(UpscalePreset preset)
	{
		if (const auto qualityMode = UpscalePresetToQualityMode(preset))
			StagePatch(kFeatureUpscaling, { { "qualityMode", *qualityMode } });
	}

	bool CSInterface001::GetLightLimitFixContactShadowsEnabled()
	{
		return globals::features::lightLimitFix.settings.EnableContactShadows;
	}

	void CSInterface001::SetLightLimitFixContactShadowsEnabled(bool enabled)
	{
		StagePatch(kFeatureLightLimitFix, { { "EnableContactShadows", enabled } });
	}

	DLSSProfile CSInterface001::GetDLSSProfile()
	{
		return PresetDLSSToDLSSProfile(globals::features::upscaling.settings.presetDLSS);
	}

	void CSInterface001::SetDLSSProfile(DLSSProfile profile)
	{
		if (const auto presetDLSS = DLSSProfileToPresetDLSS(profile))
			StagePatch(kFeatureUpscaling, { { "presetDLSS", *presetDLSS } });
	}

	bool CSInterface001::GetRenderAtUpscaleResEnabled()
	{
		return globals::features::upscaling.settings.renderAtUpscaleRes;
	}

	void CSInterface001::SetRenderAtUpscaleResEnabled(bool enabled)
	{
		StagePatch(kFeatureUpscaling, { { "renderAtUpscaleRes", enabled } });
	}

	bool CSInterface001::GetRenderAtUpscaleResActive()
	{
		return globals::features::upscaling.perfMode.IsHookActive();
	}

	void CSInterface001::SetVRUpscalingTransitionProfile(bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile)
	{
		// No dynamic relatch staging in this build: validate everything, then stage the
		// plain settings writes together (restart-gated fields apply on next boot).
		const auto qualityMode = UpscalePresetToQualityMode(preset);
		const auto presetDLSS = DLSSProfileToPresetDLSS(profile);
		if (!qualityMode || !presetDLSS)
			return;

		StagePatch(kFeatureUpscaling, {
										  { "renderAtUpscaleRes", renderScaleModeEnabled },
										  { "qualityMode", *qualityMode },
										  { "presetDLSS", *presetDLSS },
									  });
	}

	UpscaleMethod CSInterface001::GetUpscaleMethod()
	{
		return FromInternalUpscaleMethod(globals::features::upscaling.GetUpscaleMethod());
	}

	void CSInterface001::SetUpscaleMethod(UpscaleMethod method)
	{
		if (const auto value = ValidateUpscaleMethod(method))
			StagePatch(kFeatureUpscaling, { { kDeferredUpscaleMethod, *value } });
	}

	void CSInterface001::SetVRUpscalingTransitionProfileForMethod(UpscaleMethod method, bool renderScaleModeEnabled, UpscalePreset preset, DLSSProfile profile)
	{
		const auto methodValue = ValidateUpscaleMethod(method);
		const auto qualityMode = UpscalePresetToQualityMode(preset);
		const auto presetDLSS = DLSSProfileToPresetDLSS(profile);
		if (!methodValue || !qualityMode || !presetDLSS)
			return;

		StagePatch(kFeatureUpscaling, {
										  { kDeferredUpscaleMethod, *methodValue },
										  { "renderAtUpscaleRes", renderScaleModeEnabled },
										  { "qualityMode", *qualityMode },
										  { "presetDLSS", *presetDLSS },
									  });
	}

	uint32_t CSInterface001::GetVRUpscalingApplyBlockReasons()
	{
		// No transition staging machinery in this build, so applies are never blocked.
		return 0;
	}

	bool CSInterface001::IsVRUpscalingProfileApplyAllowed()
	{
		return true;
	}

	namespace
	{
		bool SampleWindBatch(const WindVector* positions, uint32_t count,
			std::vector<Wind::PublishedWindSample>& windSamples)
		{
			thread_local std::vector<float3> worldPositions;
			try {
				worldPositions.resize(count);
				windSamples.resize(count);
			} catch (const std::bad_alloc&) {
				return false;
			}
			for (uint32_t index = 0; index < count; ++index) {
				if (!std::isfinite(positions[index].x) ||
					!std::isfinite(positions[index].y) ||
					!std::isfinite(positions[index].z))
					return false;
				worldPositions[index] = float3{ positions[index].x, positions[index].y, positions[index].z };
			}
			return globals::features::wind.SamplePublishedWind(worldPositions, windSamples);
		}

		WindVector CopyWindVector(const float3& value)
		{
			return { value.x, value.y, value.z };
		}

		WindSample CopyWindSample(const Wind::PublishedWindSample& source)
		{
			return {
				CopyWindVector(source.baseVelocity),
				CopyWindVector(source.gustVelocity),
				CopyWindVector(source.transientVelocity),
				CopyWindVector(source.finalVelocity),
				source.ambientGust,
				source.transientIntensity,
				source.frameId
			};
		}
	}

	bool CSInterface001::SampleWind(const WindVector* positions, WindSample* samples, uint32_t count)
	{
		if (count > CSWindMaximumBatchSize || ((!positions || !samples) && count != 0))
			return false;
		if (count == 0)
			return true;

		thread_local std::vector<Wind::PublishedWindSample> windSamples;
		if (!SampleWindBatch(positions, count, windSamples))
			return false;

		for (uint32_t index = 0; index < count; ++index)
			samples[index] = CopyWindSample(windSamples[index]);
		return true;
	}

	bool CSInterface001::SampleWindExcludingHavokImpulses(const WindVector* positions,
		WindSampleWithHavokExclusion* samples, uint32_t count)
	{
		if (count > CSWindMaximumBatchSize || ((!positions || !samples) && count != 0))
			return false;
		if (count == 0)
			return true;

		thread_local std::vector<Wind::PublishedWindSample> windSamples;
		if (!SampleWindBatch(positions, count, windSamples))
			return false;

		for (uint32_t index = 0; index < count; ++index) {
			samples[index] = {
				CopyWindSample(windSamples[index]),
				CopyWindVector(windSamples[index].windExcludingHavokImpulses)
			};
		}
		return true;
	}
}  // namespace CSPluginAPI
