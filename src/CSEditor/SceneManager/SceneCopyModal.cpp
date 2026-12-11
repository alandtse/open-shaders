#include "SceneCopyModal.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "../../I18n/I18n.h"
#include "../Browser/BrowserWidgets.h"
#include "../EditorWindow.h"
#include "IconsTabler.h"
#include "SceneSettingsContextRules.h"
#include "SceneSettingsUI.h"
#include "Utils/SettingsCatalog.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "cs_editor."

namespace
{
	using SceneContextId = SceneSettingsManager::SceneContextId;
	using SceneContextType = SceneSettingsManager::SceneContextType;
	using CopyCandidate = SceneSettingsManager::CopyCandidate;
	using CopyConflictPolicy = SceneSettingsManager::CopyConflictPolicy;
	using CopyRequest = SceneSettingsManager::CopyRequest;
	using PreparedCopy = SceneSettingsManager::PreparedCopy;
	using SettingIdentity = SceneSettingsManager::SettingIdentity;
	using CopyRejection = SceneSettingsManager::CopyRejection;
	using CopySource = SceneSettingsManager::CopySource;
	using EntrySource = SceneSettingsManager::EntrySource;
	using TimeOfDayPeriod = SceneSettingsManager::TimeOfDayPeriod;

	/// Fixed ID behind the translated title, so the popup survives a language switch.
	constexpr const char* kPopupId = "###SceneCopyModal";

	/// Sizes in font heights, so the modal scales with the UI font.
	constexpr float kModalWidthEm = 42.0f;
	constexpr float kPaneHeightEm = 14.0f;
	/// Large fonts would otherwise push the modal past the screen edge.
	constexpr float kMaxViewportWidthShare = 0.9f;
	constexpr int kSceneRows = 5;
	constexpr float kReviewSettingColumnWeight = 2.0f;

	constexpr ImGuiTableFlags kDetailsTableFlags =
		ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_NoSavedSettings;

	constexpr std::array kContextTypes{ SceneContextType::Interior, SceneContextType::TimeOfDay,
		SceneContextType::Location, SceneContextType::Weather };

	/** @brief Which side of the copy the page is on: From copies into it, To copies out of it. */
	enum class CopyDirection
	{
		From,
		To
	};

	/** @brief How one setting fares in a copy; also the order the summary chips list them in. */
	enum class CopyOutcome
	{
		Copy,
		AlreadySet,
		Dropped
	};
	constexpr std::array kOutcomes{ CopyOutcome::Copy, CopyOutcome::AlreadySet, CopyOutcome::Dropped };

	/** @brief One scene (a weather, a location, the interior or the time of day) with the sets it resolves. */
	struct SceneRow
	{
		SceneContextId scene;
		std::string name;
		std::vector<CopySource> sets;
		bool flat = false;
		bool current = false;

		/** @brief The set a period addresses: the flat set for any period, or null when the scene has none. */
		const CopySource* FindSet(TimeOfDayPeriod period) const
		{
			if (flat)
				return &sets.front();
			const auto it = std::ranges::find(sets, period, [](const auto& set) { return set.context.period; });
			return it == sets.end() ? nullptr : &*it;
		}
	};

	struct SceneList
	{
		std::vector<SceneRow> rows;
		std::vector<CopySource> sources;
	};

	/** @brief Filters outlive the modal, so reopening it lands where the user left off. */
	struct Filters
	{
		CopyDirection direction = CopyDirection::To;
		std::optional<SceneContextType> type;
	};
	Filters filters;

	struct SourceChoice
	{
		SceneContextId context;
		std::set<SettingIdentity> settings;
		bool allSourcePeriods = false;
	};

	/** @brief One details-table row: a setting that fares the same way in every destination it names. */
	struct DetailRow
	{
		std::string feature;
		std::string featureShortName;
		std::string name;
		std::string value;
		/// The destination's current value, which Overwrite would replace.
		std::optional<std::string> previous;
		CopyRejection rejection = CopyRejection::None;
		CopyOutcome outcome = CopyOutcome::Copy;
		size_t destinationCount = 0;
		/// Newline-joined, ready for the tooltip.
		std::string destinationNames;
	};

	/** @brief Setting counts across every destination, grouped the way the copy lands them. */
	struct CopySummary
	{
		std::array<size_t, kOutcomes.size()> counts{};
		std::map<CopyRejection, size_t> dropped;
		/// Sorted by feature, so the table can head each run of rows with its feature.
		std::vector<DetailRow> details;

		size_t Count(CopyOutcome outcome) const { return counts[std::to_underlying(outcome)]; }
	};

	struct SourceSettings
	{
		std::vector<CopyCandidate> rows;
		std::map<SceneSettingsManager::SettingIdentity, std::string> periodValues;
	};

	struct SourcePicker
	{
		EntrySource layer = EntrySource::User;
		struct Picks
		{
			std::set<SettingIdentity> excluded;
			bool allSourcePeriods = false;
			SceneSettingsManager::RevisionCache<SourceSettings> settings;
		};
		std::map<std::pair<EntrySource, SceneContextId>, Picks> picks;
		std::map<EntrySource, std::vector<SceneContextId>> checked;
		std::map<EntrySource, std::optional<SceneContextId>> focus;
		std::string search;
		std::string sceneSearch;
	};

	/** @brief One opening of the modal. Only the page that opened it draws it: a popup opened under one
	 *  page's ID stack cannot be drawn under another's. */
	struct Session
	{
		SceneContextId page;
		std::string featureShortName;
		std::string featureName;
		SceneSettingsManager::SettingSelection pageScope;
		EntrySource sourceLayer = EntrySource::User;
		std::string pageName;
		SourcePicker outgoing;
		SourcePicker incoming;
		std::map<SceneContextId, std::set<TimeOfDayPeriod>> destinations;
		std::string destinationSearch;
		std::optional<SceneContextType> destinationType;
		SceneSettingsManager::RevisionCache<std::vector<size_t>> destinationMatches;
		Util::DeferredModal modal;
		std::optional<CopyOutcome> detailsFilter;
		SceneSettingsManager::RevisionCache<SceneList> scenes;
		SceneSettingsManager::RevisionCache<std::vector<PreparedCopy>> prepared;
		SceneSettingsManager::RevisionCache<CopySummary> summary;
	};
	Session session;
	struct StandaloneCopy : SourcePicker
	{
		std::optional<SceneContextType> sourceType;
		SceneSettingsManager::RevisionCache<std::vector<CopySource>> sources;
		Util::ConfirmationPopup confirmUserCopy;
		Util::DeferredModal destinations;
	};
	StandaloneCopy standalone;
	bool embedded = false;

	std::string GetSourceValue(const CopyCandidate& setting)
	{
		return setting.deleted ? T(TKEY("scene_page_copy_removed"), "Mod value removed") :
		       setting.paused  ? T(TKEY("scene_page_copy_disabled"), "Disabled") :
		                         Util::Settings::FormatValue(setting.value);
	}

	SourceSettings GetSourceSettings(const SceneContextId& context, EntrySource layer, bool allPeriods)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		SourceSettings settings{ manager->GetCopySourceSettings(context, layer, allPeriods) };
		for (auto& row : settings.rows)
			row.compatible = true;
		if (allPeriods && context.period != TimeOfDayPeriod::Count) {
			auto source = context;
			for (const auto period : SceneSettingsManager::kPeriods) {
				source.period = period;
				for (const auto& setting : manager->GetCopySourceSettings(source, layer)) {
					auto& values = settings.periodValues[setting.setting];
					if (!values.empty())
						values += ", ";
					values += std::format("{}: {}", SceneSettingsContextRules::GetCopyPeriodName(period), GetSourceValue(setting));
				}
			}
		}
		return settings;
	}

	bool DrawAllSourcePeriods(bool& selected)
	{
		const bool changed = ImGui::Checkbox(T(TKEY("scene_copy_all_source_periods"), "All Source Periods"), &selected);
		Util::AddTooltip(T(TKEY("scene_copy_all_source_periods_tooltip"), "Copies each saved value to the matching time of day."));
		return changed;
	}

	SceneSettingsManager::RevisionCache<bool> sourceCheck;

	using Util::Settings::FormatValue;

	/** @brief Heading a scene's type is listed under. */
	const char* GetContextTypeLabel(SceneContextType type)
	{
		switch (type) {
		case SceneContextType::Interior:
			return T(TKEY("scene_page_group_interior"), "Interior");
		case SceneContextType::Weather:
			return T(TKEY("scene_page_group_weather"), "Weather");
		case SceneContextType::Location:
			return T(TKEY("scene_page_group_location"), "Location");
		default:
			return T(TKEY("scene_page_group_time_of_day"), "Time of Day");
		}
	}

	/** @brief Why one candidate is not going to be copied. Empty when it is. */
	const char* GetRejectionText(CopyRejection rejection)
	{
		switch (rejection) {
		case CopyRejection::NotInCatalog:
			return T(TKEY("scene_page_copy_reject_catalog"), "Not a setting a scene can override.");
		case CopyRejection::NotBlendable:
			return T(TKEY("scene_page_copy_reject_blendable"), "Only blendable values can vary by time of day or weather.");
		case CopyRejection::NotAllowedInLayer:
			return T(TKEY("scene_page_copy_reject_layer"), "This page cannot hold this setting.");
		case CopyRejection::ValueRejected:
			return T(TKEY("scene_page_copy_reject_value"), "The value is not valid here.");
		case CopyRejection::GroupCompanionRejected:
			return T(TKEY("scene_page_copy_reject_companion"), "Another part of the same control cannot be copied.");
		default:
			return "";
		}
	}

	/** @brief A translated "{}" pattern filled with one count. */
	std::string FormatCount(const char* format, size_t count)
	{
		return std::vformat(format, std::make_format_args(count));
	}

	Icons::GlyphRef GetOutcomeIcon(CopyOutcome outcome)
	{
		switch (outcome) {
		case CopyOutcome::Copy:
			return Icons::TI(ICON_TI_CHECK);
		case CopyOutcome::AlreadySet:
			return Icons::TI(ICON_TI_REFRESH);
		default:
			return Icons::TI(ICON_TI_X);
		}
	}

	/** @brief The translated "{}" pattern an outcome's chip counts with. */
	const char* GetOutcomeCountFormat(CopyOutcome outcome)
	{
		switch (outcome) {
		case CopyOutcome::Copy:
			return T(TKEY("scene_copy_will_copy"), "{} will copy");
		case CopyOutcome::AlreadySet:
			return T(TKEY("scene_copy_already_set"), "{} already set");
		default:
			return T(TKEY("scene_copy_dropped"), "{} dropped");
		}
	}

	/** @brief What happens to one details row, for its glyph's tooltip. */
	const char* GetDetailTooltip(CopyOutcome outcome, CopyRejection rejection = CopyRejection::None)
	{
		switch (outcome) {
		case CopyOutcome::Copy:
			return T(TKEY("scene_copy_row_copy_tooltip"), "Copies into the destination.");
		case CopyOutcome::AlreadySet:
			return T(TKEY("scene_copy_row_already_set_tooltip"),
				"The destination already holds this setting.");
		default:
			return GetRejectionText(rejection);
		}
	}

	/** @brief A scene's identity, shared by all of its period sets. */
	SceneContextId GetSceneOf(SceneContextId context)
	{
		context.period = TimeOfDayPeriod::Count;
		return context;
	}

	/** @brief A set's name without its period. The time of day has no scene name, so its type stands in. */
	std::string GetSceneName(const CopySource& set)
	{
		if (set.context.type == SceneContextType::TimeOfDay)
			return GetContextTypeLabel(SceneContextType::TimeOfDay);
		if (set.context.period == TimeOfDayPeriod::Count)
			return set.displayName;
		const auto suffix = std::format(" / {}", SceneSettingsContextRules::GetCopyPeriodName(set.context.period));
		assert(set.displayName.ends_with(suffix));
		return set.displayName.substr(0, set.displayName.size() - suffix.size());
	}

	/** @brief Groups the manager's per-period sets into one row per scene, keeping the manager's order. */
	std::vector<SceneRow> BuildRows(const std::vector<CopySource>& sets)
	{
		std::vector<SceneRow> rows;
		std::map<SceneContextId, size_t> rowIndices;
		for (const auto& set : sets) {
			const auto scene = GetSceneOf(set.context);
			const auto [indexIt, inserted] = rowIndices.try_emplace(scene, rows.size());
			if (inserted)
				rows.push_back({ .scene = scene,
					.name = GetSceneName(set) });
			auto& row = rows[indexIt->second];
			row.sets.push_back(set);
			row.current |= set.current;
		}
		for (auto& row : rows) {
			std::ranges::sort(row.sets, {}, [](const auto& set) { return set.context.period; });
			row.flat = row.sets.size() == 1 && row.sets.front().context.period == TimeOfDayPeriod::Count;
		}
		return rows;
	}

	/** @brief Scene Manager's category selector, with All clearing the filter. */
	template <typename Option, size_t Count, typename Describe>
	void DrawSceneFilter(const char* id, std::optional<Option>& filter, const std::array<Option, Count>& options,
		Describe describe)
	{
		std::array<const char*, Count + 1> labels{ T(TKEY("filter_all"), "All") };
		int selected = 0;
		for (size_t i = 0; i < Count; ++i) {
			labels[i + 1] = describe(options[i]);
			if (filter == options[i])
				selected = static_cast<int>(i + 1);
		}
		if (Util::SegmentedControl(id, labels.data(), static_cast<int>(labels.size()), selected))
			filter = selected == 0 ? std::nullopt : std::optional{ options[selected - 1] };
	}

	/** @brief Previews whole controls using the same conflict rules as ApplyCopyCandidates. */
	CopySummary BuildSummary(const std::vector<PreparedCopy>& copies)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		CopySummary summary;
		// A setting that fares alike in several destinations is one row, so its key holds everything the row shows.
		using RowKey = std::tuple<SceneSettingsManager::SettingIdentity, CopyOutcome, std::string, nlohmann::json, bool, std::optional<std::string>, CopyRejection>;
		std::map<RowKey, size_t> rowIndices;
		for (const auto& copy : copies) {
			const auto& candidates = copy.candidates;
			const auto destinationName = manager->GetSceneContextDisplayName(copy.destination);
			std::map<SceneSettingsContextRules::CopyGroupKey, std::vector<const CopyCandidate*>> groups;
			for (const auto& candidate : candidates)
				groups[SceneSettingsContextRules::GetCopyGroupKey(candidate.setting)].push_back(&candidate);
			for (const auto& [groupKey, group] : groups) {
				const auto& featureShortName = std::get<0>(groupKey);
				const auto outcome = std::ranges::any_of(group, std::logical_not{}, &CopyCandidate::compatible) ?
				                         CopyOutcome::Dropped :
				                     std::ranges::any_of(group, std::identity{}, &CopyCandidate::conflicts) ?
				                         CopyOutcome::AlreadySet :
				                         CopyOutcome::Copy;
				summary.counts[std::to_underlying(outcome)] += group.size();
				for (const auto* candidate : group) {
					if (outcome == CopyOutcome::Dropped)
						++summary.dropped[candidate->rejection];
					auto previous = outcome == CopyOutcome::AlreadySet && candidate->destinationValue ?
					                    std::optional{ FormatValue(*candidate->destinationValue) } :
					                    std::nullopt;
					std::string value = candidate->deleted ? T(TKEY("scene_page_copy_removed"), "Mod value removed") :
					                    candidate->paused  ? T(TKEY("scene_page_copy_disabled"), "Disabled") :
					                    candidate->removes ? T(TKEY("scene_page_copy_cleared"), "Override removed") :
					                                         FormatValue(candidate->value);
					const auto [indexIt, inserted] = rowIndices.try_emplace(
						RowKey{ candidate->setting, outcome, value, candidate->value, candidate->deleted, previous, candidate->rejection }, summary.details.size());
					if (inserted)
						summary.details.push_back({ .feature = SceneSettingsManager::GetFeatureDisplayName(featureShortName),
							.featureShortName = featureShortName,
							.name = candidate->displayName,
							.value = std::move(value),
							.previous = std::move(previous),
							.rejection = candidate->rejection,
							.outcome = outcome });
					auto& row = summary.details[indexIt->second];
					++row.destinationCount;
					if (!row.destinationNames.empty())
						row.destinationNames += '\n';
					row.destinationNames += destinationName;
				}
			}
		}
		std::ranges::stable_sort(summary.details, {}, &DetailRow::feature);
		return summary;
	}

	/** @brief Commits the plan as one batch and reports what landed in a toast. */
	bool RunCopy(const std::vector<PreparedCopy>& copies, CopyConflictPolicy policy)
	{
		const auto result = SceneSettingsManager::GetSingleton()->ApplyCopyBatch(copies, policy);
		if (result.blockedByPendingEdit) {
			SceneSettingsUI::WarnPendingContextEdit();
			return false;
		}
		auto copied = result.copied;
		auto overwritten = result.overwritten;
		// Dropped rows count as skipped; the summary already said why they were dropped.
		auto skipped = result.skipped + result.incompatible;
		EditorWindow::GetSingleton()->ShowNotification(
			std::vformat(T(TKEY("scene_page_copy_result"), "{} copied, {} overwritten, {} skipped"),
				std::make_format_args(copied, overwritten, skipped)),
			result.Changed() ? Util::Colors::GetSuccess() : Util::Colors::GetWarning());
		return true;
	}

	void InvalidateCopy()
	{
		session.prepared = {};
		session.summary = {};
	}

	void InvalidateScenes()
	{
		session.scenes = {};
		session.destinationMatches = {};
		InvalidateCopy();
	}

	/** @brief A glyph in a font-sized box `height` tall, so the text after it lines up whatever the glyph's width. */
	void DrawOutcomeGlyph(Icons::GlyphRef icon, float height)
	{
		const float box = ImGui::GetFontSize();
		const ImVec2 min = ImGui::GetCursorScreenPos();
		ImGui::Dummy(ImVec2(box, height));
		Icons::DrawCenteredGlyph(ImGui::GetWindowDrawList(), ImVec2(min.x, min.y + (height - box) * 0.5f),
			ImVec2(box, box), icon, ImGui::GetColorU32(ImGuiCol_TextDisabled));
		ImGui::SameLine();
	}

	std::set<TimeOfDayPeriod> DefaultDestinationPeriods(const SceneRow& row, bool allPeriods)
	{
		if (allPeriods) {
			std::set<TimeOfDayPeriod> periods;
			for (const auto& set : row.sets)
				periods.insert(set.context.period);
			return periods;
		}
		auto period = session.page.period;
		if (period == TimeOfDayPeriod::Count && SceneSettingsManager::GetSingleton()->IsSceneTimeOfDayEnabled(row.scene))
			period = SceneSettingsManager::GetCurrentPeriod();
		const auto* set = row.FindSet(period);
		if (!set)
			set = row.FindSet(SceneSettingsManager::GetCurrentPeriod());
		return { set ? set->context.period : row.sets.front().context.period };
	}

	float PickerHeight()
	{
		const auto& style = ImGui::GetStyle();
		const float header = ImGui::GetTextLineHeight() + 2.0f * style.CellPadding.y;
		const float row = ImGui::GetFrameHeight() + 2.0f * style.CellPadding.y;
		return std::max(ImGui::GetFontSize() * kPaneHeightEm, header + row * kSceneRows + 2.0f * style.ChildBorderSize);
	}

	std::optional<bool> DrawSelectButtons(bool enabled, std::size_t count)
	{
		ImGui::PushID(ImGui::TableGetColumnIndex());
		std::optional<bool> action;
		{
			const Util::DisableGuard disabled(!enabled);
			if (ImGui::SmallButton(T("feature.scene_manager.action.select_all", "Select All")))
				action = true;
			ImGui::SameLine();
			if (ImGui::SmallButton(T("feature.scene_manager.action.select_none", "Select None")))
				action = false;
		}
		ImGui::SameLine();
		BrowserUI::MetaText(FormatCount(T(TKEY("scene_copy_selected"), "{} selected"), count).c_str());
		ImGui::PopID();
		return action;
	}

	bool BeginPickerLayout(const char* id, const char* left, const char* right, float leftWeight, float rightWeight)
	{
		if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable | ImGuiTableFlags_Borders | ImGuiTableFlags_NoSavedSettings))
			return false;
		ImGui::TableSetupColumn(left, ImGuiTableColumnFlags_WidthStretch, leftWeight);
		ImGui::TableSetupColumn(right, ImGuiTableColumnFlags_WidthStretch, rightWeight);
		ImGui::TableHeadersRow();
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		return true;
	}

	bool DrawDestinationPickers(const SceneList& scenes, std::uint64_t revision, bool allPeriods)
	{
		const bool searched = Util::SearchField("##DestinationSearch", session.destinationSearch, T("ui.search", "Search..."), -FLT_MIN, true);
		const auto& matches = session.destinationMatches.Get(revision, [&] {
			std::vector<size_t> visible;
			for (size_t i = 0; i < scenes.rows.size(); ++i) {
				const auto& row = scenes.rows[i];
				if ((!session.destinationType || row.scene.type == session.destinationType) && Util::StringMatchesSearch(row.name, session.destinationSearch))
					visible.push_back(i);
			}
			return visible; }, searched);

		bool changed = false;
		if (const auto action = DrawSelectButtons(!matches.empty(), session.destinations.size())) {
			for (const auto i : matches) {
				const auto& row = scenes.rows[i];
				if (*action) {
					if (!session.destinations.contains(row.scene))
						session.destinations.emplace(row.scene, DefaultDestinationPeriods(row, allPeriods));
				} else {
					session.destinations.erase(row.scene);
				}
			}
			changed = true;
		}
		const float rowHeight = ImGui::GetFrameHeight() + 2.0f * ImGui::GetStyle().CellPadding.y;
		const float height = PickerHeight();
		if (!ImGui::BeginTable("##DestinationScenes", 2, kDetailsTableFlags, ImVec2(0.0f, height)))
			return changed;
		ImGui::TableSetupColumn(T("menu.features.filter_label_scene", "Scene"), ImGuiTableColumnFlags_WidthStretch, kReviewSettingColumnWeight);
		ImGui::TableSetupColumn(T(TKEY("scene_copy_period_column"), "Destination periods"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();
		if (matches.empty()) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			Util::TextUnformattedDisabled(T(TKEY("scene_copy_no_destinations"), "No matching scenes."));
		}
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(matches.size()), rowHeight);
		while (clipper.Step()) {
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
				const auto index = matches[i];
				const auto& row = scenes.rows[index];
				ImGui::PushID(static_cast<int>(index));
				ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
				ImGui::TableNextColumn();
				auto selected = session.destinations.find(row.scene);
				bool checked = selected != session.destinations.end();
				const bool toggled = ImGui::Checkbox("##destination", &checked);
				ImGui::SameLine();
				ImGui::AlignTextToFramePadding();
				SceneSettingsUI::DrawScenePickerName(row.name.c_str(), row.current, &row.scene);
				if (toggled || ImGui::IsItemClicked()) {
					if (selected == session.destinations.end())
						selected = session.destinations.emplace(row.scene, DefaultDestinationPeriods(row, allPeriods)).first;
					else {
						session.destinations.erase(selected);
						selected = session.destinations.end();
					}
					changed = true;
				}
				ImGui::TableNextColumn();
				if (selected != session.destinations.end() && row.scene.type != SceneContextType::Interior) {
					auto& periods = selected->second;
					if (allPeriods || row.sets.size() == 1) {
						ImGui::AlignTextToFramePadding();
						ImGui::TextUnformatted(allPeriods                                 ? T(TKEY("scene_copy_matching_periods"), "All periods") :
											   *periods.begin() == TimeOfDayPeriod::Count ? T("feature.scene_manager.weather.normal", "Normal") :
																							SceneSettingsContextRules::GetCopyPeriodName(*periods.begin()));
					} else if (SceneSettingsUI::DrawDestinationPeriods(row.sets, periods)) {
						if (periods.empty())
							session.destinations.erase(selected);
						changed = true;
					}
				}
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
		return changed;
	}

	/** @brief The dimmed arrow pointing from what a copy reads to what it writes. */
	void DrawArrow()
	{
		const Icons::GlyphRef arrow = Icons::TI(ICON_TI_CHEVRON_RIGHT);
		Icons::FontGuard font(arrow);
		Util::Text::Disabled("%s", arrow.utf8);
	}

	void DrawSceneCaption(const char* label, const std::string& name)
	{
		const auto caption = std::format("{}: {}", label, name);
		ImGui::AlignTextToFramePadding();
		BrowserUI::MetaText(caption.c_str());
	}

	/** @brief An outcome count filters the details when several outcomes are present. */
	void DrawOutcomeCount(const CopySummary& summary, CopyOutcome outcome, const char* label, bool filterable)
	{
		const auto icon = GetOutcomeIcon(outcome);
		const bool active = session.detailsFilter == outcome;
		if (filterable) {
			ImGui::PushID(static_cast<int>(outcome));
			if (ImGui::RadioButton(label, active))
				session.detailsFilter = active ? std::nullopt : std::optional{ outcome };
			ImGui::PopID();
		} else {
			DrawOutcomeGlyph(icon, ImGui::GetTextLineHeight());
			Util::Text::Secondary("%s", label);
		}

		std::string tooltip;
		if (outcome == CopyOutcome::Dropped)
			for (const auto& [rejection, reasonCount] : summary.dropped) {
				const char* reason = GetRejectionText(rejection);
				tooltip += std::vformat(T(TKEY("scene_copy_dropped_reason"), "{} dropped: {}"),
					std::make_format_args(reasonCount, reason));
				tooltip += '\n';
			}
		if (filterable)
			tooltip += active ? T(TKEY("scene_copy_filter_clear_tooltip"), "Click to list every setting again.") :
			                    T(TKEY("scene_copy_filter_tooltip"), "Click to list only these in the details.");
		if (!tooltip.empty())
			Util::AddTooltip(tooltip.c_str());
	}

	/** @brief One details row: outcome glyph and name, then the value, or the old value it replaces and the new.
	 *  @param merged Whether the plan has several destinations, so the row says how many it stands for. */
	void DrawDetailRow(const DetailRow& row, bool merged)
	{
		const char* tooltip = GetDetailTooltip(row.outcome, row.rejection);
		const bool dropped = row.outcome == CopyOutcome::Dropped;
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		DrawOutcomeGlyph(GetOutcomeIcon(row.outcome), ImGui::GetTextLineHeight());
		Util::AddTooltip(tooltip);
		const auto countLabel = merged ? std::format("×{}", row.destinationCount) : std::string{};
		const float countWidth = merged ? ImGui::CalcTextSize(countLabel.c_str()).x + ImGui::GetStyle().ItemSpacing.x : 0.0f;
		BrowserUI::EllipsizedText(row.name.c_str(), std::max(1.0f, ImGui::GetContentRegionAvail().x - countWidth),
			ImGui::GetStyleColorVec4(dropped ? ImGuiCol_TextDisabled : ImGuiCol_Text));
		if (merged) {
			ImGui::SameLine();
			Util::Text::Secondary("%s", countLabel.c_str());
			Util::AddTooltip(row.destinationNames.c_str());
		}

		ImGui::TableNextColumn();
		if (row.previous) {
			Util::TextUnformattedDisabled(row.previous->c_str());
			ImGui::SameLine();
			DrawArrow();
			ImGui::SameLine();
		}
		if (dropped) {
			Util::TextUnformattedDisabled(row.value.c_str());
			Util::AddTooltip(tooltip);
		} else {
			ImGui::TextUnformatted(row.value.c_str());
		}
	}

	auto ReviewFeatureSections(const CopySummary& summary)
	{
		return summary.details | std::views::chunk_by([](const DetailRow& lhs, const DetailRow& rhs) {
			return lhs.featureShortName == rhs.featureShortName;
		});
	}

	/** @brief The chip-filtered rows under a heading per feature. */
	void DrawDetails(const CopySummary& summary, size_t destinationCount, float tableHeight)
	{
		if (destinationCount == 0) {
			BrowserUI::EmptyState(T(TKEY("scene_copy_pick"), "Pick a context to copy."),
				T(TKEY("scene_copy_pick_hint"), "Every setting it would write shows here first."));
			return;
		}
		if (!ImGui::BeginTable("##changes", 2, kDetailsTableFlags, ImVec2(0.0f, tableHeight)))
			return;
		ImGui::TableSetupColumn(T(TKEY("scene_page_copy_column_setting"), "Setting"), ImGuiTableColumnFlags_WidthStretch, kReviewSettingColumnWeight);
		ImGui::TableSetupColumn(T(TKEY("scene_page_copy_column_change"), "Change"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();

		const auto shown = [](const DetailRow& row) {
			return !session.detailsFilter || row.outcome == *session.detailsFilter;
		};
		for (const auto section : ReviewFeatureSections(summary)) {
			const auto& head = section.front();
			if (std::ranges::none_of(section, shown))
				continue;
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::SeparatorText(head.feature.c_str());
			for (const auto& row : section | std::views::filter(shown))
				DrawDetailRow(row, destinationCount > 1);
		}
		ImGui::EndTable();
	}

	/** @brief Outcome counts followed by their settings. */
	void DrawSummary(const CopySummary& summary, size_t destinationCount, float tableHeight)
	{
		const bool filterable = std::ranges::count_if(summary.counts, [](size_t count) { return count != 0; }) > 1;
		// A filter whose rows went away would leave the table empty with nothing to click to clear it.
		if (session.detailsFilter && (!filterable || summary.Count(*session.detailsFilter) == 0))
			session.detailsFilter.reset();
		bool first = true;
		for (const auto outcome : kOutcomes) {
			const auto count = summary.Count(outcome);
			if (count == 0)
				continue;
			const auto label = FormatCount(GetOutcomeCountFormat(outcome), count);
			if (!first)
				Util::SameLineIfFits(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label.c_str()).x);
			DrawOutcomeCount(summary, outcome, label.c_str(), filterable);
			first = false;
		}
		DrawDetails(summary, destinationCount, tableHeight);
	}

	/** @brief The guide at the left; Copy and Overwrite, each with the count it would write, then Cancel at the right.
	 *  @return The policy to run, if the user chose one. */
	std::optional<CopyConflictPolicy> DrawFooter(const CopySummary& summary)
	{
		ImGui::AlignTextToFramePadding();
		Util::HelpMarker(T(TKEY("scene_copy_guide"), "Both actions write to User Settings. Each setting takes its value from the first checked source with a selected, compatible value. Copy New keeps existing values. Copy and Replace updates them."));

		std::optional<CopyConflictPolicy> decision;
		const auto copyCount = summary.Count(CopyOutcome::Copy);
		const auto alreadySetCount = summary.Count(CopyOutcome::AlreadySet);
		const bool canCopy = copyCount != 0;
		const auto copyLabel = FormatCount(T(TKEY("scene_copy_copy_count"), "Copy New ({})"), copyCount) + "###copy";
		const auto overwriteLabel =
			FormatCount(T(TKEY("scene_copy_overwrite_count"), "Copy and Replace ({})"), copyCount + alreadySetCount) + "###overwrite";
		const char* cancelLabel = T(TKEY("cancel"), "Cancel");
		const auto& style = ImGui::GetStyle();
		const auto buttonWidth = [&](const char* label) {
			return ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2.0f;
		};
		const float copyWidth = buttonWidth(copyLabel.c_str());
		const float overwriteWidth = buttonWidth(overwriteLabel.c_str());
		const float cancelWidth = buttonWidth(cancelLabel);
		const float width = copyWidth + overwriteWidth + cancelWidth + style.ItemSpacing.x * 2.0f;
		BrowserUI::SameLineIfFits(copyWidth);
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));

		ImGui::BeginDisabled(!canCopy);
		if (Util::Button(copyLabel.c_str()))
			decision = CopyConflictPolicy::SkipExisting;
		ImGui::EndDisabled();
		Util::AddTooltip(T(TKEY("scene_copy_new_tooltip"), "Copies settings that are missing at the destination."), Util::kTooltipWhenDisabled);

		BrowserUI::SameLineIfFits(overwriteWidth);
		ImGui::BeginDisabled(alreadySetCount == 0);
		if (Util::Button(overwriteLabel.c_str()))
			decision = CopyConflictPolicy::OverwriteExisting;
		ImGui::EndDisabled();
		Util::AddTooltip(T(TKEY("scene_copy_overwrite_tooltip"),
							 "Also replaces the values already set at the destination."),
			Util::kTooltipWhenDisabled);

		BrowserUI::SameLineIfFits(cancelWidth);
		if (Util::Button(cancelLabel)) {
			ImGui::CloseCurrentPopup();
			return std::nullopt;
		}

		return decision;
	}

	bool DrawCopySettingChecks(const SourceSettings& settings,
		std::set<SettingIdentity>& excluded, std::string& query, bool chooseSource = false)
	{
		Util::SearchField("##CopySettingSearch", query, T("ui.search", "Search..."), -FLT_MIN, true);
		const auto count = std::ranges::count_if(settings.rows, [&](const auto& row) { return row.compatible && !excluded.contains(row.setting); });
		const auto action = DrawSelectButtons(!settings.rows.empty(), count);
		bool changed = action.has_value();
		if (action) {
			for (const auto& row : settings.rows) {
				if (!row.compatible)
					continue;
				if (*action)
					excluded.erase(row.setting);
				else
					excluded.insert(row.setting);
			}
		}
		const float height = PickerHeight();
		if (!ImGui::BeginTable("##CopySourceSettings", 2, kDetailsTableFlags, ImVec2(0.0f, height)))
			return changed;
		ImGui::TableSetupColumn(T("feature.scene_manager.column.setting", "Setting"), ImGuiTableColumnFlags_WidthStretch, kReviewSettingColumnWeight);
		ImGui::TableSetupColumn(T("feature.scene_manager.column.value", "Value"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();
		if (settings.rows.empty()) {
			ImGui::TableNextColumn();
			Util::Text::WrappedDisabled("%s", chooseSource ? T(TKEY("scene_copy_source_prompt"), "Choose a source scene...") : T("feature.scene_manager.copy.no_sources", "No sources match this filter."));
		}
		for (size_t index = 0; index < settings.rows.size(); ++index) {
			const auto& setting = settings.rows[index];
			const auto label = !embedded && filters.direction == CopyDirection::To && !session.featureShortName.empty() ? setting.displayName : std::format("{} / {}", SceneSettingsManager::GetFeatureDisplayName(setting.setting.featureShortName), setting.displayName);
			if (!Util::StringMatchesSearch(label, query))
				continue;
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::PushID(static_cast<int>(index));
			const Util::DisableGuard disabled(!setting.compatible);
			bool checked = setting.compatible && !excluded.contains(setting.setting);
			const bool toggled = ImGui::Checkbox("##include", &checked);
			ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
			BrowserUI::EllipsizedText(label.c_str(), 0.0f, ImGui::GetStyleColorVec4(ImGuiCol_Text));
			const bool labelClicked = ImGui::IsItemClicked();
			if (!setting.compatible)
				Util::AddTooltip(setting.rejection == CopyRejection::None ? T(TKEY("scene_copy_unavailable"), "This setting cannot be copied to this destination.") : GetRejectionText(setting.rejection), Util::kTooltipWhenDisabled);
			if (labelClicked)
				checked = !checked;
			if (setting.compatible && (toggled || labelClicked)) {
				if (checked)
					excluded.erase(setting.setting);
				else
					excluded.insert(setting.setting);
				changed = true;
			}
			ImGui::PopID();
			ImGui::TableNextColumn();
			ImGui::AlignTextToFramePadding();
			if (setting.conflicts) {
				DrawOutcomeGlyph(GetOutcomeIcon(CopyOutcome::AlreadySet), ImGui::GetFrameHeight());
				Util::AddTooltip(GetDetailTooltip(CopyOutcome::AlreadySet));
			}
			const auto it = settings.periodValues.find(setting.setting);
			BrowserUI::EllipsizedText(it == settings.periodValues.end() ? GetSourceValue(setting).c_str() : it->second.c_str(),
				0.0f, ImGui::GetStyleColorVec4(ImGuiCol_Text));
		}
		ImGui::EndTable();
		return changed;
	}

	const char* GetSourceLayerLabel(EntrySource layer)
	{
		return layer == EntrySource::User ? T("feature.scene_manager.section.user_settings", "User Settings") :
		                                    T("feature.scene_manager.section.overwrite_files", "Preset Settings");
	}

	bool DrawSourceLayer(EntrySource& source)
	{
		const char* layers[] = { GetSourceLayerLabel(EntrySource::User), GetSourceLayerLabel(EntrySource::Overwrite) };
		const int current = source == EntrySource::User ? 0 : 1;
		int layer = current;
		const bool changed = Util::SegmentedControl("##SourceLayer", layers, IM_ARRAYSIZE(layers), layer);
		Util::AddTooltip(T(TKEY("scene_copy_settings_source"), "Settings source"));
		if (!changed || layer == current)
			return false;
		source = layer == 0 ? EntrySource::User : EntrySource::Overwrite;
		return true;
	}

	SourcePicker::Picks& GetPicks(SourcePicker& picker, const SceneContextId& source, std::uint64_t revision)
	{
		auto& picks = picker.picks[{ picker.layer, source }];
		picks.settings.Get(revision, [&] {
			auto settings = GetSourceSettings(source, picker.layer, picks.allSourcePeriods);
			if (&picker == &session.incoming) {
				const auto candidates = SceneSettingsManager::GetSingleton()->GetCopyCandidates(source, session.page, {}, std::nullopt, picker.layer);
				for (auto& row : settings.rows) {
					const auto it = std::ranges::find(candidates, row.setting, &CopyCandidate::setting);
					if (it == candidates.end() || it->removes)
						row.compatible = false;
					else
						row = *it;
				}
			} else if (&picker == &session.outgoing && !embedded && !session.featureShortName.empty()) {
				std::erase_if(settings.rows, [](const auto& row) {
					return row.setting.featureShortName != session.featureShortName || (session.pageScope && !session.pageScope->contains(row.setting));
				});
			}
			return settings;
		});
		return picks;
	}

	void CheckSource(SourcePicker& picker, const SceneContextId& context, bool check, std::uint64_t revision)
	{
		auto& ordered = picker.checked[picker.layer];
		auto& focus = picker.focus[picker.layer];
		if (check) {
			if (!std::ranges::contains(ordered, context))
				ordered.push_back(context);
			GetPicks(picker, context, revision);
			focus = context;
		} else {
			std::erase(ordered, context);
			if (focus == context)
				focus = ordered.empty() ? std::nullopt : std::optional{ ordered.back() };
		}
	}

	bool DrawSourceSceneList(SourcePicker& picker, const std::vector<CopySource>& sources, std::optional<SceneContextType> type, std::uint64_t revision)
	{
		Util::SearchField("##CopySceneSearch", picker.sceneSearch, T("ui.search", "Search..."), -FLT_MIN, true);
		auto& checked = picker.checked[picker.layer];
		const auto matches = [&](const CopySource& source) {
			return (!type || source.context.type == type) && Util::StringMatchesSearch(source.displayName, picker.sceneSearch);
		};
		bool changed = false;
		const auto action = DrawSelectButtons(std::ranges::any_of(sources, matches), checked.size());
		if (action) {
			auto first = picker.focus[picker.layer];
			for (const auto& row : sources | std::views::filter(matches)) {
				CheckSource(picker, row.context, *action, revision);
				if (!first)
					first = row.context;
			}
			if (*action && first)
				picker.focus[picker.layer] = first;
			changed = true;
		}
		if (!ImGui::BeginTable("##SourceScenes", 1, kDetailsTableFlags, ImVec2(0.0f, PickerHeight())))
			return changed;
		ImGui::TableSetupColumn(T("menu.features.filter_label_scene", "Scene"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupScrollFreeze(0, 1);
		ImGui::TableHeadersRow();
		bool any = false;
		for (const auto& row : sources | std::views::filter(matches)) {
			any = true;
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::PushID(static_cast<int>(&row - sources.data()));
			bool included = std::ranges::contains(checked, row.context);
			if (picker.focus[picker.layer] == row.context)
				ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImGuiCol_Header));
			if (ImGui::Checkbox("##include", &included)) {
				CheckSource(picker, row.context, included, revision);
				changed = true;
			}
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			const auto label = std::vformat(T("feature.scene_manager.copy.source_count", "{0} ({1})"), std::make_format_args(row.displayName, row.settingCount));
			SceneSettingsUI::DrawScenePickerName(label.c_str(), row.current, &row.context);
			if (ImGui::IsItemClicked()) {
				CheckSource(picker, row.context, true, revision);
				changed = true;
			}
			ImGui::PopID();
		}
		if (!any) {
			ImGui::TableNextColumn();
			Util::Text::WrappedDisabled("%s", sources.empty() ? T("menu.presets.export_scenes_none", "No saved scene settings are available from this source.") : T("feature.scene_manager.copy.no_sources", "No sources match this filter."));
		}
		ImGui::EndTable();
		return changed;
	}

	bool DrawPickedSettings(SourcePicker& picker, std::uint64_t revision, bool allowPeriods)
	{
		auto& focus = picker.focus[picker.layer];
		if (!focus) {
			std::set<SettingIdentity> empty;
			DrawCopySettingChecks({}, empty, picker.search, true);
			return false;
		}
		auto& picks = GetPicks(picker, *focus, revision);
		bool changed = false;
		if (allowPeriods && focus->period != TimeOfDayPeriod::Count && DrawAllSourcePeriods(picks.allSourcePeriods)) {
			picks.settings = {};
			GetPicks(picker, *focus, revision);
			changed = true;
		}
		return DrawCopySettingChecks(picks.settings.value, picks.excluded, picker.search) || changed;
	}

	bool DrawSourcePicker(SourcePicker& picker, const std::vector<CopySource>& sources, std::optional<SceneContextType> type,
		std::uint64_t revision)
	{
		if (!BeginPickerLayout("##CopySourcesLayout", T(TKEY("scene_copy_source"), "Source scene"), T(TKEY("scene_copy_source_settings"), "Settings to include"), 1.0f, kReviewSettingColumnWeight))
			return false;
		bool changed = DrawSourceSceneList(picker, sources, type, revision);
		ImGui::TableNextColumn();
		changed |= DrawPickedSettings(picker, revision, embedded);
		ImGui::EndTable();
		return changed;
	}

	std::vector<SourceChoice> CheckedSources(SourcePicker& picker, std::uint64_t revision)
	{
		std::vector<SourceChoice> choices;
		for (const auto& context : picker.checked[picker.layer]) {
			const auto& picks = GetPicks(picker, context, revision);
			std::set<SettingIdentity> selected;
			for (const auto& row : picks.settings.value.rows)
				if (row.compatible && !picks.excluded.contains(row.setting))
					selected.insert(row.setting);
			if (!selected.empty())
				choices.push_back({ context, std::move(selected), picks.allSourcePeriods });
		}
		return choices;
	}

	SceneList GetDestinationScenes(const std::vector<SourceChoice>& choices, EntrySource layer)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		SceneList list;
		std::set<SceneContextId> seen;
		std::vector<CopySource> contexts;
		for (const auto& choice : choices) {
			for (auto& target : manager->GetCopyDestinations(choice.context, {}, layer, choice.settings, choice.allSourcePeriods, true)) {
				if (seen.insert(target.context).second)
					contexts.push_back(std::move(target));
			}
		}
		list.rows = BuildRows(contexts);
		std::ranges::stable_sort(list.rows, std::greater{}, [](const SceneRow& row) { return std::pair{ row.current, row.sets.front().authored }; });
		return list;
	}

	std::vector<PreparedCopy> PrepareSelection(SourcePicker& picker, std::uint64_t revision, bool ownScenes = false)
	{
		std::vector<CopyRequest> requests;
		for (const auto& choice : CheckedSources(picker, revision)) {
			const auto add = [&](const SceneContextId& target) {
				requests.push_back({ choice.context, target, choice.settings, choice.allSourcePeriods, !ownScenes && filters.direction == CopyDirection::To });
			};
			if (ownScenes) {
				auto target = choice.context;
				if (choice.allSourcePeriods) {
					for (const auto period : SceneSettingsManager::kPeriods) {
						target.period = period;
						add(target);
					}
				} else {
					add(target);
				}
			} else if (filters.direction == CopyDirection::From) {
				add(session.page);
			} else {
				for (const auto& [scene, periods] : session.destinations) {
					auto target = scene;
					for (const auto period : periods) {
						target.period = period;
						add(target);
					}
				}
			}
		}
		return SceneSettingsManager::GetSingleton()->PrepareCopyBatch(requests, picker.layer);
	}

	void DrawContents()
	{
		if (EditorWindow::ClosePopupOnEscape())
			return;
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto revision = manager->GetEntryPresentationRevision();
		if (!embedded) {
			const char* labels[] = { T(TKEY("scene_copy_out"), "Copy to Other Scenes"), T(TKEY("scene_copy_in"), "Copy into This Scene") };
			int direction = filters.direction == CopyDirection::To ? 0 : 1;
			if (Util::SegmentedControl("##CopyDirection", labels, IM_ARRAYSIZE(labels), direction)) {
				filters.direction = direction == 0 ? CopyDirection::To : CopyDirection::From;
				InvalidateScenes();
			}
			if (DrawSourceLayer(session.sourceLayer))
				InvalidateScenes();
		}
		const bool incoming = filters.direction == CopyDirection::From;
		auto& picker = embedded ? static_cast<SourcePicker&>(standalone) : incoming ? session.incoming :
		                                                                              session.outgoing;
		if (!embedded) {
			picker.layer = session.sourceLayer;
			if (!incoming && picker.checked[picker.layer].empty())
				CheckSource(picker, session.page, true, revision);
		}
		auto& type = incoming ? filters.type : session.destinationType;
		const auto previousType = type;
		DrawSceneFilter("##SceneType", type, kContextTypes, GetContextTypeLabel);
		if (previousType != type)
			session.destinationMatches = {};
		DrawSceneCaption(incoming ? T(TKEY("scene_copy_to"), "To") : T(TKEY("scene_copy_from"), "From"), session.pageName);
		if (incoming) {
			const auto& list = session.scenes.Get(revision, [&] {
				SceneList scenes;
				scenes.sources = manager->GetCopySources(std::nullopt, {}, picker.layer);
				return scenes;
			});
			if (DrawSourcePicker(picker, list.sources, type, revision))
				InvalidateCopy();
		} else if (BeginPickerLayout("##CopyDestinationsLayout", T(TKEY("scene_copy_source_settings"), "Settings to include"), T(TKEY("scene_copy_destinations"), "Destination scenes"), 1.0f, 1.0f)) {
			if (embedded && picker.checked[picker.layer].size() > 1) {
				auto& focus = picker.focus[picker.layer];
				if (Util::BeginSearchableCombo("##CheckedSource", focus ? manager->GetSceneContextDisplayName(*focus).c_str() : "")) {
					for (const auto& context : picker.checked[picker.layer]) {
						const auto name = manager->GetSceneContextDisplayName(context);
						if (Util::SearchableComboMatches(name) && Util::RoundedSelectable(name.c_str(), focus == context))
							focus = context;
					}
					Util::EndSearchableCombo();
				}
			}
			if (DrawPickedSettings(picker, revision, true))
				InvalidateScenes();
			ImGui::TableNextColumn();
			const auto& list = session.scenes.Get(revision, [&] {
				session.destinationMatches = {};
				InvalidateCopy();
				auto result = GetDestinationScenes(CheckedSources(picker, revision), picker.layer);
				for (auto& [scene, periods] : session.destinations) {
					const auto row = std::ranges::find(result.rows, scene, &SceneRow::scene);
					std::erase_if(periods, [&](auto period) { return row == result.rows.end() || !std::ranges::contains(row->sets, period, [](const auto& set) { return set.context.period; }); });
				}
				std::erase_if(session.destinations, [](const auto& entry) { return entry.second.empty(); });
				return result;
			});
			const auto& checked = picker.checked[picker.layer];
			const bool allPeriods = !checked.empty() && std::ranges::all_of(checked, [&](const auto& context) { return picker.picks.at({ picker.layer, context }).allSourcePeriods; });
			if (DrawDestinationPickers(list, revision, allPeriods))
				InvalidateCopy();
			ImGui::EndTable();
		}
		const auto& copies = session.prepared.Get(revision, [&] { return PrepareSelection(picker, revision); });
		const auto& summary = session.summary.Get(revision, [&] { return BuildSummary(copies); });
		const bool showPreview = ImGui::CollapsingHeader(T(TKEY("scene_copy_preview"), "Copy preview"));
		if (showPreview) {
			const float available = ImGui::GetMainViewport()->WorkSize.y - ImGui::GetCursorPosY() - 3.0f * ImGui::GetFrameHeightWithSpacing();
			DrawSummary(summary, copies.size(), std::clamp(available, ImGui::GetFrameHeightWithSpacing() * 2, PickerHeight()));
		}
		ImGui::Separator();
		if (const auto decision = DrawFooter(summary); decision && RunCopy(copies, *decision))
			ImGui::CloseCurrentPopup();
	}

	void DrawStandaloneSource()
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		if (DrawSourceLayer(standalone.layer))
			standalone.sources = {};
		const auto revision = manager->GetEntryPresentationRevision();
		const auto& sources = standalone.sources.Get(revision, [&] { return manager->GetCopySources(std::nullopt, {}, standalone.layer); });
		DrawSceneFilter("##SourceType", standalone.sourceType, kContextTypes, GetContextTypeLabel);
		DrawSourcePicker(standalone, sources, standalone.sourceType, revision);
		const auto& checked = standalone.checked[standalone.layer];
		const bool any = std::ranges::any_of(checked, [&](const auto& context) {
			const auto& picks = GetPicks(standalone, context, revision);
			return std::ranges::any_of(picks.settings.value.rows, [&](const auto& row) { return row.compatible && !picks.excluded.contains(row.setting); });
		});
		const Util::DisableGuard disabled(!any || manager->HasPendingContextEdit());
		const bool fromPreset = standalone.layer == EntrySource::Overwrite;
		const auto* destinationLabel = fromPreset ? T(TKEY("scene_copy_out"), "Copy to Other Scenes") :
		                                            T("feature.scene_manager.copy.copy_selected", "Copy Selected Settings");
		if (fromPreset) {
			const auto* copyLabel = T("menu.presets.copy_to_user", "Copy to User Settings");
			if (Util::Button(copyLabel)) {
				const auto copies = PrepareSelection(standalone, revision, true);
				const bool hasConflicts = std::ranges::any_of(copies, [](const auto& copy) { return std::ranges::any_of(copy.candidates, &CopyCandidate::conflicts); });
				if (hasConflicts) {
					standalone.confirmUserCopy = { copyLabel, T("menu.presets.copy_conflict_prompt", "Replace existing User Settings or skip them?"),
						T("menu.presets.copy_skip_existing", "Skip Existing"), T("ui.cancel", "Cancel") };
					standalone.confirmUserCopy.alternateLabel = T("menu.presets.copy_replace_existing", "Replace Existing");
					standalone.confirmUserCopy.focus = Util::ConfirmationPopup::Focus::Cancel;
					standalone.confirmUserCopy.Request();
				} else {
					RunCopy(copies, CopyConflictPolicy::SkipExisting);
				}
			}
			BrowserUI::SameLineIfFits(ImGui::CalcTextSize(destinationLabel).x + 2.0f * ImGui::GetStyle().FramePadding.x);
		}
		if (Util::Button(destinationLabel) && !checked.empty()) {
			filters.direction = CopyDirection::To;
			session = { .page = checked.front(), .pageName = checked.size() == 1 ? manager->GetSceneContextDisplayName(checked.front()) : FormatCount(T(TKEY("scene_copy_selected"), "{} selected"), checked.size()) };
			standalone.destinations.Request();
		}
	}

}

void SceneCopyModal::Open(const SceneContextId& page, std::string_view featureShortName, SceneSettingsManager::SettingSelection selection)
{
	if (!featureShortName.empty())
		filters.direction = CopyDirection::To;
	session = { .page = page,
		.featureShortName = std::string(featureShortName),
		.pageScope = std::move(selection),
		.pageName = SceneSettingsManager::GetSingleton()->GetSceneContextDisplayName(page) };
	if (!featureShortName.empty()) {
		auto* feature = Feature::FindFeatureByShortName(session.featureShortName);
		session.featureName = feature ? feature->GetDisplayName() : session.featureShortName;
		if (GetPicks(session.outgoing, page, SceneSettingsManager::GetSingleton()->GetEntryPresentationRevision()).settings.value.rows.empty())
			session.sourceLayer = EntrySource::Overwrite;
	}
	session.modal.Request();
}

void SceneCopyModal::PrepareEmbedded()
{
	standalone = {};
}

void SceneCopyModal::DrawEmbedded()
{
	ImGui::PushID("SceneManagerCopy");
	embedded = true;
	DrawStandaloneSource();
	const auto title = std::format("{}###SceneCopyDestinations", T(TKEY("scene_page_copy_title"), "Copy settings"));
	standalone.destinations.Draw(title.c_str(),
		std::min(ImGui::GetFontSize() * kModalWidthEm, ImGui::GetMainViewport()->WorkSize.x * kMaxViewportWidthShare), DrawContents);
	const auto decision = standalone.confirmUserCopy.DrawChoice();
	if (decision == Util::ConfirmationPopup::Choice::Confirm)
		RunCopy(PrepareSelection(standalone, SceneSettingsManager::GetSingleton()->GetEntryPresentationRevision(), true), CopyConflictPolicy::SkipExisting);
	else if (decision == Util::ConfirmationPopup::Choice::Alternate)
		RunCopy(PrepareSelection(standalone, SceneSettingsManager::GetSingleton()->GetEntryPresentationRevision(), true), CopyConflictPolicy::OverwriteExisting);
	embedded = false;
	ImGui::PopID();
}

void SceneCopyModal::Draw(const SceneContextId& page, std::string_view featureShortName)
{
	if (!session.modal.IsActive() || session.page != page || session.featureShortName != featureShortName)
		return;
	const auto label = filters.direction == CopyDirection::From || session.featureShortName.empty() ? std::string(T(TKEY("scene_page_copy_title"), "Copy settings")) :
	                                                                                                  I18n::GetSingleton()->Format(TKEY("scene_feature_copy_title"), { { "feature", session.featureName } }, "Copy {feature} settings");
	const auto title = std::format("{}{}", label, kPopupId);
	session.modal.Draw(title.c_str(),
		std::min(ImGui::GetFontSize() * kModalWidthEm, ImGui::GetMainViewport()->WorkSize.x * kMaxViewportWidthShare),
		DrawContents);
}

bool SceneCopyModal::HasSources()
{
	auto* manager = SceneSettingsManager::GetSingleton();
	return sourceCheck.Get(manager->GetEntryPresentationRevision(), [&] {
		return !manager->GetCopySources(std::nullopt, {}, EntrySource::User).empty() || !manager->GetCopySources(std::nullopt, {}, EntrySource::Overwrite).empty();
	});
}

#undef I18N_KEY_PREFIX
