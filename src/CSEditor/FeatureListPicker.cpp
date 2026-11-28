#include "FeatureListPicker.h"

#include <algorithm>
#include <format>
#include <imgui_internal.h>
#include <ranges>
#include <vector>

#include "Browser/BrowserWidgets.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "Globals.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/Fonts.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/ThemeManager.h"
#include "State.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"
#include "Utils/UISurface.h"

namespace
{
	using Options = FeatureListPicker::Options;

	bool IsPinned(const Options& options, const Feature* feature)
	{
		return std::ranges::find(options.pinned, feature) != options.pinned.end();
	}

	bool MatchesSearch(const Options& options, Feature* feature)
	{
		return !options.search || Util::FeatureMatchesSearch(feature, *options.search);
	}
}

namespace FeatureListPicker
{
	/** @brief Name tinted by boot state, with the marker dot painted just past it. */
	bool DrawRow(Feature* feature, bool isSelected, const Options& options)
	{
		const auto shortName = feature->GetShortName();
		const auto name = feature->GetDisplayName();
		const auto& palette = globals::menu->GetSettings().Theme.StatusPalette;
		ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
		if (globals::state->IsFeatureDisabled(shortName))
			color = palette.Disable;
		else if (!feature->loaded)
			color = feature->installed ? palette.RestartNeeded : palette.Disable;

		const bool pinned = IsPinned(options, feature);
		const auto& style = ImGui::GetStyle();
		auto* drawList = ImGui::GetWindowDrawList();

		const bool clicked = Util::Selectable(std::format("##{}", shortName).c_str(), isSelected);

		ImVec2 rowMin, rowMax;
		BrowserUI::InsetRowRect(rowMin, rowMax);

		const ImVec4 accent = Util::Colors::GetAccent();
		const float barWidth = Util::Surface::ListHighlightBarWidth();
		const float edgeInset = Util::Surface::ListHighlightTextInset() + style.ItemInnerSpacing.x;
		float textMaxX = rowMax.x - edgeInset;
		if (pinned) {
			const float tintAlpha = isSelected ? ThemeManager::Constants::CSE_PINNED_SELECTED_TINT_ALPHA : ThemeManager::Constants::CSE_PINNED_TINT_ALPHA;
			drawList->AddRectFilled(rowMin, rowMax, ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, tintAlpha)), style.FrameRounding);
			drawList->PushClipRect(rowMin, ImVec2(rowMin.x + barWidth, rowMax.y), true);
			drawList->AddRectFilled(rowMin, rowMax, ImGui::GetColorU32(accent), style.FrameRounding);
			drawList->PopClipRect();

			// Right-aligned so the name and its dot keep their place.
			const Icons::GlyphRef star = Icons::TI(ICON_TI_PIN);
			const ImVec2 starSize = Icons::CalcGlyphSize(star);
			const float starX = rowMax.x - starSize.x - edgeInset;
			Icons::DrawCenteredGlyph(drawList, ImVec2(starX, rowMin.y), ImVec2(starSize.x, rowMax.y - rowMin.y), star,
				ImGui::GetColorU32(accent));
			textMaxX = starX - style.ItemSpacing.x;
		}

		const float lineHeight = ImGui::GetTextLineHeight();
		const ImVec2 textPos(rowMin.x + edgeInset, rowMin.y + (rowMax.y - rowMin.y - lineHeight) * 0.5f);
		const ImVec2 nameSize = ImGui::CalcTextSize(name.c_str());
		ImGui::PushStyleColor(ImGuiCol_Text, color);
		ImGui::RenderTextEllipsis(drawList, textPos, ImVec2(textMaxX, textPos.y + nameSize.y), textMaxX, name.c_str(), nullptr, &nameSize);
		ImGui::PopStyleColor();
		if (nameSize.x > textMaxX - textPos.x && Util::Anim::IsListItemHovered(ImGuiHoveredFlags_DelayNormal))
			ImGui::SetTooltip("%s", name.c_str());

		const Marker marker = options.marker ? options.marker(*feature) : Marker::None;
		if (marker == Marker::None)
			return clicked;

		// Painted rather than laid out: the selectable spans the row, so a following item would sit past its edge.
		const float radius = lineHeight * ThemeManager::Constants::SCENE_INDICATOR_RADIUS_RATIO;
		const ImVec2 center(std::min(textPos.x + nameSize.x, textMaxX) + style.ItemSpacing.x + radius, (rowMin.y + rowMax.y) * 0.5f);
		Util::DrawIconCircle(center, radius, ImGui::GetColorU32(Util::Colors::GetInfo()), marker == Marker::Filled);

		if (options.markerTooltip && Util::Anim::IsListItemHovered() &&
			ImGui::IsMouseHoveringRect(ImVec2(center.x - lineHeight * 0.5f, center.y - lineHeight * 0.5f),
				ImVec2(center.x + lineHeight * 0.5f, center.y + lineHeight * 0.5f))) {
			if (const char* tooltip = options.markerTooltip(*feature, marker))
				ImGui::SetTooltip("%s", tooltip);
		}
		return clicked;
	}
}

void FeatureListPicker::Draw(std::span<Feature* const> features, std::string& selected, const Options& options)
{
	const auto drawRow = [&](Feature* feature) {
		const auto name = feature->GetShortName();
		if (DrawRow(feature, name == selected, options))
			selected = name;
	};
	if (options.search)
		Util::SearchField("##FeatureSearch", *options.search, T("ui.search_features", "Search Features..."), ImGui::GetContentRegionAvail().x, false);

	for (auto* feature : options.pinned) {
		if (feature && MatchesSearch(options, feature))
			drawRow(feature);
	}

	const auto listed = [&](Feature* feature) {
		return feature && !IsPinned(options, feature) && MatchesSearch(options, feature);
	};

	if (!options.categories) {
		for (auto* feature : features) {
			if (listed(feature))
				drawRow(feature);
		}
		return;
	}

	for (const auto category : FeatureCategories::kMenuOrder) {
		auto grouped = features | std::views::filter([&](Feature* feature) {
			return listed(feature) && feature->GetCategory() == category;
		}) | std::ranges::to<std::vector>();
		if (grouped.empty())
			continue;
		std::ranges::sort(grouped, {}, &Feature::GetDisplayName);

		const std::string categoryKey(category);
		auto& expanded = options.categories->try_emplace(categoryKey, true).first->second;
		{
			MenuFonts::FontRoleGuard fontGuard(Menu::FontRole::Heading);
			Util::DrawCategoryHeader(categoryKey.c_str(), FeatureListRenderer::TranslateCategory(category).c_str(), expanded, static_cast<int>(grouped.size()));
		}
		if (!expanded)
			continue;

		MenuFonts::FontRoleGuard fontGuard(Menu::FontRole::Subheading);
		for (auto* feature : grouped)
			drawRow(feature);
	}
}
