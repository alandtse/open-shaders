#include "Menu/IssuesPageRenderer.h"

#include <imgui.h>

#include <algorithm>
#include <format>
#include <functional>
#include <ranges>
#include <string>
#include <vector>

#include "CSEditor/Browser/BrowserWidgets.h"
#include "Feature.h"
#include "FeatureConstraints.h"
#include "FeatureIssues.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Integrity.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Presets/PresetProvider.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "Util.h"

namespace
{
	using ConstraintList = std::vector<std::pair<FeatureConstraints::SettingId, FeatureConstraints::ConstraintResult>>;

	/** @brief The active constraints, recomputed at most every ISSUES_REFRESH_SECONDS: the nav entry asks every frame. */
	const ConstraintList& GetActiveConstraints()
	{
		static ConstraintList constraints;
		static double refreshedAt = -1.0;
		const double now = ImGui::GetTime();
		if (refreshedAt < 0.0 || now - refreshedAt >= ThemeManager::Constants::ISSUES_REFRESH_SECONDS) {
			constraints = FeatureConstraints::GetAllActiveConstraints();
			refreshedAt = now;
		}
		return constraints;
	}

	struct ConstraintRow
	{
		std::string setting;
		std::string forcedTo;
		std::string constrainedBy;
		std::string firstSourceShortName;  // For "navigate to feature" on click
		std::string tooltip;
		std::string handBackShortName;  // Feature the row's button hands back; empty for no button
	};

	/** @brief One row per loaded feature whose settings another feature controls as a whole. */
	void AppendSettingsLockRows(std::vector<ConstraintRow>& rows)
	{
		for (auto* feature : Feature::GetFeatureList()) {
			if (!feature->loaded || !feature->IsInMenu() || feature->IsHiddenUnreleased())
				continue;
			const auto shortName = feature->GetShortName();
			const auto lock = Feature::FindSettingsLock(shortName);
			if (!lock)
				continue;
			const auto* provider = UnifiedPresetCatalog::FindHandoffProvider(shortName);
			rows.push_back({ .setting = feature->GetDisplayName(),
				.forcedTo = T("menu.home.constraint_all_settings", "All settings locked"),
				.constrainedBy = lock.owner->GetDisplayName(),
				.firstSourceShortName = lock.owner->GetShortName(),
				.tooltip = lock.reason,
				.handBackShortName = provider && !provider->IsFeatureHandedOff(shortName) ? shortName : std::string() });
		}
	}

	std::vector<ConstraintRow> BuildConstraintRows(const ConstraintList& constraints)
	{
		std::vector<ConstraintRow> rows;
		rows.reserve(constraints.size());
		for (const auto& [settingId, result] : constraints) {
			ConstraintRow row;
			row.setting = std::format("{}.{}", settingId.featureShortName, settingId.settingPath);
			row.forcedTo = FeatureConstraints::FormatConstraintValue(result.forcedValue);
			row.constrainedBy = result.sources | std::views::transform([](const auto& source) -> const std::string& { return source.featureName; }) | std::views::join_with(std::string_view(", ")) | std::ranges::to<std::string>();
			if (!result.sources.empty())
				row.firstSourceShortName = result.sources[0].featureShortName;
			for (const auto& src : result.sources) {
				if (!row.tooltip.empty())
					row.tooltip += "\n";
				row.tooltip += std::format("{}: {}", src.featureName, src.reason);
				if (src.recommendDisableAtBoot)
					row.tooltip += std::string("\n") + T("menu.home.consider_disabling_at_boot", "Consider disabling at boot.");
			}
			rows.push_back(std::move(row));
		}
		AppendSettingsLockRows(rows);
		return rows;
	}

	/** @brief The constraints table; each "Constrained By" cell opens the first source feature. */
	void RenderConstraintsTable(std::vector<ConstraintRow>& rows)
	{
		ImGui::TextWrapped("%s", T("menu.home.constraints_desc", "Some settings are constrained by other features. Hover over rows for details."));
		ImGui::Spacing();

		std::vector<std::string> headers = { T("menu.home.constraint_header_setting", "Setting"),
			T("menu.home.constraint_header_forced_to", "Forced To"),
			T("menu.home.constraint_header_constrained_by", "Constrained By") };

		std::vector<std::function<bool(const ConstraintRow&, const ConstraintRow&, bool)>> customSorts = {
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.setting, b.setting, asc); },
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.forcedTo, b.forcedTo, asc); },
			[](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.constrainedBy, b.constrainedBy, asc); }
		};
		if (std::ranges::any_of(rows, [](const auto& row) { return !row.handBackShortName.empty(); })) {
			headers.emplace_back("##HandBack");
			customSorts.emplace_back([](const ConstraintRow& a, const ConstraintRow& b, bool asc) { return Util::StringSortComparator(a.handBackShortName, b.handBackShortName, asc); });
		}

		// Applied after the table, so the rows stay consistent for this frame.
		std::string handBack;
		auto cellRender = [&handBack](int rowIdx, int colIdx, const ConstraintRow& row) {
			if (colIdx == 0) {
				Util::RenderTableCell(row.setting, "", "", nullptr, ImVec4(1, 1, 1, 1), true, Util::Colors::GetWarning());
			} else if (colIdx == 1) {
				Util::RenderTableCell(row.forcedTo, "", "", nullptr, ImVec4(1, 1, 1, 1), true);
			} else if (colIdx == 2) {
				if (!row.firstSourceShortName.empty()) {
					if (Util::Selectable(std::format("{}##nav{}", row.constrainedBy, rowIdx).c_str()))
						globals::menu->SelectFeatureMenu(row.firstSourceShortName);
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("%s", I18n::GetSingleton()->Format("menu.home.click_to_navigate",
																  { { "feature", row.constrainedBy } },
																  "Click to navigate to {feature}")
											  .c_str());
						if (!row.tooltip.empty()) {
							ImGui::Separator();
							ImGui::Text("%s", row.tooltip.c_str());
						}
					}
				} else {
					Util::RenderTableCell(row.constrainedBy, "", row.tooltip, nullptr, ImVec4(1, 1, 1, 1), true);
				}
			} else if (!row.handBackShortName.empty()) {
				ImGui::PushID(row.handBackShortName.c_str());
				if (ImGui::SmallButton(T("cs_editor.e11_handoff", "Control with {brand}")))
					handBack = row.handBackShortName;
				ImGui::PopID();
			}
		};

		Util::ShowSortedStringTableCustom<ConstraintRow>(
			"ConstraintsTable",
			headers,
			rows,
			0,     // sortColumn
			true,  // ascending
			customSorts,
			cellRender);
		if (!handBack.empty())
			UnifiedPresetCatalog::GetSingleton().SetSceneControl(handBack, true);
	}
}

namespace IssuesPageRenderer
{
	size_t GetFeatureIssueCount()
	{
		return FeatureIssues::GetFeatureIssues().size();
	}

	size_t GetPresetNoticeCount()
	{
		return FeatureIssues::GetPresetNoticeCount();
	}

	size_t GetIndicatorCount()
	{
		return GetFeatureIssueCount() + GetPresetNoticeCount();
	}

	ImVec4 GetIndicatorColor()
	{
		return GetFeatureIssueCount() > 0 ? Util::Colors::GetError() : Util::Colors::GetWarning();
	}

	size_t GetConstraintCount()
	{
		return GetActiveConstraints().size();
	}

	size_t GetIntegrityIssueCount()
	{
		const auto* report = Integrity::GetReport();
		return report ? report->IssueCount() : 0;
	}

	size_t GetIssueCount()
	{
		return GetIndicatorCount() + GetConstraintCount() + GetIntegrityIssueCount();
	}

	bool HasIssues()
	{
		return GetIssueCount() > 0;
	}

	bool RenderConstraintsSection()
	{
		auto rows = BuildConstraintRows(GetActiveConstraints());
		if (rows.empty())
			return false;
		BrowserUI::SectionLabel(T("menu.home.active_constraints", "Active Setting Constraints"));
		RenderConstraintsTable(rows);
		return true;
	}
}
