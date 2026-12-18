#include "SceneSettingsUI.h"
#include "SceneSettingsContextRules.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../../I18n/I18n.h"
#include "../Browser/BrowserWidgets.h"
#include "../EditorWindow.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/Fonts.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/Icons/helpers/SceneActionIcons.h"
#include "Menu/Presets/PresetExportPanel.h"
#include "SceneCopyModal.h"
#include "SceneEntryTable.h"
#include "SceneFeatureReplica.h"
#include "SceneManager.h"
#include "State.h"
#include "Utils/Form.h"
#include "Utils/Game.h"
#include "Utils/SettingsCatalog.h"
#include "Utils/UI.h"
#include "Utils/UISurface.h"

#include <imgui_internal.h>
#include <imgui_stdlib.h>

#define I18N_KEY_PREFIX "cs_editor."

namespace
{
	using TimeOfDayPeriod = SceneSettingsManager::TimeOfDayPeriod;
	constexpr int kPeriodCount = SceneSettingsManager::kPeriodCount;
	constexpr float kManageModalWidthEm = 38.0f;
	constexpr float kCopyModalWidthEm = 48.0f;
	constexpr float kTargetManageWidthEm = 24.0f;
	std::string featurePageName;
	std::optional<SceneSettingsManager::SceneContextId> featurePageContext;
	bool featureToolbarOpen = false;
	bool featureSaveFailed = false;
	struct FeatureToolbar
	{
		SceneSettingsManager::SceneContextId context;
		bool open;
	};
	std::map<std::string, FeatureToolbar, std::less<>> featureToolbars;
	Util::ConfirmationPopup featureDeleteConfirmation;
	Util::DeferredModal manageSettingsModal;
	bool targetManagementRequested = false;
	ImVec2 targetManagementAnchor;
	std::pair<SceneSettingsManager::SceneContextId, std::string> managedTarget;
	Util::ConfirmationPopup deleteSceneChangesConfirmation;
	SceneSettingsManager::EntryLayerScope pendingDeleteScope;
	int manageSection = 0;
	SceneSettingsManager::EntrySource pendingDeleteSource = SceneSettingsManager::EntrySource::User;
	SceneSettingsManager::SettingSelection featurePageSelection;
	std::optional<std::vector<std::string>> featurePageKeys;
	std::uint64_t featurePageScopeRevision = 0;
	int standalonePage = 0;
	RE::FormID standaloneWeather = 0;
	std::optional<SceneSettingsManager::LocationTarget> standaloneLocation;

	const char* GetPeriodLabel(int period)
	{
		switch (static_cast<TimeOfDayPeriod>(period)) {
		case TimeOfDayPeriod::Dawn:
			return T(TKEY("tod_dawn"), "Dawn");
		case TimeOfDayPeriod::Sunrise:
			return T(TKEY("tod_sunrise"), "Sunrise");
		case TimeOfDayPeriod::Day:
			return T(TKEY("tod_day"), "Day");
		case TimeOfDayPeriod::Sunset:
			return T(TKEY("tod_sunset"), "Sunset");
		case TimeOfDayPeriod::Dusk:
			return T(TKEY("tod_dusk"), "Dusk");
		default:
			return T(TKEY("tod_night"), "Night");
		}
	}

	/// Scene-capable features, resolved once: loaded features and the catalog are fixed after boot.
	/// Transitionable-only is the weather and time-of-day set; the rest also covers interior and location.
	const std::vector<Feature*>& GetSceneFeatures(bool transitionableOnly)
	{
		auto build = [](const std::vector<std::string>& names) {
			std::vector<Feature*> features;
			features.reserve(names.size());
			for (const auto& name : names) {
				if (auto* feature = Feature::FindFeatureByShortName(name))
					features.push_back(feature);
			}
			return features;
		};
		static const std::vector<Feature*> transitionable = build(SceneSettingsManager::GetExteriorRelevantFeatureNames());
		static const std::vector<Feature*> all = build(SceneSettingsManager::GetLocationRelevantFeatureNames());
		return transitionableOnly ? transitionable : all;
	}

	const char* GetLocationTypeLabel(SceneSettingsManager::LocationTargetType type)
	{
		switch (type) {
		case SceneSettingsManager::LocationTargetType::Worldspace:
			return T(TKEY("location_type_worldspace"), "Worldspace");
		case SceneSettingsManager::LocationTargetType::LocationType:
			return T(TKEY("location_type_location_type"), "Location Type");
		case SceneSettingsManager::LocationTargetType::Region:
			return T(TKEY("location_type_region"), "Region");
		case SceneSettingsManager::LocationTargetType::Cell:
			return T(TKEY("location_type_cell"), "Cell");
		default:
			return T(TKEY("location_type_location"), "Location");
		}
	}

	bool IsSameLocationTarget(const SceneSettingsManager::LocationTarget& lhs, const SceneSettingsManager::LocationTarget& rhs)
	{
		return lhs.type == rhs.type && lhs.formKey == rhs.formKey;
	}

	/// The form key is the fallback identity for targets whose editor ID the game does not expose.
	const std::string& GetLocationIdentityText(const SceneSettingsManager::LocationTarget& target)
	{
		return target.editorId.empty() ? target.formKey : target.editorId;
	}

	bool StartFeatureContext(const std::string& name, const SceneSettingsManager::SceneContextId& context)
	{
		const bool retargetPreview = featurePageName == name && featureToolbarOpen && Util::EnvironmentControls::IsPreviewActive();
		auto* manager = SceneSettingsManager::GetSingleton();
		if (!manager->BeginContextEdit(name, context))
			return false;
		if (!retargetPreview)
			Util::EnvironmentControls::StopPreview();
		featureToolbars.insert_or_assign(name, FeatureToolbar{ context, true });
		featurePageName = name;
		featurePageContext = context;
		featureToolbarOpen = true;
		featureSaveFailed = false;
		if (retargetPreview && !SceneSettingsUI::SetFeaturePagePreviewPlaying(true))
			Util::EnvironmentControls::StopPreview();
		return true;
	}

	void RequestFeatureContext(const std::string& name, const SceneSettingsManager::SceneContextId& context)
	{
		if (featurePageName == name && featurePageContext == context && featureToolbarOpen &&
			SceneSettingsManager::GetSingleton()->IsContextEditing(name))
			return;
		StartFeatureContext(name, context);
	}

	std::optional<SceneSettingsManager::SceneContextId> InitialFeatureContext(
		SceneSettingsManager::SceneContextType type, const std::string& name)
	{
		auto context = SceneSettingsUI::ResolveCurrentLayer(type, name);
		if (!context && type == SceneSettingsManager::SceneContextType::Location &&
			SceneSettingsUI::LayerListsFeature(type, name)) {
			const auto& targets = SceneSettingsManager::GetSingleton()->GetCurrentLocationTargets();
			if (!targets.empty()) {
				const auto& target = targets.back();
				context = SceneSettingsManager::SceneContextId{ .type = type, .locationType = target.type, .locationFormKey = target.formKey };
			}
		}
		if (context && type != SceneSettingsManager::SceneContextType::Interior &&
			SceneSettingsManager::GetSingleton()->IsSceneTimeOfDayEnabled(*context))
			context->period = SceneSettingsManager::GetCurrentPeriod();
		return context;
	}

	enum class SceneSettingMarker
	{
		None,
		Settings,
		Overwrite
	};

	SceneSettingMarker GetFeatureSceneMarker(std::string_view feature, const SceneSettingsManager::SceneContextId& context,
		bool matchPeriod = true, bool wholeType = false)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		static std::string cachedFeature;
		static std::uint64_t cachedScopeRevision = 0;
		static std::uint64_t cachedRevision = std::numeric_limits<std::uint64_t>::max();
		static std::map<std::tuple<SceneSettingsManager::SceneContextId, bool, bool>, SceneSettingMarker> markers;
		if (cachedFeature != feature || cachedRevision != manager->GetEntryPresentationRevision() || cachedScopeRevision != featurePageScopeRevision) {
			cachedFeature = feature;
			cachedScopeRevision = featurePageScopeRevision;
			cachedRevision = manager->GetEntryPresentationRevision();
			markers.clear();
		}
		auto [it, inserted] = markers.try_emplace(std::tuple{ context, matchPeriod, wholeType });
		if (inserted) {
			static const SceneSettingsManager::SettingSelection allSettings;
			const auto& selection = !feature.empty() && featureToolbarOpen && feature == featurePageName ? featurePageSelection : allSettings;
			const auto summary = wholeType ? manager->GetFeatureSceneSummary(feature, context.type, selection) :
			                                 manager->GetFeatureSceneSummary(feature, context, matchPeriod, selection);
			it->second = summary.presetSettings ? SceneSettingMarker::Overwrite :
			             summary.total          ? SceneSettingMarker::Settings :
			                                      SceneSettingMarker::None;
		}
		return it->second;
	}

	void DrawFeatureFilter(std::string_view feature, bool& filter)
	{
		const bool scoped = featurePageSelection.has_value() && feature == featurePageName;
		ImGui::Checkbox(scoped ? T(TKEY("scene_feature_tab_specific"), "Feature Specific (Tab)") :
								 T("feature.scene_manager.edit.configured_only", "Feature Specific"),
			&filter);
		Util::AddTooltip(scoped ? T(TKEY("scene_feature_tab_specific_tooltip"), "Only show scenes with saved settings for this feature tab.") :
								  T("feature.scene_manager.edit.configured_only.tooltip", "Only show scenes with saved settings for this feature."));
	}

	ImVec4 GetScenePickerTextColor(SceneSettingMarker marker)
	{
		if (marker == SceneSettingMarker::Overwrite)
			return Util::Colors::GetWarning();
		if (marker == SceneSettingMarker::Settings)
			return Util::Colors::GetSuccess();
		return ImGui::GetStyleColorVec4(ImGuiCol_Text);
	}

	void ReportScenePickerHint(bool current, SceneSettingMarker marker)
	{
		if (!ImGui::IsItemHovered(Util::kTooltipWhenDisabled))
			return;
		std::string hint;
		if (current)
			hint = T(TKEY("scene_picker_current_hint"), "Bold: Current scene in game.");
		if (marker != SceneSettingMarker::None) {
			if (!hint.empty())
				hint += '\n';
			hint += marker == SceneSettingMarker::Overwrite ?
			            T(TKEY("scene_picker_preset_hint"), "Orange: Contains settings from an enabled preset.") :
			            T(TKEY("scene_picker_user_hint"), "Green: Contains your saved scene settings.");
		}
		if (!hint.empty())
			FeatureListRenderer::SetSettingHint(std::move(hint));
	}

	bool BeginScenePickerCombo(const char* id, const char* label, bool current, SceneSettingMarker marker)
	{
		Util::ComboPreviewAction preview{ .previewColor = ImGui::GetColorU32(GetScenePickerTextColor(marker)),
			.previewFont = current ? MenuFonts::GetSectionHeadingFont() : nullptr };
		const bool open = Util::BeginComboWithAction(id, label, preview);
		if (!open)
			ReportScenePickerHint(current, marker);
		return open;
	}

	bool DrawWeatherPicker(RE::FormID& selectedWeather, float popupRight, std::string_view feature = {}, float* scroll = nullptr);
	bool DrawLocationPicker(std::optional<SceneSettingsManager::LocationTarget>& selectedLocation, float popupRight, std::string_view feature = {}, float* scroll = nullptr);

	float ComboWidth(float textWidth)
	{
		return std::ceil(textWidth + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f);
	}

	float GetPeriodPickerWidth(SceneSettingsManager::SceneContextId context)
	{
		using Type = SceneSettingsManager::SceneContextType;
		if (context.type == Type::Interior)
			return 0.0f;
		MenuFonts::ImFontGuard font(MenuFonts::GetSectionHeadingFont());
		float width = 0.0f;
		const auto measure = [&](const char* label) {
			width = std::max(width, ImGui::CalcTextSize(label).x);
		};
		if (context.type != Type::TimeOfDay)
			measure(T("feature.scene_manager.weather.normal", "Normal"));
		for (int period = 0; period < kPeriodCount; ++period)
			measure(GetPeriodLabel(period));
		return ComboWidth(width);
	}

	void DrawFeatureTargetPicker(const std::string& name, SceneSettingsManager::SceneContextId context, float pickerWidth, float popupRight)
	{
		using Type = SceneSettingsManager::SceneContextType;
		const bool periodicTarget = context.type == Type::Weather || context.type == Type::Location;
		const float available = ImGui::GetContentRegionAvail().x;
		const float periodWidth = std::min(available, pickerWidth);
		const bool inlinePeriod = available >= periodWidth + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x;
		if (periodicTarget) {
			ImGui::SetNextItemWidth(inlinePeriod ? available - periodWidth - ImGui::GetStyle().ItemSpacing.x : available);
			if (context.type == Type::Weather) {
				auto weather = context.weatherId;
				if (DrawWeatherPicker(weather, popupRight, name)) {
					context.weatherId = weather;
					context.period = SceneSettingsManager::GetSingleton()->IsSceneTimeOfDayEnabled(context) ? SceneSettingsManager::GetCurrentPeriod() : TimeOfDayPeriod::Count;
					RequestFeatureContext(name, context);
				}
			} else {
				const auto& targets = SceneSettingsManager::GetSingleton()->GetLocationCatalog();
				const auto found = std::ranges::find_if(targets, [&](const auto& target) {
					return target.type == context.locationType && target.formKey == context.locationFormKey;
				});
				std::optional<SceneSettingsManager::LocationTarget> target;
				if (found != targets.end())
					target = *found;
				if (DrawLocationPicker(target, popupRight, name) && target) {
					context.locationType = target->type;
					context.locationFormKey = target->formKey;
					context.period = SceneSettingsManager::GetSingleton()->IsSceneTimeOfDayEnabled(context) ? SceneSettingsManager::GetCurrentPeriod() : TimeOfDayPeriod::Count;
					RequestFeatureContext(name, context);
				}
			}
			if (inlinePeriod)
				ImGui::SameLine();
		}
		ImGui::SetNextItemWidth(periodWidth);
		const char* preview = context.period == TimeOfDayPeriod::Count ?
		                          T("feature.scene_manager.weather.normal", "Normal") :
		                          GetPeriodLabel(static_cast<int>(context.period));
		const auto currentPeriod = SceneSettingsManager::GetCurrentPeriod();
		if (BeginScenePickerCombo("##ScenePeriod", preview, context.period == currentPeriod, GetFeatureSceneMarker(name, context))) {
			const auto drawPeriod = [&](TimeOfDayPeriod period, const char* label) {
				auto candidate = context;
				candidate.period = period;
				const auto marker = GetFeatureSceneMarker(name, candidate);
				ImGui::PushID(static_cast<int>(period));
				MenuFonts::ImFontGuard font(period == currentPeriod ? MenuFonts::GetSectionHeadingFont() : nullptr);
				ImGui::PushStyleColor(ImGuiCol_Text, GetScenePickerTextColor(marker));
				if (Util::RoundedSelectable(label, context.period == period))
					RequestFeatureContext(name, candidate);
				ReportScenePickerHint(period == currentPeriod, marker);
				if (context.period == period)
					ImGui::SetItemDefaultFocus();
				ImGui::PopStyleColor();
				ImGui::PopID();
			};
			if (periodicTarget)
				drawPeriod(TimeOfDayPeriod::Count, T("feature.scene_manager.weather.normal", "Normal"));
			for (int period = 0; period < kPeriodCount; ++period)
				drawPeriod(static_cast<TimeOfDayPeriod>(period), GetPeriodLabel(period));
			ImGui::EndCombo();
		}
	}

	std::optional<std::string> GetLocationTravelCommand(const SceneSettingsManager::SceneContextId& context)
	{
		const auto& targets = SceneSettingsManager::GetSingleton()->GetLocationCatalog();
		const auto target = std::ranges::find_if(targets, [&](const auto& candidate) {
			return candidate.type == context.locationType && candidate.formKey == context.locationFormKey;
		});
		return target == targets.end() ? std::nullopt :
		                                 Util::SceneTravel::GetCommand(RE::TESForm::LookupByID(target->formId), target->cocCode);
	}

	bool CanPreviewContext(const SceneSettingsManager::SceneContextId& context)
	{
		if (!globals::game::player || !globals::game::player->parentCell || !globals::state ||
			globals::state->IsMainOrLoadingMenuOpen(globals::game::ui) || context.type == SceneSettingsManager::SceneContextType::Interior)
			return false;
		if (context.period != TimeOfDayPeriod::Count &&
			(!globals::game::calendar || !globals::game::calendar->gameHour || !globals::game::calendar->timeScale))
			return false;
		if (context.type == SceneSettingsManager::SceneContextType::Weather)
			return globals::game::sky && RE::TESForm::LookupByID<RE::TESWeather>(context.weatherId);
		return context.type != SceneSettingsManager::SceneContextType::Location || GetLocationTravelCommand(context).has_value();
	}

	std::optional<SceneSettingsManager::SceneContextId> GetStandaloneContext()
	{
		using Type = SceneSettingsManager::SceneContextType;
		switch (standalonePage) {
		case 0:
			return SceneSettingsManager::SceneContextId{ .type = Type::Interior };
		case 1:
			return SceneSettingsManager::SceneContextId{ .type = Type::TimeOfDay, .period = SceneSettingsManager::GetCurrentPeriod() };
		case 2:
			if (standaloneLocation)
				return SceneSettingsManager::SceneContextId{ .type = Type::Location,
					.locationType = standaloneLocation->type,
					.locationFormKey = standaloneLocation->formKey };
			break;
		case 3:
			if (standaloneWeather)
				return SceneSettingsManager::SceneContextId{ .type = Type::Weather, .weatherId = standaloneWeather };
			break;
		}
		return std::nullopt;
	}

	void DrawLayerManagement(const std::optional<SceneSettingsManager::SceneContextId>& target = std::nullopt)
	{
		using Manager = SceneSettingsManager;
		using Type = Manager::SceneContextType;
		using Source = Manager::EntrySource;
		auto* manager = Manager::GetSingleton();
		const bool pendingEdit = manager->HasAnyPendingContextEdit();
		if (pendingEdit)
			Util::Text::WrappedWarning("%s", SceneSettingsUI::PendingContextEditMessage());
		const auto& style = ImGui::GetStyle();
		const auto drawActions = [&](Source source, const Manager::EntryLayerScope& scope, const char* heading = nullptr) {
			ImGui::PushID(static_cast<int>(source));
			const auto summary = manager->GetEntryLayerSummary(source, scope);
			const auto count = heading ? std::string{} : std::to_string(summary.total);
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(heading ? heading : count.c_str());
			const float actionsWidth = std::ceil(SceneEntryTable::GetLayerActionsWidth(source));
			BrowserUI::SameLineIfFits(actionsWidth);
			ImGui::SetCursorPosX(std::floor(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - actionsWidth)));
			const bool canDelete = summary.total != 0;
			SceneEntryTable::DrawLayerActions(scope, source, summary.AllPaused(), summary.total != 0, !pendingEdit, canDelete, [&] { globals::menu->GetUndoHistory().Change(SceneSettingsUI::MakeUndoTarget(), [&] {
																																		 manager->SetEntryLayerPaused(source, !summary.AllPaused(), scope);
																																	 }); }, [&] {
					pendingDeleteScope = scope;
					pendingDeleteSource = source;
					deleteSceneChangesConfirmation.title = T(TKEY("scene_page_delete_changes_title"), "Delete changes");
					deleteSceneChangesConfirmation.message = source == Source::User ?
					                                             T(TKEY("scene_manage_delete_user"), "Delete your settings in this scene group? Installed settings remain. Undo restores your changes.") :
					                                             T(TKEY("scene_manage_delete_presets"), "Delete the loaded preset scene files in this group? This removes files from disk.");
					deleteSceneChangesConfirmation.confirmLabel = T("feature.scene_manager.action.delete", "Delete");
					deleteSceneChangesConfirmation.cancelLabel = T(TKEY("cancel"), "Cancel");
					deleteSceneChangesConfirmation.Request(); });
			ImGui::PopID();
		};
		const auto drawGroup = [&](const char* label, const Manager::EntryLayerScope& scope) {
			ImGui::PushID(label);
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(label);
			ImGui::TableNextColumn();
			drawActions(Source::User, scope);
			ImGui::TableNextColumn();
			drawActions(Source::Overwrite, scope);
			ImGui::PopID();
		};
		ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(std::max(style.CellPadding.x, style.ItemSpacing.x), style.CellPadding.y));
		if (ImGui::BeginTable("##SceneLayerActions", target ? 2 : 3, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings)) {
			const char* labels[] = { T("feature.scene_manager.section.user_settings", "User Settings"),
				T("feature.scene_manager.section.overwrite_files", "Preset Settings") };
			const std::array types{ Type::Interior, Type::TimeOfDay, Type::Location, Type::Weather };
			const char* groupLabels[] = { T("feature.scene_manager.tab.interior", "Interior"), T("feature.scene_manager.tab.time_of_day", "Time of Day"),
				T("feature.scene_manager.tab.locations", "Locations"), T("feature.scene_manager.tab.weather", "Weather") };
			const auto* scopeLabel = T(TKEY("scene_manage_scope"), "Scope");
			if (!target) {
				float width = ImGui::CalcTextSize(scopeLabel).x;
				for (const auto* label : groupLabels)
					width = std::max(width, ImGui::CalcTextSize(label).x);
				ImGui::TableSetupColumn(scopeLabel, ImGuiTableColumnFlags_WidthFixed, width);
			}
			for (const auto* label : labels)
				ImGui::TableSetupColumn(label);
			if (target) {
				ImGui::TableHeadersRow();
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				const Manager::EntryLayerScope scope{ .type = target->type, .target = target };
				drawActions(Source::User, scope);
				ImGui::TableNextColumn();
				drawActions(Source::Overwrite, scope);
			} else {
				ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
				ImGui::TableNextColumn();
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(scopeLabel);
				for (int column = 0; column < IM_ARRAYSIZE(labels); ++column) {
					ImGui::TableNextColumn();
					drawActions(column == 0 ? Source::User : Source::Overwrite, {}, labels[column]);
				}
				for (size_t index = 0; index < types.size(); ++index)
					drawGroup(groupLabels[index], { .type = types[index] });
			}
			ImGui::EndTable();
		}
		ImGui::PopStyleVar();
		Util::Text::WrappedDisabled("%s", T(TKEY("scene_manage_pause_session"), "Use Save to keep preset pauses across restarts."));
	}

	void DrawLayerDeleteConfirmation()
	{
		if (deleteSceneChangesConfirmation.Draw()) {
			auto* manager = SceneSettingsManager::GetSingleton();
			globals::menu->GetUndoHistory().Change(SceneSettingsUI::MakeUndoTarget(), [manager] {
				const auto result = manager->DeleteEntryLayer(pendingDeleteSource, pendingDeleteScope);
				if (result.failed != 0)
					EditorWindow::GetSingleton()->ShowNotification(T(TKEY("scene_manage_delete_failed"), "Some scene files could not be deleted."), Util::Colors::GetError());
			});
		}
	}

	void DrawManageSettings()
	{
		const auto title = std::format("{}###SceneManagerSettings", T("feature.scene_manager.action.manage_settings", "Manage Scene Settings"));
		manageSettingsModal.Draw(title.c_str(), ThemeManager::Constants::Em(manageSection == 0 ? kManageModalWidthEm : kCopyModalWidthEm), [] {
			if (EditorWindow::ClosePopupOnEscape())
				return;
			const char* sections[] = { T(TKEY("scene_manage_layers"), "Manage scenes"),
				T("feature.scene_manager.copy.title", "Copy Scene Settings") };
			Util::SegmentedControl("##SceneManagementSections", sections, IM_ARRAYSIZE(sections), manageSection);
			switch (manageSection) {
			case 0:
				ImGui::Spacing();
				DrawLayerManagement();
				break;
			case 1:
				SceneCopyModal::DrawEmbedded();
				break;
			}
			DrawLayerDeleteConfirmation();
			SceneEntryTable::FinishPagePresetFrame();
		});
	}
}

UndoHistory::Target SceneSettingsUI::MakeUndoTarget()
{
	using Snapshot = SceneSettingsManager::UserSettingsSnapshot;
	UndoHistory::Target target{ .key = "scene", .label = T(TKEY("scene_undo_label"), "Scene Manager") };
	target.capture = []() -> UndoHistory::SnapshotPtr {
		auto* manager = SceneSettingsManager::GetSingleton();
		return manager ? UndoHistory::Capture(manager->CaptureUserSettings()) : nullptr;
	};
	target.restore = [](const UndoHistory::Snapshot& snapshot) {
		if (auto* manager = SceneSettingsManager::GetSingleton())
			manager->RestoreUserSettings(UndoHistory::Get<Snapshot>(snapshot));
	};
	return target;
}

static UndoHistory::Target MakeToolbarUndoTarget(const std::string& feature, const SceneSettingsManager::SceneContextId& context)
{
	using Snapshot = SceneSettingsManager::ContextEditSnapshot;
	return {
		.key = std::format("scene.toolbar/{}/{}/{}/{}/{}/{}", feature, static_cast<int>(context.type), static_cast<int>(context.period),
			context.weatherId, static_cast<int>(context.locationType), context.locationFormKey),
		.label = T(TKEY("scene_undo_label"), "Scene Manager"),
		.capture = [feature, context] { return UndoHistory::Capture(SceneSettingsManager::GetSingleton()->CaptureContextEdit(feature, context)); },
		.restore = [feature, context](const UndoHistory::Snapshot& snapshot) { SceneSettingsManager::GetSingleton()->RestoreContextEdit(feature, context, UndoHistory::Get<Snapshot>(snapshot)); },
	};
}

void SceneSettingsUI::OpenSceneContext(const SceneSettingsManager::SceneContextId& context,
	const std::string& featureShortName)
{
	if (!featureShortName.empty()) {
		RequestFeatureContext(featureShortName, context);
		globals::menu->OpenFeaturePage(featureShortName);
		return;
	}
	standalonePage = context.type == SceneSettingsManager::SceneContextType::Location  ? 2 :
	                 context.type == SceneSettingsManager::SceneContextType::Weather   ? 3 :
	                 context.type == SceneSettingsManager::SceneContextType::TimeOfDay ? 1 :
	                                                                                     0;
	standaloneWeather = context.weatherId;
	if (context.type == SceneSettingsManager::SceneContextType::Location) {
		const auto& catalog = SceneSettingsManager::GetSingleton()->GetLocationCatalog();
		const auto target = std::ranges::find_if(catalog, [&](const auto& candidate) {
			return candidate.type == context.locationType && candidate.formKey == context.locationFormKey;
		});
		if (target != catalog.end())
			standaloneLocation = *target;
	}
	globals::menu->OpenSceneManager();
}

bool SceneSettingsUI::LayerListsFeature(SceneSettingsManager::SceneContextType layer, const std::string& featureShortName)
{
	const SceneSettingsManager::SceneContextId context{ .type = layer };
	if (!SceneSettingsManager::IsFeatureAllowedForType(SceneSettingsContextRules::GetSceneContextRules(context).sceneType, featureShortName))
		return false;
	const bool transitionableOnly = layer == SceneSettingsManager::SceneContextType::Weather;
	return std::ranges::any_of(GetSceneFeatures(transitionableOnly),
		[&](Feature* feature) { return feature->GetShortName() == featureShortName; });
}

std::optional<SceneSettingsManager::SceneContextId> SceneSettingsUI::ResolveCurrentLayer(
	SceneSettingsManager::SceneContextType layer, const std::string& featureShortName)
{
	return LayerListsFeature(layer, featureShortName) ? ResolveCurrentContext(layer) : std::nullopt;
}

std::optional<SceneSettingsManager::SceneContextId> SceneSettingsUI::ResolveCurrentContext(SceneSettingsManager::SceneContextType layer)
{
	using enum SceneSettingsManager::SceneContextType;
	auto* manager = SceneSettingsManager::GetSingleton();
	if (!manager)
		return std::nullopt;

	switch (layer) {
	case TimeOfDay:
		return SceneSettingsManager::SceneContextId{ .type = TimeOfDay, .period = SceneSettingsManager::GetCurrentPeriod() };
	case Interior:
		return SceneSettingsManager::SceneContextId{ .type = Interior };
	case Weather:
		{
			auto* sky = globals::game::sky;
			if (!sky || !sky->currentWeather)
				return std::nullopt;
			return SceneSettingsManager::SceneContextId{ .type = Weather, .weatherId = sky->currentWeather->GetFormID() };
		}
	default:
		{
			// Outermost first, so the last listed link is the narrowest: the one whose settings win here.
			const auto& chain = manager->GetCurrentLocationTargets();
			const auto narrowest = std::ranges::find_if(chain | std::views::reverse, [&](const auto& target) {
				return manager->IsLocationTargetListed(target.type, target.formKey);
			});
			if (narrowest == (chain | std::views::reverse).end())
				return std::nullopt;
			SceneSettingsManager::SceneContextId context{
				.type = Location,
				.locationType = narrowest->type,
				.locationFormKey = narrowest->formKey,
			};
			if (manager->IsSceneTimeOfDayEnabled(context))
				context.period = SceneSettingsManager::GetCurrentPeriod();
			return context;
		}
	}
}

void SceneSettingsUI::OpenLocationsPage()
{
	standalonePage = 2;
	globals::menu->OpenSceneManager();
}

void SceneSettingsUI::OpenSceneManagerPage()
{
	standalonePage = Util::IsInterior() ? 0 : 1;
	globals::menu->OpenSceneManager();
}

bool SceneSettingsUI::OpenCurrentLocationForSetting(const std::string& featureShortName,
	const std::vector<std::string>& settingPath, const std::string& settingKey)
{
	auto* editorWindow = EditorWindow::GetSingleton();
	auto* manager = SceneSettingsManager::GetSingleton();
	if (!editorWindow || !manager)
		return false;

	const auto warn = [editorWindow](const char* message) {
		editorWindow->ShowNotification(message, Util::Colors::GetWarning(), EditorWindow::kLongNotificationDuration);
	};

	const auto& targets = manager->GetCurrentLocationTargets();
	if (targets.empty()) {
		warn(T(TKEY("scene_override_location_unknown"),
			"Can't tell where you are yet. Step into the world, then try again."));
		return false;
	}

	// Flat Location is the layer that accepts non-blendable settings Weather/TOD grey out.
	if (!SceneSettingsManager::IsSettingAllowedForType(SceneSettingsManager::SceneType::Location,
			featureShortName, settingPath, settingKey, false)) {
		warn(T(TKEY("scene_override_location_unsupported"),
			"This place can't hold that setting: Location scenes don't support it either."));
		return false;
	}

	// Chain is outermost-first; the last link is the place you're actually standing in.
	const auto& target = targets.back();
	const SceneSettingsManager::SceneContextId locationContext{
		.type = SceneSettingsManager::SceneContextType::Location,
		.period = TimeOfDayPeriod::Count,
		.locationType = target.type,
		.locationFormKey = target.formKey,
	};
	OpenSceneContext(locationContext, featureShortName);
	return true;
}

namespace
{
	constexpr int kSceneTargetComboVisibleItems = 12;
	float weatherPickerScroll = 0.0f;
	float locationPickerScroll = 0.0f;

	struct ScenePickerPresentation
	{
		std::string label;
		bool configured = false;
		SceneSettingMarker marker = SceneSettingMarker::None;
	};

	const ScenePickerPresentation& GetScenePickerPresentation(const SceneSettingsManager::SceneContextId& context,
		std::string label)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		static std::uint64_t cachedRevision = std::numeric_limits<std::uint64_t>::max();
		static std::string cachedLocale;
		static std::map<SceneSettingsManager::SceneContextId, ScenePickerPresentation> labels;
		const auto locale = I18n::GetSingleton()->GetCurrentLocale();
		if (cachedRevision != manager->GetEntryPresentationRevision() || cachedLocale != locale) {
			cachedRevision = manager->GetEntryPresentationRevision();
			cachedLocale = locale;
			labels.clear();
		}
		auto [it, inserted] = labels.try_emplace(context);
		if (inserted) {
			if (manager->IsSceneTimeOfDayEnabled(context))
				label = std::format("{} ({})", label, T("feature.scene_manager.mode.time_of_day_short", "TOD"));
			const auto marker = GetFeatureSceneMarker({}, context, false);
			it->second = { std::move(label), marker != SceneSettingMarker::None, marker };
		}
		return it->second;
	}

	const char* GetSceneTargetManageLabel(SceneSettingsManager::SceneContextType type)
	{
		return type == SceneSettingsManager::SceneContextType::Weather ?
		           T("feature.scene_manager.action.manage_weather", "Manage Weather") :
		           T("feature.scene_manager.action.manage_location", "Manage Location");
	}

	bool BeginSceneTargetCombo(const char* id, const char* preview, bool current, SceneSettingMarker marker, SceneSettingsManager::SceneContextType type,
		bool showStatus, float* scroll, Util::ComboPreviewAction& action, float popupRight)
	{
		const auto& style = ImGui::GetStyle();
		const auto bounds = ImGui::GetPopupAllowedExtentRect(ImGui::GetCurrentWindowRead());
		const float left = std::max(ImGui::GetCursorScreenPos().x, bounds.Min.x);
		const float right = std::min(popupRight, bounds.Max.x);
		float minimumWidth = Util::GetSearchableComboMinimumWidth();
		if (!showStatus) {
			const float manageWidth = Util::MeasureLabeledButton({}, GetSceneTargetManageLabel(type));
			const float rowWidth = ImGui::GetFrameHeight() + style.ItemSpacing.x + manageWidth + style.ItemInnerSpacing.x;
			minimumWidth = std::max(minimumWidth, rowWidth + style.FramePadding.x * 2.0f);
		}
		minimumWidth = std::ceil(minimumWidth + style.ScrollbarSize);
		float width = std::min(std::max({ ImGui::CalcItemWidth(), right - left, minimumWidth }), bounds.GetWidth());
		const float height = ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing() * kSceneTargetComboVisibleItems + style.WindowPadding.y * 2.0f;
		// BeginComboPopup raises the minimum to the opener width before applying the size callback.
		ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, height), [](ImGuiSizeCallbackData* data) { data->DesiredSize.x = *static_cast<const float*>(data->UserData); }, &width);
		if (showStatus || marker != SceneSettingMarker::None)
			action.previewColor = ImGui::GetColorU32(GetScenePickerTextColor(marker));
		if (showStatus)
			action.previewFont = current ? MenuFonts::GetSectionHeadingFont() : nullptr;
		const bool open = Util::BeginSearchableCombo(id, preview, ImGuiComboFlags_None, nullptr, kSceneTargetComboVisibleItems, scroll, &action);
		if (showStatus && !open)
			ReportScenePickerHint(current, marker);
		return open;
	}

	void RequestTargetManagement(const SceneSettingsManager::SceneContextId& target, const std::string& label, ImVec2 anchor)
	{
		SceneEntryTable::EndPresetEditing();
		managedTarget = { target, label };
		targetManagementAnchor = anchor;
		targetManagementRequested = true;
	}

	void DrawTargetManagement()
	{
		const auto title = std::format("{}###ManageSceneTarget", managedTarget.second);
		if (std::exchange(targetManagementRequested, false))
			ImGui::OpenPopup(title.c_str());
		if (!ImGui::IsPopupOpen(title.c_str()))
			return;
		const float titleWidth = ImGui::CalcTextSize(managedTarget.second.c_str()).x + 2.0f * ImGui::GetFrameHeightWithSpacing();
		const auto& style = ImGui::GetStyle();
		const auto* viewport = ImGui::GetMainViewport();
		const float width = std::min(std::max(ThemeManager::Constants::Em(kTargetManageWidthEm), titleWidth),
			viewport->WorkSize.x - style.WindowPadding.x * 2.0f);
		const float x = std::clamp(targetManagementAnchor.x, viewport->WorkPos.x, viewport->WorkPos.x + viewport->WorkSize.x - width);
		ImGui::SetNextWindowPos(ImVec2(x, targetManagementAnchor.y), ImGuiCond_Appearing);
		ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Appearing);
		ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, viewport->WorkSize.y - style.WindowPadding.y * 2.0f));
		if (auto popup = Util::Popup(title.c_str(), title.c_str())) {
			if (EditorWindow::ClosePopupOnEscape())
				return;
			DrawLayerManagement(managedTarget.first);
			DrawLayerDeleteConfirmation();
			SceneEntryTable::FinishPagePresetFrame();
		}
	}

	bool DrawSceneTargetSelectable(const char* id, const ScenePickerPresentation& presentation, bool selected, bool current,
		const SceneSettingsManager::SceneContextId& context, std::string_view feature, bool featureOnly)
	{
		ImGui::PushID(id);
		const SKSE::stl::scope_exit restoreId([]() noexcept { ImGui::PopID(); });
		const bool canManage = feature.empty() && presentation.configured;
		const auto start = ImGui::GetCursorScreenPos();
		const float right = start.x + ImGui::GetContentRegionAvail().x;
		const char* manageLabel = GetSceneTargetManageLabel(context.type);
		const float buttonWidth = Util::MeasureLabeledButton({}, manageLabel);
		const float buttonX = std::max(start.x, right - buttonWidth - ImGui::GetStyle().ItemInnerSpacing.x);
		const bool manageHovered = canManage && ImGui::IsWindowHovered() &&
		                           ImGui::IsMouseHoveringRect(ImVec2(buttonX, start.y), ImVec2(right, start.y + ImGui::GetTextLineHeight()));
		const bool pressed = Util::RoundedSelectable("##SceneTarget", selected || manageHovered,
			ImGuiSelectableFlags_NoAutoClosePopups | (canManage ? ImGuiSelectableFlags_AllowOverlap : ImGuiSelectableFlags_None));
		if (selected)
			ImGui::SetItemDefaultFocus();
		const auto marker = featureOnly ? GetFeatureSceneMarker(feature, context, false) : presentation.marker;
		const auto color = ImGui::GetColorU32(GetScenePickerTextColor(marker));
		if (!feature.empty())
			ReportScenePickerHint(current, marker);
		const auto& label = presentation.label;
		const float textX = ImGui::GetItemRectMin().x + Util::Surface::ListHighlightTextInset() + ImGui::GetStyle().ItemInnerSpacing.x;
		const ImVec4 clip(textX, start.y, canManage ? buttonX - ImGui::GetStyle().ItemSpacing.x : right,
			start.y + ImGui::GetTextLineHeight());
		{
			MenuFonts::ImFontGuard font(current && !feature.empty() ? MenuFonts::GetSectionHeadingFont() : nullptr);
			ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(textX, start.y),
				color, label.c_str(), nullptr, 0.0f, &clip);
			if (ImGui::CalcTextSize(label.c_str()).x > clip.z - clip.x)
				Util::AddTooltip(label.c_str());
		}
		if (canManage) {
			ImGui::SameLine();
			ImGui::SetCursorScreenPos(ImVec2(buttonX, start.y));
			if (ImGui::SmallButton(manageLabel)) {
				RequestTargetManagement(context, presentation.label, ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y));
				return false;
			}
		}
		if (pressed && !manageHovered)
			ImGui::CloseCurrentPopup();
		return pressed && !manageHovered;
	}

	std::string GetWeatherTargetLabel(const RE::TESWeather* weather)
	{
		if (!weather)
			return {};
		auto label = Util::GetFormDisplayName(weather->GetFormID());
		return label.empty() ? Util::FormIdToSpid(weather->GetFormID()) : label;
	}

	const std::vector<RE::TESWeather*>& GetSceneWeatherTargets()
	{
		static RE::TESDataHandler* cachedDataHandler = nullptr;
		static size_t cachedWeatherCount = std::numeric_limits<size_t>::max();
		static std::string cachedLocale;
		static std::vector<RE::TESWeather*> targets;
		static std::set<RE::FormID> targetIds;
		auto* dataHandler = RE::TESDataHandler::GetSingleton();
		const auto weatherCount = dataHandler ? dataHandler->GetFormArray<RE::TESWeather>().size() : 0;
		const auto locale = I18n::GetSingleton()->GetCurrentLocale();
		bool targetsChanged = dataHandler != cachedDataHandler || weatherCount != cachedWeatherCount || cachedLocale != locale;
		if (targetsChanged) {
			cachedDataHandler = dataHandler;
			cachedWeatherCount = weatherCount;
			cachedLocale = locale;
			targets.clear();
			targetIds.clear();
			if (dataHandler)
				for (auto* weather : dataHandler->GetFormArray<RE::TESWeather>())
					if (weather && weather->GetFormID() != 0 && targetIds.insert(weather->GetFormID()).second)
						targets.push_back(weather);
		}
		if (auto* sky = globals::game::sky)
			for (auto* weather : { sky->currentWeather, sky->lastWeather })
				if (weather && weather->GetFormID() != 0 && targetIds.insert(weather->GetFormID()).second) {
					targets.push_back(weather);
					targetsChanged = true;
				}
		if (targetsChanged)
			std::ranges::sort(targets, [](const auto* lhs, const auto* rhs) {
				return std::tuple{ GetWeatherTargetLabel(lhs), lhs->GetFormID() } <
				       std::tuple{ GetWeatherTargetLabel(rhs), rhs->GetFormID() };
			});
		return targets;
	}

	bool DrawWeatherPicker(RE::FormID& selectedWeather, float popupRight, std::string_view feature, float* scroll)
	{
		using Context = SceneSettingsManager::SceneContextId;
		using Type = SceneSettingsManager::SceneContextType;
		bool changed = false;
		static std::map<std::string, bool> filters;
		auto& filter = filters[std::string(feature)];
		const auto& targets = GetSceneWeatherTargets();
		auto findWeather = [&](RE::FormID id) {
			return std::ranges::find_if(targets, [id](const auto* weather) { return weather->GetFormID() == id; });
		};
		if (findWeather(selectedWeather) == targets.end()) {
			selectedWeather = 0;
			if (auto* sky = globals::game::sky; sky && sky->currentWeather &&
												findWeather(sky->currentWeather->GetFormID()) != targets.end())
				selectedWeather = sky->currentWeather->GetFormID();
		}
		const auto selected = findWeather(selectedWeather);
		const Context previewContext{ .type = Type::Weather, .weatherId = selectedWeather };
		const auto* previewPresentation = selected != targets.end() ? &GetScenePickerPresentation(previewContext, GetWeatherTargetLabel(*selected)) : nullptr;
		const auto preview = previewPresentation ? previewPresentation->label : std::string(T("feature.scene_manager.weather.select_target", "Select a weather..."));
		const bool canManage = feature.empty() && previewPresentation && previewPresentation->configured;
		Util::ComboPreviewAction action{ .label = canManage ? GetSceneTargetManageLabel(Type::Weather) : nullptr };
		const SKSE::stl::scope_exit drawPreviewManagement([&] {
			if (action.pressed)
				RequestTargetManagement(previewContext, preview, action.anchor);
		});

		const auto isCurrent = [](const RE::TESWeather* weather) {
			const auto* sky = globals::game::sky;
			return sky && (sky->currentWeather == weather || sky->lastWeather == weather);
		};
		const auto marker = !previewPresentation ? SceneSettingMarker::None :
		                    filter               ? GetFeatureSceneMarker(feature, previewContext, false) :
		                                           previewPresentation->marker;
		if (!BeginSceneTargetCombo("##SceneWeather", preview.c_str(), selected != targets.end() && isCurrent(*selected),
				marker, Type::Weather, !feature.empty(), scroll ? scroll : &weatherPickerScroll, action, popupRight))
			return false;
		std::vector<RE::TESWeather*> current;
		std::vector<RE::TESWeather*> configured;
		std::vector<RE::TESWeather*> available;
		for (auto* weather : targets) {
			if (isCurrent(weather))
				current.push_back(weather);
			else if (GetScenePickerPresentation({ .type = Type::Weather, .weatherId = weather->GetFormID() }, GetWeatherTargetLabel(weather)).configured)
				configured.push_back(weather);
			else
				available.push_back(weather);
		}
		const auto drawGroup = [&](const char* label, const std::vector<RE::TESWeather*>& candidates) {
			std::vector<RE::TESWeather*> visible;
			int selectedIndex = -1;
			for (auto* weather : candidates) {
				const auto& presentation = GetScenePickerPresentation({ .type = Type::Weather, .weatherId = weather->GetFormID() },
					GetWeatherTargetLabel(weather));
				if (!Util::SearchableComboMatches(presentation.label) || (!feature.empty() && filter &&
																			 GetFeatureSceneMarker(feature, { .type = Type::Weather, .weatherId = weather->GetFormID() }, false) == SceneSettingMarker::None))
					continue;
				if (weather->GetFormID() == selectedWeather)
					selectedIndex = static_cast<int>(visible.size());
				visible.push_back(weather);
			}
			if (visible.empty())
				return;
			ImGui::SeparatorText(label);
			ImGuiListClipper clipper;
			clipper.Begin(static_cast<int>(visible.size()));
			if (selectedIndex >= 0)
				clipper.IncludeItemByIndex(selectedIndex);
			while (clipper.Step())
				for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
					auto* weather = visible[index];
					const Context context{ .type = Type::Weather, .weatherId = weather->GetFormID() };
					const auto& presentation = GetScenePickerPresentation(context, GetWeatherTargetLabel(weather));
					const auto id = std::format("CopyWeather{:08X}", weather->GetFormID());
					if (DrawSceneTargetSelectable(id.c_str(), presentation, weather->GetFormID() == selectedWeather, isCurrent(weather), context, feature, filter)) {
						selectedWeather = weather->GetFormID();
						changed = true;
					}
				}
		};
		if (!feature.empty())
			DrawFeatureFilter(feature, filter);
		drawGroup(T("feature.scene_manager.weather.group.current", "Current"), current);
		drawGroup(T("feature.scene_manager.weather.group.configured", "Configured"), configured);
		drawGroup(T("feature.scene_manager.weather.group.available", "Available"), available);
		if (feature.empty())
			DrawTargetManagement();
		Util::EndSearchableCombo();
		return changed;
	}

	std::string GetLocationTargetLabel(const SceneSettingsManager::LocationTarget& target)
	{
		const auto* typeName = GetLocationTypeLabel(target.type);
		return std::vformat(T("feature.scene_manager.location.target_label", "{0} ({1})"),
			std::make_format_args(target.name.empty() ? target.formKey : target.name, typeName));
	}

	bool DrawLocationPicker(std::optional<SceneSettingsManager::LocationTarget>& selectedLocation, float popupRight, std::string_view feature, float* scroll)
	{
		using Target = SceneSettingsManager::LocationTarget;
		using Type = SceneSettingsManager::LocationTargetType;
		using ContextType = SceneSettingsManager::SceneContextType;
		bool changed = false;
		static std::map<std::string, bool> filters;
		auto& filter = filters[std::string(feature)];
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto& targets = manager->GetLocationCatalog();
		const auto& current = manager->GetCurrentLocationTargets();
		const auto isCurrent = [&](const Target& target) {
			return std::ranges::any_of(current, [&](const auto& candidate) { return IsSameLocationTarget(candidate, target); });
		};
		const auto getPresentation = [&](const Target& target) -> const ScenePickerPresentation& {
			return GetScenePickerPresentation({ .type = ContextType::Location, .locationType = target.type, .locationFormKey = target.formKey }, GetLocationTargetLabel(target));
		};
		if (!selectedLocation) {
			for (auto candidate = current.rbegin(); candidate != current.rend(); ++candidate) {
				const auto found = std::ranges::find_if(targets, [&](const auto& target) { return IsSameLocationTarget(target, *candidate); });
				if (found != targets.end()) {
					selectedLocation = *found;
					break;
				}
			}
			if (!selectedLocation) {
				const auto configured = std::ranges::find_if(targets, [&](const auto& target) { return getPresentation(target).configured; });
				if (configured != targets.end())
					selectedLocation = *configured;
			}
		}
		const auto* previewPresentation = selectedLocation ? &getPresentation(*selectedLocation) : nullptr;
		const auto preview = previewPresentation ? previewPresentation->label :
		                                           std::string(T("feature.scene_manager.location.select_target", "Select a worldspace, region, location type, location, or cell..."));
		const SceneSettingsManager::SceneContextId previewContext{ .type = ContextType::Location,
			.locationType = selectedLocation ? selectedLocation->type : Type::Worldspace,
			.locationFormKey = selectedLocation ? selectedLocation->formKey : std::string{} };
		const bool canManage = feature.empty() && previewPresentation && previewPresentation->configured;
		Util::ComboPreviewAction action{ .label = canManage ? GetSceneTargetManageLabel(ContextType::Location) : nullptr };
		const SKSE::stl::scope_exit drawPreviewManagement([&] {
			if (action.pressed)
				RequestTargetManagement(previewContext, preview, action.anchor);
		});

		const auto marker = !previewPresentation ? SceneSettingMarker::None :
		                    filter               ? GetFeatureSceneMarker(feature, previewContext, false) :
		                                           previewPresentation->marker;
		if (!BeginSceneTargetCombo("##SceneLocation", preview.c_str(), selectedLocation && isCurrent(*selectedLocation),
				marker, ContextType::Location, !feature.empty(), scroll ? scroll : &locationPickerScroll, action, popupRight))
			return false;
		std::vector<const Target*> currentTargets;
		std::vector<const Target*> configured;
		std::vector<const Target*> locationTypes;
		std::vector<const Target*> available;
		for (const auto& target : targets) {
			if (target.type == Type::LocationType)
				locationTypes.push_back(&target);
			else if (isCurrent(target))
				currentTargets.push_back(&target);
			else if (getPresentation(target).configured)
				configured.push_back(&target);
			else
				available.push_back(&target);
		}
		std::ranges::sort(currentTargets, [&](const auto* lhs, const auto* rhs) {
			const auto left = std::ranges::find_if(current, [&](const auto& target) { return IsSameLocationTarget(target, *lhs); });
			const auto right = std::ranges::find_if(current, [&](const auto& target) { return IsSameLocationTarget(target, *rhs); });
			return left > right;
		});
		const auto drawGroup = [&](const char* label, const std::vector<const Target*>& candidates, bool types = false) {
			std::vector<const Target*> visible;
			int selectedIndex = -1;
			for (const auto* target : candidates) {
				if (!Util::SearchableComboMatches(getPresentation(*target).label) || (!feature.empty() && filter &&
																						 GetFeatureSceneMarker(feature, { .type = ContextType::Location, .locationType = target->type, .locationFormKey = target->formKey }, false) == SceneSettingMarker::None))
					continue;
				if (selectedLocation && IsSameLocationTarget(*selectedLocation, *target))
					selectedIndex = static_cast<int>(visible.size());
				visible.push_back(target);
			}
			if (visible.empty())
				return;
			if (types && Util::GetSearchableComboFilter().empty()) {
				ImGui::SeparatorText("");
				if (!ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_NoTreePushOnOpen))
					return;
			} else {
				ImGui::SeparatorText(label);
			}
			ImGuiListClipper clipper;
			clipper.Begin(static_cast<int>(visible.size()));
			if (selectedIndex >= 0)
				clipper.IncludeItemByIndex(selectedIndex);
			while (clipper.Step())
				for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
					const auto& target = *visible[index];
					const auto id = std::format("{}:{}", static_cast<int>(target.type), target.formKey);
					if (DrawSceneTargetSelectable(id.c_str(), getPresentation(target),
							selectedLocation && IsSameLocationTarget(*selectedLocation, target), isCurrent(target),
							{ .type = ContextType::Location, .locationType = target.type, .locationFormKey = target.formKey }, feature, filter)) {
						selectedLocation = target;
						changed = true;
					}
				}
		};
		if (!feature.empty())
			DrawFeatureFilter(feature, filter);
		drawGroup(T("feature.scene_manager.location.group.current", "Current"), currentTargets);
		drawGroup(T("feature.scene_manager.location.group.configured", "Configured"), configured);
		drawGroup(T("feature.scene_manager.location.group.types", "Location Types"), locationTypes, true);
		drawGroup(T("feature.scene_manager.location.group.available", "Available"), available);
		if (feature.empty())
			DrawTargetManagement();
		Util::EndSearchableCombo();
		return changed;
	}

	std::string presetLocationSearch;

	/// Lists places only installed presets supply settings for; choosing one opens it for editing.
	void DrawPresetLocations()
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		const size_t count = manager ? manager->GetPresetLocationCount() : 0;
		if (count == 0)
			return;

		ImGui::Spacing();
		const auto label = I18n::GetSingleton()->Format(TKEY("location_preset_list_title"),
			{ { "count", std::to_string(count) } }, "From presets ({count})###PresetLocations");
		const bool open = ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
		Util::AddTooltip(T(TKEY("location_preset_list_tooltip"),
			"Places your installed presets give settings. Editing a setting for one adds it to your locations."));
		if (!open)
			return;
		auto targets = manager->GetPresetLocationTargets();
		if (targets.size() > 8 || !presetLocationSearch.empty())
			Util::SearchField("##PresetSearch", presetLocationSearch, T(TKEY("location_filter_presets"), "Filter preset locations..."),
				std::min(ImGui::GetContentRegionAvail().x, 320.0f * Util::GetUIScale()), false);
		if (!presetLocationSearch.empty()) {
			std::erase_if(targets, [&](const auto& target) {
				return !Util::StringMatchesSearch(target.name, presetLocationSearch) &&
				       !Util::StringMatchesSearch(target.editorId, presetLocationSearch) &&
				       !Util::StringMatchesSearch(target.formKey, presetLocationSearch);
			});
		}
		std::vector<std::string> labels;
		std::unordered_map<std::string, size_t> labelUses;
		for (const auto& target : targets)
			++labelUses[labels.emplace_back(GetLocationTargetLabel(target))];
		for (size_t i = 0; i < targets.size(); ++i) {
			const auto& target = targets[i];
			auto text = labels[i];
			if (labelUses[text] > 1)
				text += std::format(" [{}]", target.editorId.empty() ? target.formKey : target.editorId);
			ImGui::PushID(std::format("{}:{}", static_cast<int>(target.type), target.formKey).c_str());
			if (ImGui::Selectable(text.c_str(), standaloneLocation && IsSameLocationTarget(*standaloneLocation, target)))
				standaloneLocation = target;
			ImGui::PopID();
		}
		ImGui::TreePop();
	}
}

bool SceneSettingsUI::DrawDestinationPeriods(std::span<const SceneSettingsManager::CopySource> sets, std::set<TimeOfDayPeriod>& selected)
{
	const auto periodName = [](TimeOfDayPeriod period) {
		return period == TimeOfDayPeriod::Count ? T("feature.scene_manager.weather.normal", "Normal") : GetPeriodLabel(static_cast<int>(period));
	};
	const auto count = selected.size();
	assert(count != 0);
	const auto* allLabel = T(TKEY("scene_copy_matching_periods"), "All periods");
	const auto preview = count == 1 ? std::string(periodName(*selected.begin())) : count == kPeriodCount ? std::string(allLabel) :
	                                                                                                       std::vformat(T(TKEY("scene_copy_selected"), "{} selected"), std::make_format_args(count));
	auto context = sets.front().context;
	context.period = *selected.begin();
	ImGui::SetNextItemWidth(-FLT_MIN);
	if (!BeginScenePickerCombo("##DestinationPeriods", preview.c_str(), false, GetFeatureSceneMarker({}, context)))
		return false;
	bool changed = false;
	const auto drawPeriod = [&](const auto& set) {
		const auto period = set.context.period;
		auto checked = selected.contains(period);
		const auto marker = GetFeatureSceneMarker({}, set.context);
		ImGui::PushStyleColor(ImGuiCol_Text, GetScenePickerTextColor(marker));
		if (ImGui::Checkbox(periodName(period), &checked)) {
			if (checked) {
				if (period == TimeOfDayPeriod::Count)
					selected.clear();
				else
					selected.erase(TimeOfDayPeriod::Count);
				selected.insert(period);
			} else {
				selected.erase(period);
			}
			changed = true;
		}
		ImGui::PopStyleColor();
		ReportScenePickerHint(period == SceneSettingsManager::GetCurrentPeriod(), marker);
	};
	const auto normal = std::ranges::find(sets, TimeOfDayPeriod::Count, [](const auto& set) { return set.context.period; });
	if (normal != sets.end())
		drawPeriod(*normal);
	if (sets.size() - (normal != sets.end()) == kPeriodCount) {
		bool all = selected.size() == kPeriodCount;
		if (ImGui::Checkbox(allLabel, &all)) {
			selected.clear();
			if (all)
				selected.insert_range(SceneSettingsManager::kPeriods);
			changed = true;
		}
	}
	for (const auto& set : sets)
		if (set.context.period != TimeOfDayPeriod::Count)
			drawPeriod(set);
	ImGui::EndCombo();
	return changed;
}

void SceneSettingsUI::DrawScenePickerName(const char* label, bool current, const SceneContext* destination)
{
	MenuFonts::ImFontGuard font(current ? MenuFonts::GetSectionHeadingFont() : nullptr);
	const auto marker = destination ? GetFeatureSceneMarker({}, *destination, false) : SceneSettingMarker::None;
	BrowserUI::EllipsizedText(label, 0.0f, GetScenePickerTextColor(marker));
	ReportScenePickerHint(current, marker);
}

void SceneSettingsUI::DrawStandalonePage()
{
	auto* manager = SceneSettingsManager::GetSingleton();
	globals::menu->WatchUndoTarget(MakeUndoTarget());
	const auto* manageLabel = T("feature.scene_manager.action.manage_settings", "Manage Scene Settings");
	if (Util::Button(manageLabel)) {
		SceneEntryTable::EndPresetEditing();
		SceneCopyModal::PrepareEmbedded();
		manageSettingsModal.Request();
	}
	BrowserUI::SameLineIfFits(ImGui::GetFrameHeight());
	{
		const Util::DisableGuard disabled(!PresetExportPanel::CanExport());
		const auto style = Util::TransparentIconButtonStyle();
		const float size = ImGui::GetFrameHeight();
		if (Util::LabeledButton("##ExportPreset", SceneActionIcons::kExport, ImVec2(size, size)))
			PresetExportPanel::Open();
		Util::AddTooltip(T("cs_editor.export_preset", "Export Preset..."), Util::kTooltipWhenDisabled);
	}
	DrawManageSettings();
	Util::Text::WrappedDisabled("%s", T("feature.scene_manager.feature_page_hint",
										  "You can edit Scene Manager settings directly on feature pages by clicking the layers icon on the right."));
	using ContextType = SceneSettingsManager::SceneContextType;
	const char* labels[] = { T("feature.scene_manager.tab.interior", "Interior"),
		T("feature.scene_manager.tab.time_of_day", "Time of Day"), T("feature.scene_manager.tab.locations", "Locations"),
		T("feature.scene_manager.tab.weather", "Weather"), T("feature.scene_manager.transitions", "Transition Defaults") };
	static int previousPage = -1;
	{
		const Util::DisableGuard disabled(SceneEntryTable::HasActiveDialog());
		Util::SegmentedControl("##SceneManagerPages", labels, IM_ARRAYSIZE(labels), standalonePage);
	}
	if (previousPage != standalonePage) {
		SceneEntryTable::EndPresetEditing();
		weatherPickerScroll = 0.0f;
		locationPickerScroll = 0.0f;
		previousPage = standalonePage;
	}
	ImGui::Spacing();
	switch (standalonePage) {
	case 0:
		SceneEntryTable::Draw({ .type = ContextType::Interior });
		break;
	case 1:
		{
			ImGui::TextDisabled("%s", T("feature.scene_manager.time_of_day.exterior_only", "(Exterior Only)"));
			auto currentPeriod = SceneSettingsManager::GetCurrentPeriod();
			const auto* currentPeriodName = SceneSettingsContextRules::GetCopyPeriodName(currentPeriod);
			const float currentGameHour = SceneSettingsManager::GetCurrentGameHour();
			auto currentTimeLabel = std::vformat(
				T("feature.scene_manager.time_of_day.current_time", "[{0} {1:.1f} h]"),
				std::make_format_args(currentPeriodName, currentGameHour));
			BrowserUI::SameLineIfFits(ImGui::CalcTextSize(currentTimeLabel.c_str()).x);
			ImGui::TextColored(globals::menu->GetTheme().StatusPalette.InfoColor, "%s", currentTimeLabel.c_str());
			ImGui::Spacing();
			SceneEntryTable::Draw({ .type = ContextType::TimeOfDay, .period = currentPeriod });
			break;
		}
	case 2:
	case 3:
		{
			const auto selected = GetStandaloneContext();
			auto periodic = selected && manager->IsSceneTimeOfDayEnabled(*selected);
			{
				const Util::DisableGuard disabled(!selected || SceneEntryTable::HasActiveDialog() ||
												  manager->IsContextEditModeTarget(*selected));
				if (ImGui::Checkbox(T("feature.scene_manager.tab.time_of_day", "Time of Day"), &periodic) && selected) {
					if (selected->type == ContextType::Location)
						manager->AddLocationTarget(*standaloneLocation);
					manager->SetSceneTimeOfDayEnabled(*selected, periodic);
				}
			}
			{
				const Util::DisableGuard lockTarget(SceneEntryTable::HasActiveDialog());
				const float popupRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
				ImGui::SetNextItemWidth(-FLT_MIN);
				if (standalonePage == 2)
					DrawLocationPicker(standaloneLocation, popupRight);
				else
					DrawWeatherPicker(standaloneWeather, popupRight);
				if (standalonePage == 2)
					DrawPresetLocations();
			}
			if (auto context = GetStandaloneContext()) {
				if (manager->IsSceneTimeOfDayEnabled(*context))
					context->period = SceneSettingsManager::GetCurrentPeriod();
				SceneEntryTable::Draw(*context);
			} else if (standalonePage == 2) {
				Util::Text::WrappedDisabled("%s", T("feature.scene_manager.location.no_target", "No location target is selected."));
			} else {
				Util::Text::WrappedDisabled("%s", T("feature.scene_manager.weather.no_target", "No weather is selected."));
			}
			break;
		}
	case 4:
		globals::features::sceneManager.DrawTransitions();
		break;
	}
	DrawTargetManagement();
	SceneEntryTable::FinishPagePresetFrame();
}

bool SceneSettingsUI::CanEditFeaturePage(Feature* feature)
{
	return feature && feature->loaded && LayerListsFeature(SceneSettingsManager::SceneContextType::Location, feature->GetShortName());
}

SceneSettingsManager::SettingSelection SceneSettingsUI::ResolvePageSelection(
	std::string_view feature, const std::optional<std::vector<std::string>>& pageKeys)
{
	if (!pageKeys)
		return std::nullopt;
	std::set<SceneSettingsManager::SettingIdentity> selected;
	for (const auto& setting : SceneSettingsCatalog::GetSettings()) {
		if (setting.featureShortName != feature)
			continue;
		const auto path = Util::Settings::SplitCatalogPath(setting.serializedPath);
		const auto root = path.empty() ? setting.serializedKey : std::string_view(path.front());
		if (std::ranges::contains(*pageKeys, root))
			selected.insert({ std::string(setting.featureShortName), SceneSettingsManager::SplitSettingPath(setting.settingPath), std::string(setting.settingKey) });
	}
	return selected;
}

namespace
{
	std::optional<SceneSettingsManager::SceneContextId> GetInitialPageContext(Feature& feature)
	{
		using Type = SceneSettingsManager::SceneContextType;
		const auto name = feature.GetShortName();
		if (const auto context = InitialFeatureContext(Util::IsInterior() ? Type::Interior : Type::Weather, name))
			return context;
		return InitialFeatureContext(Type::Location, name);
	}
}

bool SceneSettingsUI::BeginFeaturePageEditing(Feature* feature)
{
	if (!CanEditFeaturePage(feature))
		return false;
	const auto name = feature->GetShortName();
	featurePageKeys = feature->HasScopedDefaultSettings() ? std::optional{ feature->GetCurrentPageSettingKeys() } : std::nullopt;
	featurePageSelection = ResolvePageSelection(name, featurePageKeys);
	++featurePageScopeRevision;
	const auto remembered = featureToolbars.find(name);
	const auto context = remembered == featureToolbars.end() ? GetInitialPageContext(*feature) : std::optional{ remembered->second.context };
	if (!context)
		return false;
	RequestFeatureContext(name, *context);
	return IsFeaturePageEditing(feature);
}

bool SceneSettingsUI::IsFeaturePageEditing(Feature* feature)
{
	return feature && featureToolbarOpen && featurePageContext && featurePageName == feature->GetShortName();
}

bool SceneSettingsUI::IsFeatureToolbarOpen(std::string_view feature)
{
	const auto found = featureToolbars.find(feature);
	return found != featureToolbars.end() && found->second.open;
}

void SceneSettingsUI::UpdateFeaturePage(Feature* feature)
{
	if (feature != &globals::features::sceneManager)
		SceneEntryTable::EndPresetEditing();
	auto* manager = SceneSettingsManager::GetSingleton();
	if (!feature || featurePageName != feature->GetShortName()) {
		if (featureToolbarOpen) {
			manager->ParkContextEdit();
			featureToolbarOpen = false;
		}
		featurePageName = feature ? feature->GetShortName() : "";
		if (!feature)
			return;
		if (IsFeatureToolbarOpen(featurePageName))
			BeginFeaturePageEditing(feature);
	}
	if (!IsFeaturePageEditing(feature))
		return;
	const auto keys = feature->HasScopedDefaultSettings() ? std::optional{ feature->GetCurrentPageSettingKeys() } : std::nullopt;
	if (keys != featurePageKeys) {
		featurePageKeys = keys;
		featurePageSelection = ResolvePageSelection(featurePageName, keys);
		++featurePageScopeRevision;
	}
	if (!manager->IsContextEditing(featurePageName) || !manager->IsContextEditPreviewActive())
		manager->BeginContextEdit(featurePageName, *featurePageContext);
}

void SceneSettingsUI::HideFeaturePageEditing(std::string_view feature)
{
	if (feature.empty())
		feature = featurePageName;
	if (const auto found = featureToolbars.find(feature); found != featureToolbars.end())
		found->second.open = false;
	if (feature != featurePageName || !featureToolbarOpen)
		return;
	++featurePageScopeRevision;
	featureToolbarOpen = false;
	SceneSettingsManager::GetSingleton()->ParkContextEdit();
}

const char* SceneSettingsUI::PendingContextEditMessage()
{
	return T("feature.scene_manager.edit.finish_pending", "Save or discard unsaved scene settings before copying them, changing presets, or reloading.");
}

void SceneSettingsUI::WarnPendingContextEdit()
{
	EditorWindow::GetSingleton()->ShowNotification(PendingContextEditMessage(), Util::Colors::GetWarning());
}

bool SceneSettingsUI::SetFeaturePagePreviewPlaying(bool playing)
{
	if (!playing) {
		Util::EnvironmentControls::StopPreview();
		return true;
	}
	if (!featureToolbarOpen || !featurePageContext)
		return false;
	const auto& context = *featurePageContext;
	if (!CanPreviewContext(context))
		return false;
	auto* weather = context.type == SceneSettingsManager::SceneContextType::Weather ?
	                    RE::TESForm::LookupByID<RE::TESWeather>(context.weatherId) :
	                    nullptr;
	const auto hour = context.period != TimeOfDayPeriod::Count ?
	                      std::optional{ SceneSettingsManager::GetSingleton()->GetPeriodMidHour(context.period) } :
	                      std::nullopt;
	if (weather || hour) {
		if (!Util::EnvironmentControls::StartPreview(weather, hour))
			return false;
	} else {
		Util::EnvironmentControls::StopPreview();
	}
	if (context.type == SceneSettingsManager::SceneContextType::Location)
		if (const auto travel = GetLocationTravelCommand(context))
			SKSE::GetTaskInterface()->AddTask([command = *travel] { RE::Console::ExecuteCommand(command.c_str()); });
	return true;
}

namespace
{
	void DrawFeatureLayerActions(const SceneSettingsManager::SceneContextId& scene, const std::string& name)
	{
		using Manager = SceneSettingsManager;
		using Source = Manager::EntrySource;
		auto* manager = Manager::GetSingleton();
		const Manager::EntryLayerScope scope{ .type = scene.type, .target = scene, .period = scene.period, .feature = name, .selection = featurePageSelection };
		const auto user = manager->GetContextUserEntrySummary(scene, name, featurePageSelection);
		Manager::ContextEntrySummary preset;
		std::vector<const Manager::SettingEntry*> presetEntries;
		for (const auto& entry : manager->GetContextEntries(scene)) {
			if (entry.source != Source::Overwrite || !Manager::IsInEntryScope(entry, scope))
				continue;
			presetEntries.push_back(&entry);
			if (!entry.deleted) {
				++preset.total;
				preset.paused += entry.paused ? 1 : 0;
			}
		}
		for (const auto source : { Source::User, Source::Overwrite }) {
			ImGui::PushID(static_cast<int>(source));
			const bool isUser = source == Source::User;
			const auto& summary = isUser ? user : preset;
			const bool canDelete = isUser ? user.total != 0 : !presetEntries.empty();
			ImGui::TextUnformatted(isUser ? T("feature.scene_manager.section.user_settings", "User Settings") :
											T("feature.scene_manager.section.overwrite_files", "Preset Settings"));
			SceneEntryTable::DrawLayerActions(scope, source, summary.AllPaused(), summary.total != 0, true, canDelete, [&] { manager->SetContextEntriesPaused(scene, !summary.AllPaused(), name, featurePageSelection, source, true); }, [&] {
					ImGui::CloseCurrentPopup();
					if (!isUser) {
						SceneEntryTable::RequestFeaturePresetDeletion(presetEntries);
						return;
					}
					featureDeleteConfirmation.title = T("feature.scene_manager.edit.delete_title", "Delete Scene Settings?");
					featureDeleteConfirmation.message = T("feature.scene_manager.edit.delete_message", "Delete this feature's User Settings from the selected scene?");
					featureDeleteConfirmation.confirmLabel = T("feature.scene_manager.action.delete", "Delete");
					featureDeleteConfirmation.cancelLabel = T("feature.scene_manager.action.cancel", "Cancel");
					featureDeleteConfirmation.Request(); }, true);
			ImGui::PopID();
			if (isUser)
				ImGui::Separator();
		}
	}
}

bool SceneSettingsUI::DrawFeaturePageControls(Feature* feature, bool enabled)
{
	if (!CanEditFeaturePage(feature))
		return false;
	const auto name = feature->GetShortName();
	if (!enabled || !IsFeaturePageEditing(feature))
		return false;
	globals::menu->WatchUndoTarget(MakeToolbarUndoTarget(name, *featurePageContext));
	auto* manager = SceneSettingsManager::GetSingleton();
	using ContextType = SceneSettingsManager::SceneContextType;
	constexpr std::array types{ ContextType::Interior, ContextType::TimeOfDay, ContextType::Weather, ContextType::Location };
	const char* labels[] = { T("feature.scene_manager.tab.interior", "Interior"), T("feature.scene_manager.tab.time_of_day", "Time of Day"),
		T("feature.scene_manager.tab.weather", "Weather"), T("feature.scene_manager.tab.locations", "Locations") };
	std::array<SceneSettingMarker, types.size()> typeMarkers;
	float typeWidth = 0.0f;
	for (std::size_t index = 0; index < types.size(); ++index) {
		typeMarkers[index] = GetFeatureSceneMarker(name, { .type = types[index] }, false, true);
		typeWidth = std::max(typeWidth, ImGui::CalcTextSize(labels[index]).x);
	}
	typeWidth = ComboWidth(typeWidth);
	const float actionWidth = BrowserUI::IconButtonSize();
	const float cellPadding = ImGui::GetStyle().ItemInnerSpacing.x;
	ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(cellPadding * 0.5f, ImGui::GetStyle().CellPadding.y));
	const SKSE::stl::scope_exit restorePadding([]() noexcept { ImGui::PopStyleVar(); });
	const float periodWidth = GetPeriodPickerWidth(*featurePageContext);
	const bool hasTargetPicker = featurePageContext->type == ContextType::Weather || featurePageContext->type == ContextType::Location;
	const bool hasPeriodPicker = featurePageContext->type != ContextType::Interior;
	const int pickerColumns = hasPeriodPicker ? 2 : 1;
	constexpr int actionColumns = 5;
	const int inlineColumns = pickerColumns + actionColumns + (hasTargetPicker ? 0 : 1);
	const float targetWidth = periodWidth + (hasTargetPicker ? ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x : 0.0f);
	const float availableWidth = ImGui::GetContentRegionAvail().x;
	const float toolbarRight = ImGui::GetCursorScreenPos().x + availableWidth;
	const bool singleRow = availableWidth >= typeWidth + targetWidth + actionWidth * actionColumns + cellPadding * inlineColumns;
	if (ImGui::BeginTable("##FeatureSceneEditorBar", singleRow ? inlineColumns : pickerColumns, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
		ImGui::TableSetupColumn("##type", ImGuiTableColumnFlags_WidthFixed, typeWidth);
		if (hasPeriodPicker) {
			if (hasTargetPicker || !singleRow)
				ImGui::TableSetupColumn("##target", ImGuiTableColumnFlags_WidthStretch);
			else
				ImGui::TableSetupColumn("##target", ImGuiTableColumnFlags_WidthFixed, periodWidth);
		}
		if (singleRow) {
			for (int column = 0; column < actionColumns - 1; ++column)
				ImGui::TableSetupColumn("##action", ImGuiTableColumnFlags_WidthFixed, actionWidth);
			if (!hasTargetPicker)
				ImGui::TableSetupColumn("##space", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("##close", ImGuiTableColumnFlags_WidthFixed, actionWidth);
		}
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		ImGui::SetNextItemWidth(-FLT_MIN);
		const auto selected = std::ranges::find(types, featurePageContext->type) - types.begin();
		if (BeginScenePickerCombo("##FeatureSceneType", labels[selected], false, typeMarkers[selected])) {
			for (int index = 0; index < IM_ARRAYSIZE(labels); ++index) {
				auto context = InitialFeatureContext(types[index], name);
				const Util::DisableGuard disabled(!context);
				ImGui::PushStyleColor(ImGuiCol_Text, GetScenePickerTextColor(typeMarkers[index]));
				if (Util::RoundedSelectable(labels[index], selected == index) && context)
					RequestFeatureContext(name, *context);
				ImGui::PopStyleColor();
				ReportScenePickerHint(false, typeMarkers[index]);
				if (selected == index)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		if (hasPeriodPicker) {
			ImGui::TableSetColumnIndex(1);
			const float popupRight = singleRow ? ImGui::GetCurrentTable()->Columns[inlineColumns - 1].WorkMinX + actionWidth : toolbarRight;
			DrawFeatureTargetPicker(name, *featurePageContext, periodWidth, popupRight);
		}
		if (!singleRow) {
			ImGui::EndTable();
			if (hasTargetPicker) {
				const float rowWidth = actionWidth * actionColumns + ImGui::GetStyle().ItemSpacing.x * (actionColumns - 1);
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - rowWidth));
			}
			ImGui::BeginGroup();
		}
		const auto nextAction = [&](int column) {
			if (singleRow)
				ImGui::TableSetColumnIndex(pickerColumns + column);
			else if (column > 0)
				BrowserUI::SameLineIfFits(actionWidth);
		};
		const auto scene = *featurePageContext;
		SceneEntryTable::BeginFeaturePresetFrame(scene, name);
		nextAction(0);
		const bool playing = Util::EnvironmentControls::IsPreviewActive();
		{
			const Util::DisableGuard disabled(!playing && !CanPreviewContext(*featurePageContext));
			if (BrowserUI::IconButton("##Preview", playing ? Icons::TI(ICON_TI_PLAYER_STOP) : SceneActionIcons::kResume,
					playing ? T("feature.scene_manager.edit.stop_preview", "Stop preview and release weather/time locks") :
							  T("feature.scene_manager.edit.play_preview", "Preview the selected scene and lock its weather/time"),
					playing))
				SetFeaturePagePreviewPlaying(!playing);
		}
		nextAction(1);
		{
			const Util::DisableGuard disabled(!manager->HasPendingContextEdit());
			if (BrowserUI::IconButton("##Save", SceneActionIcons::kSave, T("feature.scene_manager.action.save", "Save")))
				featureSaveFailed = !manager->SaveContextEdit();
		}
		nextAction(2);
		{
			const Util::DisableGuard disabled(manager->HasPendingContextEdit());
			if (BrowserUI::IconButton("##Copy", SceneActionIcons::kCopy, T("ui.copy", "Copy")))
				SceneCopyModal::Open(*featurePageContext, name, featurePageSelection);
		}
		nextAction(3);
		constexpr auto* bulkPopup = "##AllSceneSettings";
		const bool bulkActive = ImGui::IsPopupOpen(bulkPopup);
		if (BrowserUI::IconButton("##SceneSettingsActions", Icons::TI(ICON_TI_ADJUSTMENTS_HORIZONTAL),
				T("feature.scene_manager.action.all_settings", "All Settings"), bulkActive)) {
			ImGui::OpenPopup(bulkPopup);
			const auto min = ImGui::GetItemRectMin();
			ImGui::SetNextWindowPos(ImVec2(min.x, ImGui::GetItemRectMax().y), ImGuiCond_Appearing);
		}
		if (ImGui::IsPopupOpen(bulkPopup)) {
			const float popupWidth = std::ceil(SceneEntryTable::GetLayerActionsWidth(SceneSettingsManager::EntrySource::Overwrite)) +
			                         ImGui::GetStyle().WindowPadding.x * 2.0f;
			ImGui::SetNextWindowSizeConstraints(ImVec2(popupWidth, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
			if (ImGui::BeginPopup(bulkPopup)) {
				DrawFeatureLayerActions(scene, name);
				ImGui::EndPopup();
			}
		}
		if (singleRow) {
			ImGui::TableSetColumnIndex(inlineColumns - 1);
		} else {
			BrowserUI::SameLineIfFits(actionWidth);
			if (!hasTargetPicker)
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - actionWidth));
		}
		if (BrowserUI::IconButton("##CloseSceneToolbar", Icons::TI(ICON_TI_X), T("feature.scene_manager.action.close", "Close")))
			HideFeaturePageEditing();
		if (singleRow)
			ImGui::EndTable();
		else
			ImGui::EndGroup();
	}
	if (featureDeleteConfirmation.Draw()) {
		manager->ClearContextEntries(*featurePageContext, name, featurePageSelection);
	}
	SceneCopyModal::Draw(*featurePageContext, name);
	if (featureSaveFailed)
		Util::Text::WrappedError("%s", T("feature.scene_manager.edit.save_failed",
										   "Could not save scene settings. Your unsaved changes are kept. Try Save again."));
	ImGui::Separator();
	return true;
}

void SceneSettingsUI::DrawFeaturePageBody(Feature* feature)
{
	if (!IsFeaturePageEditing(feature))
		return;
	const auto name = feature->GetShortName();
	const auto context = *featurePageContext;
	SceneEntryTable::BeginFeaturePresetFrame(context, name);
	SceneFeatureReplica::Draw(name, context);
	SceneEntryTable::FinishFeaturePresetFrame();
	auto* manager = SceneSettingsManager::GetSingleton();
	if (!manager->IsContextEditing(name))
		manager->BeginContextEdit(name, context);
}

bool SceneSettingsUI::DrawWeatherTargetPicker(RE::FormID& selected, float& scroll)
{
	return DrawWeatherPicker(selected, ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x, {}, &scroll);
}

bool SceneSettingsUI::DrawLocationTargetPicker(std::optional<SceneSettingsManager::LocationTarget>& selected, float& scroll)
{
	return DrawLocationPicker(selected, ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x, {}, &scroll);
}
