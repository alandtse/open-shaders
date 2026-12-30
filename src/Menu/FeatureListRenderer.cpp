#include "FeatureListRenderer.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <format>
#include <imgui.h>
#include <imgui_internal.h>
#include <ranges>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "CSEditor/Browser/BrowserWidgets.h"
#include "CSEditor/EditorWindow.h"
#include "CSEditor/SceneManager/SceneLayerHeader.h"
#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "CSEditor/SceneManager/SceneSettingsUI.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Feature.h"
#include "FeatureConstraints.h"
#include "FeatureIssues.h"
#include "Features/CSEditor.h"
#include "Fonts.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FlipImpactDisplay.h"
#include "Menu/HomePageRenderer.h"
#include "Menu/IconLoader.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/Icons/helpers/SceneActionIcons.h"
#include "Menu/Icons/helpers/SettingsActionIcons.h"
#include "Menu/MenuIcons.h"
#include "Menu/PerformanceRenderer.h"
#include "Menu/Presets/PresetExportPanel.h"
#include "Menu/PresetsPageRenderer.h"
#include "Menu/ProfilingRenderer.h"
#include "Menu/SettingReveal.h"
#include "Menu/SettingsPageRenderer.h"
#include "Menu/ThemeManager.h"
#include "State.h"
#include "Util.h"
#include "Utils/MathUtils.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

namespace
{
	constexpr char kUnloadedCategory[] = "Unloaded Features";

	std::string GetMenuId(const FeatureListRenderer::MenuFuncInfo& item)
	{
		if (const auto* feature = std::get_if<Feature*>(&item))
			return (*feature)->GetShortName();
		if (const auto* menu = std::get_if<FeatureListRenderer::BuiltInMenu>(&item))
			return menu->canonicalId;
		return {};
	}

	bool DrawNavRow(const FeatureListRenderer::BuiltInMenu& menu, bool selected, bool disabled, float width = 0.0f, bool compact = false)
	{
		using Constants = ThemeManager::Constants;
		const auto icon = menu.canonicalId == "Presets"       ? MenuIcons::kPresets :
		                  menu.canonicalId == "CSEditor"      ? MenuIcons::kCSEditor :
		                  menu.canonicalId == "Screenshot"    ? MenuIcons::kScreenshot :
		                  menu.canonicalId == "WeatherPicker" ? MenuIcons::kSceneSelector :
		                  menu.canonicalId == "Performance"   ? MenuIcons::kProfiling :
		                                                        MenuIcons::kSettings;
		const auto glyph = Icons::TI(icon);

		const float scale = Util::GetUIScale();
		const float lineHeight = ImGui::GetTextLineHeight();
		const float height = ImGui::GetFrameHeight();
		const float rowWidth = width > 0.0f ? width : ImGui::GetContentRegionAvail().x;

		bool clicked = false;
		{
			// The pill draws its own highlight, so the list highlight stays out of it
			Util::Anim::NoListHighlight ownHighlight;
			// A dimmed pill still takes the click: the caller explains why it cannot act
			ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32_BLACK_TRANS);
			ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32_BLACK_TRANS);
			ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32_BLACK_TRANS);
			clicked = ImGui::Selectable("##NavRow", false, ImGuiSelectableFlags_NoPadWithHalfSpacing, ImVec2(rowWidth, height));
			ImGui::PopStyleColor(3);
		}
		auto* drawList = ImGui::GetWindowDrawList();
		const ImVec2 min = ImGui::GetItemRectMin();
		const ImVec2 max = ImGui::GetItemRectMax();
		const float rounding = ImGui::GetStyle().FrameRounding;
		drawList->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_FrameBg), rounding);
		if (ImGui::IsItemHovered() && !disabled)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		const auto blend = Util::Anim::ItemBlend(ImGui::GetItemID(), ImGui::IsItemHovered() && !disabled, ImGui::IsItemActive(), selected);
		Util::Anim::FillLayer(drawList, min, max, rounding, ImGuiCol_HeaderHovered, blend.hover);
		Util::Anim::FillLayer(drawList, min, max, rounding, ImGuiCol_HeaderActive, blend.press);
		if (selected || blend.selected > 0.0f) {
			// The selected pill is one shape that glides between the pills; one that was just left fades out in place
			const auto pill = selected ? Util::Anim::SelectionGlide(ImHashStr("NavPillGlide"), min, max) : Util::Anim::GlideRect{ min, max };
			const float alpha = selected ? 1.0f : blend.selected;
			ImVec4 accent = Util::Colors::GetAccent();
			accent.w = Util::Surface::FillOpacity(Constants::SEGMENT_SELECTED_FILL_ALPHA) * alpha;
			drawList->AddRectFilled(pill.min, pill.max, ImGui::GetColorU32(accent), rounding);
			accent.w = Constants::SEGMENT_SELECTED_OUTLINE_ALPHA * alpha;
			const float stroke = Constants::CONTROL_OUTLINE_WIDTH * scale;
			const float halfStroke = stroke * 0.5f;
			drawList->AddRect(ImVec2(pill.min.x + halfStroke, pill.min.y + halfStroke), ImVec2(pill.max.x - halfStroke, pill.max.y - halfStroke),
				ImGui::GetColorU32(accent), std::max(0.0f, rounding - halfStroke), ImDrawFlags_None, stroke);
		}

		const ImVec4 textColor = ImGui::GetStyleColorVec4(disabled ? ImGuiCol_TextDisabled : ImGuiCol_Text);
		const ImVec4 iconColor = !disabled ? Util::Colors::GetAccent() : textColor;
		const float iconGap = Constants::ICON_LABEL_GAP * scale;

		// Narrow buttons keep the icon readable and reveal the full label on hover.
		const float fontSize = ImGui::GetFontSize();
		const float available = std::max(0.0f, (max.x - min.x) - ImGui::GetStyle().FramePadding.x * 2.0f);
		const float labelWidth = ImGui::CalcTextSize(menu.name.c_str()).x;
		const float iconSize = glyph ? std::min(lineHeight, available) : 0.0f;
		const float iconWidth = glyph ? iconSize + iconGap : 0.0f;
		const float textWidth = std::max(0.0f, available - iconWidth);
		const float fit = labelWidth > textWidth && labelWidth > 0.0f ? textWidth / labelWidth : 1.0f;
		const bool iconOnly = glyph && (compact || fit < Constants::NAV_PILL_MIN_CONTENT_SCALE);
		float x = iconOnly ? min.x + ((max.x - min.x) - iconSize) * 0.5f : min.x + ImGui::GetStyle().FramePadding.x;
		drawList->PushClipRect(min, max, true);
		if (glyph) {
			Icons::DrawCenteredGlyph(drawList, ImVec2(x, min.y), ImVec2(iconSize, max.y - min.y), fontSize * iconSize / lineHeight, glyph, ImGui::GetColorU32(iconColor));
			x += iconWidth;
		}
		if (!iconOnly) {
			// Keep the label's ink centred when it shrinks to fit.
			const float textY = min.y + (max.y - min.y) * 0.5f - Util::GetTextInkCenterY() * fit;
			drawList->AddText(ImGui::GetFont(), fontSize * fit, ImVec2(x, textY), ImGui::GetColorU32(textColor), menu.name.c_str());
		}
		drawList->PopClipRect();
		if (iconOnly && ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", menu.name.c_str());
		return clicked;
	}

	struct SettingHint
	{
		std::string message;
	};
	SettingHint* currentSettingHint = nullptr;

	void DrawDisabledSettingInformationIcon(ImDrawList* drawList, ImVec2 center, float, ImU32 color)
	{
		const auto glyph = Icons::TI(ICON_TI_EXCLAMATION_CIRCLE);
		const Icons::FontGuard font(glyph);
		const float size = ImGui::GetFontSize();
		const ImVec2 dimensions(size, size);
		const ImVec2 min(center.x - size * 0.5f, center.y - size * 0.5f);
		const auto& icon = Util::IconLoader::GetIcons().settingInformationOff;
		if (auto* texture = Util::IconLoader::ViewForSize(icon.texture, dimensions)) {
			drawList->AddImage(texture, min, ImVec2(min.x + size, min.y + size),
				ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), color);
		} else {
			drawList->AddText(Icons::GetCenteredGlyphPos(min, dimensions, glyph.utf8), color, glyph.utf8);
		}
	}

	void DrawFeatureActionHint(const char* label, const char* details = nullptr, bool show = false, std::optional<ImVec4> detailsColor = std::nullopt)
	{
		if (!show && !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			return;
		const auto itemMin = ImGui::GetItemRectMin();
		const auto itemMax = ImGui::GetItemRectMax();
		ImGui::PushID(ImGui::GetItemID());
		const SKSE::stl::scope_exit restoreID([]() noexcept { ImGui::PopID(); });
		auto* storage = ImGui::GetStateStorage();
		const ImGuiID progressId = ImGui::GetID("##ActionHintProgress");
		const ImGuiID frameId = ImGui::GetID("##ActionHintFrame");
		const int frame = ImGui::GetFrameCount();
		const float previous = storage->GetInt(frameId, -1) == frame - 1 ? storage->GetFloat(progressId) : 0.0f;
		const float progress = std::min(previous + ImGui::GetIO().DeltaTime / ThemeManager::Constants::FEATURE_ACTION_HINT_FADE_SECONDS, 1.0f);
		storage->SetFloat(progressId, progress);
		storage->SetInt(frameId, frame);
		const float easedProgress = Util::Smoothstep(0.0f, 1.0f, progress);
		auto* viewport = ImGui::GetWindowViewport();
		const auto& style = ImGui::GetStyle();
		const float scale = Util::GetUIScale();
		const ImVec2 padding(ThemeManager::Constants::FEATURE_ACTION_HINT_PADDING_X * scale,
			ThemeManager::Constants::FEATURE_ACTION_HINT_PADDING_Y * scale);
		const float right = itemMin.x - style.FramePadding.x - ThemeManager::Constants::FEATURE_ACTION_HINT_GAP * scale;
		MenuFonts::FontRoleGuard font(Menu::FontRole::Subtext);
		if (right - viewport->WorkPos.x < padding.x * 2.0f + ImGui::GetFontSize())
			return;
		const float wrapWidth = std::min(ImGui::GetFontSize() * ThemeManager::Constants::FEATURE_ACTION_HINT_WIDTH_EM,
			std::max(ImGui::GetFontSize(), right - viewport->WorkPos.x - padding.x * 2.0f));
		const auto labelSize = label ? ImGui::CalcTextSize(label, nullptr, false, wrapWidth) : ImVec2();
		const auto detailSize = details ? ImGui::CalcTextSize(details, nullptr, false, wrapWidth) : ImVec2();
		const float textGap = label && details ? style.ItemSpacing.y : 0.0f;
		const ImVec2 size(std::max(labelSize.x, detailSize.x) + padding.x * 2.0f,
			labelSize.y + detailSize.y + textGap + padding.y * 2.0f);
		const float left = std::max(viewport->WorkPos.x, right - size.x);
		const float anchorTop = details && !label ? ImGui::GetWindowPos().y + ImGui::GetWindowSize().y - size.y :
		                                            (itemMin.y + itemMax.y - size.y) * 0.5f;
		const float top = std::clamp(anchorTop, viewport->WorkPos.y,
			std::max(viewport->WorkPos.y, viewport->WorkPos.y + viewport->WorkSize.y - size.y));
		const float slide = ThemeManager::Constants::FEATURE_ACTION_HINT_SLIDE * scale * (1.0f - easedProgress);
		const float animatedLeft = std::max(viewport->WorkPos.x, left - slide);
		const ImVec2 origin(animatedLeft, top);
		const ImVec2 end(animatedLeft + size.x, top + size.y);
		const auto sourceItem = ImGui::GetCurrentContext()->LastItemData;
		ImGui::SetNextWindowPos(origin);
		ImGui::SetNextWindowSize(size);
		constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoInputs |
		                                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings |
		                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		                                   ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing;
		const bool visible = ImGui::Begin("##FeatureActionHint", nullptr, flags);
		const SKSE::stl::scope_exit restoreWindow([&] {
			ImGui::End();
			ImGui::GetCurrentContext()->LastItemData = sourceItem;
		});
		if (!visible)
			return;
		ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
		auto background = style.Colors[ImGuiCol_FrameBg];
		background.w = easedProgress;
		auto* drawList = ImGui::GetWindowDrawList();
		drawList->PushClipRect(viewport->WorkPos, ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y), false);
		const SKSE::stl::scope_exit restoreClip([drawList]() noexcept { drawList->PopClipRect(); });
		const float rounding = ThemeManager::Constants::FEATURE_ACTION_HINT_ROUNDING * scale;
		drawList->AddRectFilled(origin, end, ImGui::GetColorU32(background), rounding);
		drawList->AddRect(origin, end, ImGui::GetColorU32(ImGuiCol_Border, easedProgress), rounding,
			ImDrawFlags_None, style.PopupBorderSize);
		if (label)
			drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(origin.x + padding.x, origin.y + padding.y),
				ImGui::GetColorU32(ImGuiCol_Text, easedProgress), label, nullptr, wrapWidth);
		if (details)
			drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
				ImVec2(origin.x + padding.x, origin.y + padding.y + labelSize.y + textGap),
				detailsColor ? ImGui::GetColorU32(ImVec4(detailsColor->x, detailsColor->y, detailsColor->z, detailsColor->w * easedProgress)) :
							   ImGui::GetColorU32(ImGuiCol_TextDisabled, easedProgress),
				details, nullptr, wrapWidth);
	}

	bool IsUtilityFeature(Feature* feature)
	{
		return feature->GetCategory() == FeatureCategories::kUtility;
	}

	/** @brief "< Features" row heading the Settings section list. @return True when clicked. */
	bool DrawBackRow()
	{
		MenuFonts::FontRoleGuard labelFont(Menu::FontRole::Subheading);
		const float lineHeight = ImGui::GetTextLineHeight();
		const float padX = ImGui::CalcTextSize(" ").x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = Util::Selectable("##BackToFeatures", false, ImGuiSelectableFlags_None, ImVec2(0.0f, lineHeight));
		auto* drawList = ImGui::GetWindowDrawList();
		Icons::DrawCenteredGlyph(drawList, ImVec2(pos.x + padX, pos.y), ImVec2(lineHeight, lineHeight), Icons::TI(ICON_TI_CHEVRON_LEFT),
			ImGui::GetColorU32(Util::Colors::GetSecondary()));
		drawList->AddText(ImVec2(pos.x + padX + lineHeight + ThemeManager::Constants::ICON_LABEL_GAP * Util::GetUIScale(), pos.y),
			ImGui::GetColorU32(ImGuiCol_Text), T("menu.features.back_to_features", "Features"));
		return clicked;
	}

	Icons::GlyphRef GetSortModeIcon(Menu::FeatureSortMode mode)
	{
		switch (mode) {
		case Menu::FeatureSortMode::Alphabetical:
			return Icons::TI(ICON_TI_SORT_ASCENDING_LETTERS);
		case Menu::FeatureSortMode::Category:
		default:  // unknown values from a hand-edited config fall back to categories
			return Icons::TI(ICON_TI_CATEGORY);
		}
	}

	/** @brief Gap above the list's first line of text, deep enough for the sort button to centre on it. */
	float GetListTextTop()
	{
		return std::max(ImGui::GetStyle().FramePadding.y, ThemeManager::Constants::LEFT_PANE_EDGE_INSET * Util::GetUIScale());
	}

	/** @brief Floats the sort button below pinned features without intercepting the list rows. */
	void DrawFloatingSortButton(float textTop)
	{
		const float size = ImGui::GetFrameHeight();
		const float inset = ThemeManager::Constants::LEFT_PANE_EDGE_INSET * Util::GetUIScale();
		const ImRect visible = ImGui::GetCurrentWindow()->InnerRect;
		const float top = std::max(visible.Min.y + GetListTextTop(), textTop) + (ImGui::GetTextLineHeight() - size) * 0.5f;
		if (top + size > visible.Max.y)
			return;
		ImGui::SetCursorScreenPos(ImVec2(visible.Max.x - size - inset, top));
		if (ImGui::BeginChild("##FeatureSortOverlay", ImVec2(size, size), ImGuiChildFlags_NavFlattened,
				ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
			const ImGuiID buttonId = ImGui::GetID("###FeatureSort");
			const bool lit = ImGui::IsWindowHovered() || ImGui::GetFocusID() == buttonId || ImGui::IsPopupOpen("##FeatureSortPopup");
			const float alpha = std::lerp(ThemeManager::Constants::PALETTE_DIMMED_ALPHA, 1.0f, Util::Anim::Toggle(ImGui::GetID("##Visibility"), lit));
			// Quiet backing plate at full alpha, under the hover layer, so the icon stays readable over row text
			const ImVec2 plateMin = ImGui::GetCursorScreenPos();
			const ImVec2 plateMax = ImVec2(plateMin.x + size, plateMin.y + size);
			ImGui::GetWindowDrawList()->AddRectFilled(plateMin, plateMax, ImGui::GetColorU32(ImGuiCol_FrameBg), ImGui::GetStyle().FrameRounding);
			ImGui::GetWindowDrawList()->AddRect(plateMin, plateMax, ImGui::GetColorU32(ImGuiCol_Border), ImGui::GetStyle().FrameRounding);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * alpha);
			if (Util::IconButton("###FeatureSort", GetSortModeIcon(globals::menu->GetSettings().FeatureListSort), nullptr))
				ImGui::OpenPopup("##FeatureSortPopup");
			FeatureListRenderer::DrawFilterDot(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
			ImGui::PopStyleVar();
			Util::HoverTip(T("menu.features.sort_tooltip", "Sort features"));
			FeatureListRenderer::RenderSortPopup("##FeatureSortPopup");
		}
		ImGui::EndChild();
	}

	/**
	 * @brief Determines if the left feature panel should be visible based on auto-hide settings and mouse position
	 * @return true if panel should be visible, false if it should be hidden
	 */
	bool ShouldShowLeftPanel()
	{
		bool autoHideEnabled = globals::menu->GetSettings().AutoHideFeatureList;
		static bool leftPanelVisible = true;
		static float hoverStartTime = 0.0f;
		static bool wasHovering = false;

		if (!autoHideEnabled) {
			leftPanelVisible = true;
			return true;
		}

		// Get mouse position and window bounds
		ImVec2 mousePos = ImGui::GetMousePos();
		ImVec2 windowPos = ImGui::GetWindowPos();
		ImVec2 windowSize = ImGui::GetWindowSize();
		float currentTime = static_cast<float>(ImGui::GetTime());

		// Use constants for auto-hide behavior
		const float activationZoneWidth = ThemeManager::Constants::AUTOHIDE_ACTIVATION_ZONE_WIDTH * Util::GetUIScale();
		const float expandDelay = ThemeManager::Constants::AUTOHIDE_EXPAND_DELAY;
		const float panelWidth = windowSize.x * ThemeManager::Constants::AUTOHIDE_PANEL_WIDTH_RATIO;

		// Calculate relative X position
		const float relativeX = mousePos.x - windowPos.x;

		// For activation: only check if mouse is at left edge (allow any Y position for easier triggering)
		// Prevent negative X from triggering, but don't restrict Y-axis for activation
		bool mouseInActivationZone = relativeX >= 0.0f && relativeX < activationZoneWidth;

		// For staying visible: check both X and Y to ensure mouse is actually over the panel area
		const bool mouseOverPanelX = relativeX >= 0.0f && relativeX < panelWidth;
		const bool mouseOverPanelY = mousePos.y >= windowPos.y && mousePos.y <= (windowPos.y + windowSize.y);
		bool mouseOverPanel = leftPanelVisible && mouseOverPanelX && mouseOverPanelY;

		// Track hover start time
		if (mouseInActivationZone && !wasHovering) {
			hoverStartTime = currentTime;
			wasHovering = true;
		} else if (!mouseInActivationZone) {
			wasHovering = false;
		}

		// Expand only after delay has elapsed
		bool shouldExpand = mouseInActivationZone && (currentTime - hoverStartTime >= expandDelay);

		// Update visibility: expand with delay, or stay visible while mouse is over panel
		if (shouldExpand || mouseOverPanel) {
			leftPanelVisible = true;
		} else if (!mouseOverPanel && !mouseInActivationZone) {
			leftPanelVisible = false;
		}

		return leftPanelVisible;
	}

	/** @brief Badge label of a pre-release stage; null for release features. */
	const char* GetStageBadgeLabel(Feature::ReleaseStage stage)
	{
		switch (stage) {
		case Feature::ReleaseStage::Alpha:
			return T("menu.features.badge_alpha", "Alpha");
		case Feature::ReleaseStage::Beta:
			return T("menu.features.badge_beta", "Beta");
		default:
			return nullptr;
		}
	}

	bool BeginTabItemWithFont(const char* label, Menu::FontRole role, ImGuiTabItemFlags flags = ImGuiTabItemFlags_None)
	{
		return MenuFonts::BeginTabItemWithFont(label, role, flags);
	}

	/** @brief Where the title block of a feature header sits, handed to the toolbar callback of DrawFeatureHeader. */
	struct FeatureHeaderSlot
	{
		ImVec2 titleMin;       ///< Screen position of the title's top-left corner
		float titleHeight;     ///< Height of just the title line
		float trailingX;       ///< Screen x just past the title, stage badge and version
		ImVec2 belowTitle;     ///< Screen position of the line under the title, where an own-row toolbar goes
		float availableWidth;  ///< Content width the header spans
	};

	/**
	 * @brief Draws a feature header: the name in large text, then the stage badge and version bottom-aligned beside it,
	 * the toolbar, the description below and a separator.
	 * @param featureName The display name of the feature
	 * @param version The version string (can be empty)
	 * @param description Short description shown below the title, wrapped to the content width
	 * @param stage Release stage; pre-release stages get a badge
	 * @param drawToolbar Called once the title block is down, before the description, to draw controls around it. Returns the
	 * height it used under the title, which pushes the description down; 0 when it stayed on the title's line.
	 * @return The height of just the title line (for button alignment)
	 */
	float DrawFeatureHeader(const std::string& featureName, const std::string& version, const std::string& description = "", Feature::ReleaseStage stage = Feature::ReleaseStage::Release, const std::function<float(const FeatureHeaderSlot&)>& drawToolbar = {})
	{
		const auto& themeSettings = globals::menu->GetTheme();
		const ImVec4 textColor = themeSettings.Palette.Text;

		const float titleScale = globals::menu->GetFeatureTitleScale();

		// Size and draw text in a font role at the title scale
		const auto scaledSize = [titleScale](Menu::FontRole role, const char* text) {
			MenuFonts::FontRoleGuard guard(role);
			const ImVec2 size = ImGui::CalcTextSize(text);
			return ImVec2(size.x * titleScale, size.y * titleScale);
		};
		const auto drawScaled = [titleScale](Menu::FontRole role, const ImVec4& color, const char* text) {
			MenuFonts::FontRoleGuard guard(role);
			ImGui::SetWindowFontScale(titleScale);
			ImGui::TextColored(color, "%s", text);
			ImGui::SetWindowFontScale(1.0f);
		};

		const ImVec2 startPos = ImGui::GetCursorScreenPos();
		const float availableWidth = ImGui::GetContentRegionAvail().x;
		const float itemSpacingX = ImGui::GetStyle().ItemSpacing.x;
		const ImVec2 titleSize = scaledSize(Menu::FontRole::Title, featureName.c_str());
		drawScaled(Menu::FontRole::Title, ImGui::GetStyleColorVec4(ImGuiCol_Text), featureName.c_str());

		// Running x for the bottom-aligned annotations (stage badge, then version) right of the title
		float annotationX = ImGui::GetItemRectMax().x + itemSpacingX;

		const bool hasStageBadge = stage != Feature::ReleaseStage::Release;
		if (hasStageBadge) {
			// Centred on the version's line
			const float lineHeight = scaledSize(Menu::FontRole::Body, featureName.c_str()).y;
			ImGui::SetCursorScreenPos(ImVec2(annotationX, startPos.y + titleSize.y - lineHeight));
			ImGui::SetWindowFontScale(titleScale);
			FeatureListRenderer::DrawStageBadge(stage, lineHeight);
			ImGui::SetWindowFontScale(1.0f);
			annotationX += ImGui::GetItemRectSize().x + itemSpacingX;
		}

		if (!version.empty()) {
			std::string formattedVersion = "v" + version;
			std::ranges::replace(formattedVersion, '-', '.');
			const ImVec2 versionSize = scaledSize(Menu::FontRole::Body, formattedVersion.c_str());
			ImGui::SetCursorScreenPos(ImVec2(annotationX, startPos.y + titleSize.y - versionSize.y));
			drawScaled(Menu::FontRole::Body, Util::Anim::ScaleAlpha(textColor, ThemeManager::Constants::VERSION_TEXT_OPACITY), formattedVersion.c_str());
			annotationX += versionSize.x + itemSpacingX;
		}

		// Back under the title block
		const ImVec2 belowTitle(startPos.x, startPos.y + titleSize.y + ImGui::GetStyle().ItemSpacing.y * 0.25f);
		if (hasStageBadge || !version.empty() || drawToolbar)
			ImGui::SetCursorScreenPos(belowTitle);

		if (drawToolbar) {
			const float usedBelow = drawToolbar({ startPos, titleSize.y, annotationX, belowTitle, availableWidth });
			if (usedBelow > 0.0f)
				ImGui::SetCursorScreenPos(ImVec2(belowTitle.x, belowTitle.y + usedBelow));
			else
				ImGui::SetCursorScreenPos(belowTitle);
		}

		if (!description.empty()) {
			MenuFonts::FontRoleGuard subtextGuard(Menu::FontRole::Subtext);
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Anim::ScaleAlpha(textColor, ThemeManager::Constants::FEATURE_DESCRIPTION_OPACITY));
			ImGui::TextWrapped("%s", description.c_str());
			ImGui::PopStyleColor();
		}

		ImGui::Separator();
		return titleSize.y;
	}

	// ---------------------------------------------------------------------------
	// Persistent state for the reactive constraint warning popup.
	// DrawMenuVisitor is reconstructed every frame (it's a temporary passed to
	// std::visit), so member state is lost immediately.  These file-scope
	// variables survive across frames so the popup can actually render.
	// ---------------------------------------------------------------------------

	// Set of constraint keys we have already "seen" (and therefore warned about
	// or suppressed).  Keyed as "featureShortName|settingPath".
	std::unordered_set<std::string> g_knownConstraintKeys;
	bool g_knownConstraintKeysInitialised = false;

	// Pending popup state: non-empty when we have new constraints to show.
	bool g_reactiveWarningShow = false;
	std::vector<std::pair<FeatureConstraints::SettingId, FeatureConstraints::ConstraintResult>> g_reactiveWarningConstraints;

	// "Don't show again" checkbox state inside the modal (reset each time popup opens).
	bool g_dontShowAgainCheckbox = false;

	/**
	 * @brief Queues the warning popup for constraints that appeared since the last call; the first call only seeds.
	 * Diffing every frame also catches changes made outside DrawSettings (e.g. Upscaling's render-loop resolutionScale).
	 */
	void DetectReactiveConstraints()
	{
		if (g_reactiveWarningShow)  // don't overwrite a pending popup
			return;

		auto currentConstraints = FeatureConstraints::GetAllActiveConstraints();

		if (!g_knownConstraintKeysInitialised) {
			// First time: seed known set, no popup
			for (const auto& [settingId, result] : currentConstraints) {
				g_knownConstraintKeys.insert(settingId.featureShortName + "|" + settingId.settingPath);
			}
			g_knownConstraintKeysInitialised = true;
			return;
		}

		// Diff: find keys present now but not previously known
		std::vector<std::pair<FeatureConstraints::SettingId, FeatureConstraints::ConstraintResult>> newConstraints;
		std::unordered_set<std::string> currentKeys;
		for (const auto& [settingId, result] : currentConstraints) {
			std::string key = settingId.featureShortName + "|" + settingId.settingPath;
			currentKeys.insert(key);
			if (g_knownConstraintKeys.find(key) == g_knownConstraintKeys.end()) {
				newConstraints.emplace_back(settingId, result);
			}
		}
		// Update known set to current (removes keys for constraints that went away)
		g_knownConstraintKeys = std::move(currentKeys);

		if (!newConstraints.empty() && !globals::menu->GetSettings().SkipConstraintWarning) {
			logger::info("Reactive constraint detection: {} new constraints", newConstraints.size());
			for (const auto& [settingId, result] : newConstraints) {
				logger::info("  - {}.{} forced to {} by {}", settingId.featureShortName, settingId.settingPath, FeatureConstraints::FormatConstraintValue(result.forcedValue), result.sources.empty() ? "?" : result.sources[0].featureName);
			}
			g_reactiveWarningShow = true;
			g_reactiveWarningConstraints = std::move(newConstraints);
			g_dontShowAgainCheckbox = false;
		}
	}
}

std::string FeatureListRenderer::TranslateCategory(std::string_view category)
{
	if (category == kUnloadedCategory)
		return T("menu.features.unloaded_features", "Unloaded Features");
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
	if (category == FeatureCategories::kParticles)
		return T("feature.category.particles", "Particles");
	if (category == "Post-Processing")
		return T("feature.category.post_processing", "Post-Processing");
	if (category == FeatureCategories::kOther)
		return T("feature.category.other", "Other");
	if (category == FeatureCategories::kSky)
		return T("feature.category.sky", "Sky & Atmospherics");
	if (category == FeatureCategories::kUtility)
		return T("feature.category.utility", "Utilities");
	if (category == FeatureCategories::kWater)
		return T("feature.category.water", "Water");

	return std::string(category);
}

void FeatureListRenderer::DrawFilterDot(const ImVec2& buttonMin, const ImVec2& buttonMax)
{
	if ((globals::menu->GetSettings().FeatureListFilter & FeatureListFilter::kKnown) == 0)
		return;
	const float radius = ImGui::GetFrameHeight() * ThemeManager::Constants::STATUS_DOT_RATIO;
	Util::DrawIconCircle(ImVec2(buttonMax.x - radius * 1.5f, buttonMin.y + radius * 1.5f), radius, ImGui::GetColorU32(Util::Colors::GetAccent()), true);
}

float FeatureListRenderer::MeasureStageBadge(Feature::ReleaseStage stage)
{
	const char* label = GetStageBadgeLabel(stage);
	if (!label)
		return 0.0f;
	MenuFonts::FontRoleGuard badgeFont(Menu::FontRole::Subtext);
	return Util::MeasureBadgeWidth(label);
}

/**
 * Drives the current window's vertical scroll so it always rests on a row edge.
 * The mouse wheel steps whole rows (the window must be created with
 * ImGuiWindowFlags_NoScrollWithMouse); releasing the scrollbar settles on the
 * nearest row. Keyboard/gamepad navigation is left to ImGui.
 * @param rowTops Content-space Y of each drawn row's top edge, in order.
 */
static void SnapScrollToRows(const std::vector<float>& rowTops)
{
	constexpr int kRowsPerNotch = 3;
	constexpr float kEaseRate = 30.0f;  // exponential ease rate (1/s)

	static float s_target = -1.0f;    // scroll we are animating to, < 0 when idle
	static float s_expected = -1.0f;  // scroll we asked ImGui for last frame
	static bool s_wasDragging = false;
	static float s_wheelRemainder = 0.0f;  // wheel input not yet worth a whole notch (precision wheels, touchpads)

	const float scroll = ImGui::GetScrollY();
	const float maxScroll = ImGui::GetScrollMaxY();
	if (rowTops.empty() || maxScroll <= 0.0f) {
		s_target = -1.0f;
		return;
	}

	// Snap offsets: each row placed where the first row sits at scroll 0, plus the list end.
	// ImGui rounds scroll to whole pixels, so the offsets are rounded too.
	std::vector<float> snaps;
	snaps.reserve(rowTops.size() + 1);
	for (const float top : rowTops)
		snaps.push_back(std::round(std::clamp(top - rowTops.front(), 0.0f, maxScroll)));
	snaps.push_back(std::round(maxScroll));
	std::ranges::sort(snaps);
	snaps.erase(std::unique(snaps.begin(), snaps.end()), snaps.end());

	const auto nearestIndex = [&](float value) {
		size_t best = 0;
		for (size_t i = 1; i < snaps.size(); i++) {
			if (std::abs(snaps[i] - value) < std::abs(snaps[best] - value))
				best = i;
		}
		return best;
	};

	const ImGuiIO& io = ImGui::GetIO();
	auto* window = ImGui::GetCurrentWindow();
	const bool dragging = ImGui::GetActiveID() == ImGui::GetWindowScrollbarID(window, ImGuiAxis_Y);

	// Something else moved the list (keyboard nav, scroll-to-item): stop animating
	if (s_target >= 0.0f && std::abs(scroll - s_expected) > 1.0f)
		s_target = -1.0f;

	if (dragging) {
		s_target = -1.0f;
	} else if (s_wasDragging) {
		s_target = snaps[nearestIndex(scroll)];
	}
	s_wasDragging = dragging;

	const bool wheelApplies = !dragging && !io.KeyCtrl &&
	                          ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
	if (!wheelApplies) {
		s_wheelRemainder = 0.0f;
	} else if (io.MouseWheel != 0.0f) {
		// Only whole notches move the list; the fraction carries over, so split input scrolls like the same input combined
		s_wheelRemainder += io.MouseWheel;
		const int notches = static_cast<int>(s_wheelRemainder);
		s_wheelRemainder -= static_cast<float>(notches);
		if (notches != 0) {
			const int step = -notches * kRowsPerNotch;
			const auto from = static_cast<int>(nearestIndex(s_target >= 0.0f ? s_target : scroll));
			const int to = std::clamp(from + step, 0, static_cast<int>(snaps.size()) - 1);
			s_target = snaps[to];
		}
	}

	if (s_target < 0.0f)
		return;

	const float diff = s_target - scroll;
	float next;
	if (std::abs(diff) <= 1.0f) {
		next = s_target;
		s_target = -1.0f;
	} else {
		// Ease, but always move at least a pixel so ImGui's rounding cannot stall it
		const float delta = diff * (1.0f - std::exp(-kEaseRate * io.DeltaTime));
		next = scroll + (std::abs(delta) < 1.0f ? std::copysign(1.0f, diff) : delta);
	}
	if (next != scroll)
		ImGui::SetScrollY(next);
	s_expected = next;
}

void FeatureListRenderer::DrawStageBadge(Feature::ReleaseStage stage, float rowHeight)
{
	const char* label = GetStageBadgeLabel(stage);
	if (!label)
		return;
	const auto& statusPalette = globals::menu->GetTheme().StatusPalette;
	MenuFonts::FontRoleGuard badgeFont(Menu::FontRole::Subtext);
	Util::Badge(label, stage == Feature::ReleaseStage::Alpha ? statusPalette.Error : statusPalette.Warning, { .rowHeight = rowHeight });
}

void FeatureListRenderer::RenderFeatureList(
	float footerHeight,
	std::string& selectedMenuId,
	std::string& featureSearch,
	std::string& pendingFeatureSelection,
	std::map<std::string, bool>& categoryExpansionStates,
	const std::function<void()>& drawSettings,
	const std::function<void()>& drawSettingsNav, bool editorLayout, bool sidebarVisible, bool resetLayout, Hooks* hooks)
{
	ImGui::BeginChild("Menus Table", ImVec2(0, -footerHeight));

	// A search filter or a collapsed category could hide the feature being navigated to
	if (!pendingFeatureSelection.empty()) {
		featureSearch.clear();
		if (const auto* feature = Feature::FindFeatureByShortName(pendingFeatureSelection))
			categoryExpansionStates[feature->loaded ? std::string(feature->GetCategory()) : kUnloadedCategory] = true;
	}

	const auto buildVisibleMenus = [&] {
		auto menus = BuildMenuList(categoryExpansionStates, drawSettings, drawSettingsNav);
		return menus;
	};
	auto menuList = buildVisibleMenus();
	size_t selectedMenu = 0;
	for (size_t i = 0; i < menuList.size(); ++i)
		if (GetMenuId(menuList[i]) == selectedMenuId) {
			selectedMenu = i;
			break;
		}

	HandlePendingFeatureSelection(pendingFeatureSelection, menuList, selectedMenu);
	if (hooks && hooks->featureStep && !menuList.empty()) {
		const int direction = hooks->featureStep > 0 ? 1 : -1;
		for (size_t step = 1; step <= menuList.size(); ++step) {
			const auto next = static_cast<size_t>((static_cast<ptrdiff_t>(selectedMenu) + direction * static_cast<ptrdiff_t>(step) +
													  static_cast<ptrdiff_t>(menuList.size())) %
												  static_cast<ptrdiff_t>(menuList.size()));
			if (std::holds_alternative<Feature*>(menuList[next])) {
				selectedMenu = next;
				break;
			}
		}
		hooks->featureStep = 0;
	}

	// Determine if left panel should be visible based on auto-hide settings
	const bool settingsOpen = GetMenuId(menuList[selectedMenu]) == MenuPageIds::kSettings;
	const bool leftPanelVisible = settingsOpen || (sidebarVisible && ShouldShowLeftPanel());
	auto& sidebar = globals::menu->GetSidebarState(editorLayout);
	const float progress = settingsOpen ? 1.0f : sidebar.progress;
	const float easedProgress = Util::Smoothstep(0.0f, 1.0f, progress);
	const ImVec2 available = ImGui::GetContentRegionAvail();
	const float expandedWidth = available.x + (editorLayout ? 0.0f : sidebar.windowOffset);
	const bool initialSidebarWidth = sidebar.availableWidth <= 0.0f;
	const float sidebarWidth = editorLayout ? ThemeManager::Constants::EDITOR_MENU_SIDEBAR_WIDTH * Util::GetUIScale() :
	                                          expandedWidth * sidebar.widthRatio;
	const float fullSidebarWidth = sidebar.width > 0.0f ? sidebar.width + (editorLayout ? 0.0f : sidebarWidth - sidebar.contentWidth) :
	                                                      sidebarWidth + ImGui::GetStyle().ItemSpacing.x;
	const bool retractWindow = !editorLayout && !ImGui::GetCurrentWindow()->RootWindow->DockIsActive;
	const float slideOffset = settingsOpen ? 0.0f : retractWindow ? sidebar.windowOffset :
	                                                                std::floor(fullSidebarWidth * (1.0f - easedProgress));
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	const ImVec2 tableOrigin(origin.x - slideOffset, origin.y);
	ImGui::SetCursorScreenPos(tableOrigin);
	if (ImGui::BeginTable("Menus Table", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable, ImVec2(available.x + slideOffset, 0.0f))) {
		if (!editorLayout) {
			if (auto* savedLayout = ImGui::TableSettingsFindByID(ImGui::GetCurrentTable()->ID);
				savedLayout && savedLayout->ColumnsCount == 2 && savedLayout->GetColumnSettings()[0].IsStretch) {
				auto* columns = savedLayout->GetColumnSettings();
				const float totalWeight = columns[0].WidthOrWeight + columns[1].WidthOrWeight;
				const float ratio = totalWeight > 0.0f ? columns[0].WidthOrWeight / totalWeight : sidebar.widthRatio;
				columns[0].WidthOrWeight = std::floor(expandedWidth * ratio);
				columns[0].IsStretch = false;
				savedLayout->RefScale = ImGui::GetFontSize();
				ImGui::TableLoadSettings(ImGui::GetCurrentTable());
			}
		}
		ImGui::TableSetupColumn("##ListOfMenus", ImGuiTableColumnFlags_WidthFixed, sidebarWidth);
		ImGui::TableSetupColumn("##MenuConfig", ImGuiTableColumnFlags_WidthStretch);
		// BeginTable clears ResizedColumn, so LastResizedColumn preserves the just-applied drag width.
		if ((!editorLayout && !initialSidebarWidth && ImGui::GetCurrentTable()->LastResizedColumn != 0) || (editorLayout && resetLayout))
			ImGui::TableSetColumnWidth(0, sidebarWidth);
		if (progress > 0.0f) {
			const auto previousSort = globals::menu->GetSettings().FeatureListSort;
			RenderLeftColumn(menuList, selectedMenu, featureSearch, categoryExpansionStates, !editorLayout, drawSettingsNav);
			if (globals::menu->GetSettings().FeatureListSort != previousSort) {
				// Sort order changed: rebuild now and re-select the same feature
				std::string reselect;
				if (const auto* feat = selectedMenu < menuList.size() ? std::get_if<Feature*>(&menuList[selectedMenu]) : nullptr)
					reselect = (*feat)->GetShortName();
				menuList = buildVisibleMenus();
				HandlePendingFeatureSelection(reselect, menuList, selectedMenu);
			}
		} else {
			// When left panel is hidden, right column takes full width
			ImGui::TableNextColumn();
		}
		RenderRightColumn(menuList, selectedMenu, pendingFeatureSelection, hooks);
		{
			const auto* table = ImGui::GetCurrentTable();
			const float columnWidth = table->Columns[0].WidthRequest;
			if (!editorLayout && (initialSidebarWidth || table->LastResizedColumn == 0) && expandedWidth > 0.0f)
				sidebar.widthRatio = columnWidth / expandedWidth;
			sidebar.contentWidth = columnWidth;
			sidebar.availableWidth = expandedWidth;
			sidebar.width = table->Columns[1].WorkMinX - tableOrigin.x;
		}

		ImGui::EndTable();
	}
	{
		const float step = ImGui::GetIO().DeltaTime * Util::Anim::Speed() / ThemeManager::Constants::SIDEBAR_SLIDE_DURATION;
		sidebar.progress = Util::Anim::ReducedMotion() ? (leftPanelVisible ? 1.0f : 0.0f) :
		                                                 std::clamp(sidebar.progress + (leftPanelVisible ? step : -step), 0.0f, 1.0f);
	}

	if (selectedMenu < menuList.size())
		selectedMenuId = GetMenuId(menuList[selectedMenu]);
	ImGui::EndChild();
}

std::vector<FeatureListRenderer::MenuFuncInfo> FeatureListRenderer::BuildMenuList(
	std::map<std::string, bool>& categoryExpansionStates,
	const std::function<void()>& drawSettings,
	const std::function<void()>&)
{
	// Build the menu list
	auto& featureList = Feature::GetFeatureList();
	auto sortedFeatureList{ featureList };  // need a copy so the load order is not lost
	std::ranges::sort(sortedFeatureList, [](Feature* a, Feature* b) {
		return a->GetDisplayName() < b->GetDisplayName();
	});

	auto menuList = std::vector<MenuFuncInfo>{
		BuiltInMenu{ T("menu.features.home", "Home"), []() { HomePageRenderer::RenderHomePage(); }, "Home" },
		BuiltInMenu{ T("menu.features.presets", "Presets"), []() { PresetsPageRenderer::Render(); }, "Presets" },
		BuiltInMenu{ T("menu.features.settings", "Settings"), drawSettings, "Settings" },
		BuiltInMenu{ T("menu.features.performance", "Performance"), [] { PerformanceRenderer::Render(); }, "Performance" },
		BuiltInMenu{ T("menu.features.cs_editor", "OS Editor"), []() { globals::features::csEditor.DrawSettings(); }, "CSEditor" }
	};  // NOTE: The menu list is rebuilt every frame, so category expansion states
	// persist correctly. This is acceptable since the list is small and built
	// infrequently, but could be optimized if performance becomes an issue.

	const auto isFavorite = [](Feature* feat) {
		return feat->IsInMenu() && feat->loaded && globals::state->IsFeatureFavorite(feat->GetShortName());
	};

	// Favorites are pinned above the rest, outside any category
	std::ranges::copy(sortedFeatureList | std::ranges::views::filter(isFavorite), std::back_inserter(menuList));

	// Group features by category, or list them flat when sorting alphabetically
	const auto sortMode = globals::menu->GetSettings().FeatureListSort;
	std::map<std::string, std::vector<Feature*>> categorizedFeatures;
	for (Feature* feat : sortedFeatureList) {
		if (feat->IsInMenu() && feat->loaded && !isFavorite(feat)) {
			switch (sortMode) {
			case Menu::FeatureSortMode::Alphabetical:
				menuList.push_back(feat);  // already in display-name order
				break;
			case Menu::FeatureSortMode::Category:
			default:  // unknown values from a hand-edited config fall back to categories
				categorizedFeatures[std::string(feat->GetCategory())].push_back(feat);
				break;
			}
		}
	}

	// Sort features within each category
	for (auto& [category, features] : categorizedFeatures) {
		std::ranges::sort(features, [](Feature* a, Feature* b) {
			return a->GetDisplayName() < b->GetDisplayName();
		});
	}

	// Add categorized features to menu with collapsible headers
	for (const auto categoryName : FeatureCategories::kMenuOrder) {
		const std::string category(categoryName);
		if (categorizedFeatures.find(category) != categorizedFeatures.end() && !categorizedFeatures[category].empty()) {
			// Initialize expansion state if not exists
			if (categoryExpansionStates.find(category) == categoryExpansionStates.end()) {
				categoryExpansionStates[category] = true;
			}

			// Add category header
			menuList.push_back(CategoryHeader{ category, static_cast<int>(categorizedFeatures[category].size()) });

			std::ranges::copy(categorizedFeatures[category], std::back_inserter(menuList));
		}
	}

	// Add any categories not in the predefined order
	for (const auto& [category, features] : categorizedFeatures) {
		if (std::ranges::find(FeatureCategories::kMenuOrder, std::string_view(category)) == FeatureCategories::kMenuOrder.end() && !features.empty()) {
			// Initialize expansion state if not exists
			if (categoryExpansionStates.find(category) == categoryExpansionStates.end()) {
				categoryExpansionStates[category] = true;
			}

			// Add category header
			menuList.push_back(CategoryHeader{ category, static_cast<int>(features.size()) });

			std::ranges::copy(features, std::back_inserter(menuList));
		}
	}

	auto unloadedFeatures = sortedFeatureList | std::ranges::views::filter([](Feature* feat) {
		return !feat->loaded && feat->IsInMenu() && !feat->IsHiddenUnreleased() && (!FeatureIssues::IsObsoleteFeature(feat->GetShortName()) || globals::state->IsDeveloperMode());
	});
	if (std::ranges::distance(unloadedFeatures) != 0) {
		categoryExpansionStates.try_emplace(kUnloadedCategory, true);
		menuList.push_back(CategoryHeader{ kUnloadedCategory, static_cast<int>(std::ranges::distance(unloadedFeatures)) });
		std::ranges::copy(unloadedFeatures, std::back_inserter(menuList));
	}

	return menuList;
}

void FeatureListRenderer::HandlePendingFeatureSelection(
	std::string& pendingFeatureSelection,
	const std::vector<MenuFuncInfo>& menuList,
	size_t& selectedMenu)
{
	if (!pendingFeatureSelection.empty()) {
		for (size_t i = 0; i < menuList.size(); ++i) {
			if (std::holds_alternative<Feature*>(menuList[i])) {
				Feature* feature = std::get<Feature*>(menuList[i]);
				if (feature->GetShortName() == pendingFeatureSelection) {
					selectedMenu = i;
					logger::info("Navigated to {} feature menu", pendingFeatureSelection);
					break;
				}
			} else if (const auto* page = std::get_if<BuiltInMenu>(&menuList[i]); page && (page->canonicalId == pendingFeatureSelection || page->name == pendingFeatureSelection)) {
				// Built-in pages such as Presets are addressed by their display name.
				selectedMenu = i;
				logger::info("Navigated to {} page", pendingFeatureSelection);
				break;
			}
		}
		pendingFeatureSelection.clear();  // Clear after processing
	}
}

void FeatureListRenderer::RenderLeftColumn(
	const std::vector<MenuFuncInfo>& menuList,
	size_t& selectedMenu,
	std::string& featureSearch,
	std::map<std::string, bool>& categoryExpansionStates, bool showVersions, const std::function<void()>& drawSettingsNav)
{
	ImGui::TableNextColumn();
	if (ImGui::BeginChild("##Navigation", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar)) {
		const float scale = Util::GetUIScale();
		const float inset = ThemeManager::Constants::LEFT_PANE_EDGE_INSET * scale;
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + inset);
		ImGui::Indent(inset);
		const auto pageIndex = [&](std::string_view id) {
			for (size_t i = 0; i < menuList.size(); ++i)
				if (GetMenuId(menuList[i]) == id)
					return i;
			return menuList.size();
		};
		const auto drawPage = [&](std::string_view id, float width = 0.0f) {
			const auto index = pageIndex(id);
			if (index < menuList.size()) {
				if (const auto* builtIn = std::get_if<BuiltInMenu>(&menuList[index]))
					RenderBuiltInRow(*builtIn, index, selectedMenu, width, !showVersions);
				else if (const auto* feature = std::get_if<Feature*>(&menuList[index]))
					RenderBuiltInRow(BuiltInMenu{ (*feature)->GetDisplayName(), {}, (*feature)->GetShortName() }, index, selectedMenu, width, !showVersions);
			}
		};
		const float width = ImGui::GetContentRegionAvail().x - inset;
		const float gap = std::max(ImGui::GetStyle().ItemSpacing.x, ImGui::GetStyle().ItemSpacing.y);
		const float rowHeight = ImGui::GetFrameHeight();
		const auto drawPair = [&](std::string_view left, std::string_view right) {
			const bool hasRight = pageIndex(right) < menuList.size();
			const ImVec2 track = ImGui::GetCursorScreenPos();
			const float pillWidth = hasRight ? (width - gap) * 0.5f : width;
			ImGui::SetCursorScreenPos(track);
			drawPage(left, pillWidth);
			if (hasRight) {
				ImGui::SetCursorScreenPos(ImVec2(track.x + pillWidth + gap, track.y));
				drawPage(right, pillWidth);
			}
			ImGui::SetCursorScreenPos(ImVec2(track.x, track.y + rowHeight + gap));
		};
		drawPair(MenuPageIds::kPresets, MenuPageIds::kCSEditor);
		drawPair("Screenshot", "WeatherPicker");
		drawPair(MenuPageIds::kProfiling, MenuPageIds::kSettings);
		ImGui::Unindent(inset);
		ImGui::Spacing();

		static std::string previousPage = "Home";
		const bool settingsOpen = GetMenuId(menuList[selectedMenu]) == MenuPageIds::kSettings;
		if (!settingsOpen)
			previousPage = GetMenuId(menuList[selectedMenu]);
		if (settingsOpen) {
			if (DrawBackRow()) {
				const auto back = pageIndex(previousPage);
				selectedMenu = back < menuList.size() ? back : pageIndex(MenuPageIds::kHome);
			}
			if (ImGui::BeginChild("##SettingsNavScroll")) {
				drawSettingsNav();
				ImGui::Dummy(ImVec2(0.0f, inset));
				if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
					ImGui::GetCurrentContext()->ActiveIdPreviousFrame == 0 && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
					globals::menu->ConsumeEscape();
					const auto back = pageIndex(previousPage);
					selectedMenu = back < menuList.size() ? back : pageIndex(MenuPageIds::kHome);
				}
			}
			ImGui::EndChild();
		} else {
			if (ImGui::BeginChild("##FeatureListScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse)) {
				const auto first = std::ranges::find_if(menuList, [](const auto& entry) { return !std::holds_alternative<BuiltInMenu>(entry); });
				const float headerPad = first != menuList.end() && std::holds_alternative<CategoryHeader>(*first) ?
				                            ThemeManager::Constants::CATEGORY_HEADER_PAD * scale * 0.5f :
				                            0.0f;
				ImGui::SetCursorPosY(ImGui::GetCursorPosY() + GetListTextTop() - headerPad);
				const auto filter = globals::menu->GetSettings().FeatureListFilter & FeatureListFilter::kKnown;
				if (filter != 0)
					globals::state->PrimeUserEdits();
				const auto matches = [&](Feature* feature) {
					if (feature->GetShortName() == "Screenshot" || feature->GetShortName() == "WeatherPicker")
						return false;
					return Util::FeatureMatchesSearch(feature, featureSearch) &&
					       PassesFilter(GetFilterBits(feature), filter);
				};
				bool expanded = true;
				bool hasMatches = false;
				std::vector<float> rowTops;
				rowTops.reserve(menuList.size());
				const auto drawRow = [&](auto&& draw) {
					const float top = ImGui::GetCursorPosY();
					draw();
					if (ImGui::GetCursorPosY() > top)
						rowTops.push_back(top);
				};
				float sortTextTop = ImGui::GetCursorScreenPos().y + headerPad;
				bool sortPositionSet = false;
				for (size_t i = 0; i < menuList.size(); ++i) {
					if (std::holds_alternative<BuiltInMenu>(menuList[i]))
						continue;
					if (const auto* category = std::get_if<CategoryHeader>(&menuList[i])) {
						int count = 0;
						for (size_t next = i + 1; next < menuList.size(); ++next) {
							const auto* feature = std::get_if<Feature*>(&menuList[next]);
							if (!feature)
								break;
							count += matches(*feature);
						}
						if (count == 0)
							continue;
						if (!sortPositionSet) {
							sortTextTop = ImGui::GetCursorScreenPos().y + ThemeManager::Constants::CATEGORY_HEADER_PAD * scale * 0.5f;
							sortPositionSet = true;
						}
						drawRow([&] { ListMenuVisitor{ i, selectedMenu, categoryExpansionStates, showVersions }(CategoryHeader{ category->name, count }); });
						expanded = categoryExpansionStates[category->name];
						continue;
					}
					if (std::holds_alternative<std::string>(menuList[i])) {
						expanded = true;
						drawRow([&] { std::visit(ListMenuVisitor{ i, selectedMenu, categoryExpansionStates, showVersions }, menuList[i]); });
						continue;
					}
					if (const auto* feature = std::get_if<Feature*>(&menuList[i]); feature && matches(*feature)) {
						hasMatches = true;
						if (!sortPositionSet && !globals::state->IsFeatureFavorite((*feature)->GetShortName())) {
							sortTextTop = ImGui::GetCursorScreenPos().y;
							sortPositionSet = true;
						}
						if (expanded)
							drawRow([&] { std::visit(ListMenuVisitor{ i, selectedMenu, categoryExpansionStates, showVersions }, menuList[i]); });
						if (!sortPositionSet)
							sortTextTop = ImGui::GetCursorScreenPos().y;
					}
				}
				if (!hasMatches && filter != 0) {
					BrowserUI::EmptyState(T("menu.features.no_matches", "No features match"),
						T("menu.features.no_matches_hint", "Turn off a filter to list more features."));
					if (BrowserUI::Link("##ClearFilters", T("menu.features.clear_filters", "Clear filters")))
						globals::menu->GetSettings().FeatureListFilter = 0;
				}
				ImGui::Dummy(ImVec2(0.0f, inset));
				SnapScrollToRows(rowTops);
				DrawFloatingSortButton(sortTextTop);
			}
			ImGui::EndChild();
		}
	}
	ImGui::EndChild();
}

void FeatureListRenderer::RenderBuiltInRow(const BuiltInMenu& menu, size_t listId, size_t& selectedMenu, float width, bool compact)
{
	ImGui::PushID(menu.canonicalId.c_str());
	if (menu.canonicalId == MenuPageIds::kCSEditor) {
		const bool canOpen = EditorWindow::CanBeOpen();
		if (DrawNavRow(menu, false, !canOpen, width, compact)) {
			if (canOpen) {
				auto* editor = EditorWindow::GetSingleton();
				if (editor->open)
					editor->RequestBrowserMode(EditorWindow::BrowserMode::Editor);
				else
					CSEditor::OpenEditorWindow();
			} else
				EditorWindow::GetSingleton()->WarnOpeningBlocked();
		}
	} else if (DrawNavRow(menu, selectedMenu == listId, false, width, compact))
		selectedMenu = listId;
	ImGui::PopID();
}

void FeatureListRenderer::RenderRightColumn(
	const std::vector<MenuFuncInfo>& menuList,
	size_t selectedMenu,
	std::string& pendingFeatureSelection, const Hooks* hooks)
{
	ImGui::TableNextColumn();

	if (selectedMenu < menuList.size()) {
		const auto* feature = std::get_if<Feature*>(&menuList[selectedMenu]);
		SceneSettingsUI::UpdateFeaturePage(feature ? *feature : nullptr);
		Util::Anim::PageFade fade(ImGui::GetID(GetMenuId(menuList[selectedMenu]).c_str()));
		std::visit(DrawMenuVisitor{ pendingFeatureSelection, hooks }, menuList[selectedMenu]);
	} else {
		ImGui::TextDisabled("%s", T("menu.features.select_item_left", "Please select an item on the left."));
	}
}

void FeatureListRenderer::ListMenuVisitor::operator()(const BuiltInMenu& menu)
{
	RenderBuiltInRow(menu, listId, selectedMenuRef);
}

void FeatureListRenderer::ListMenuVisitor::operator()(const std::string& label)
{
	// Themed via ImGuiCol_Separator
	Util::SeparatorTextWithFont(label.c_str(), Menu::FontRole::Subheading);
}

void FeatureListRenderer::ListMenuVisitor::operator()(const CategoryHeader& header)
{
	// Get expansion state from the persisted map
	bool isExpanded = categoryExpansionStates[header.name];

	// Draw category header with custom styling using util:UI function
	// Use Heading font for category headers
	{
		MenuFonts::FontRoleGuard fontGuard(Menu::FontRole::Heading);
		const auto categoryLabel = TranslateCategory(header.name);
		Util::DrawCategoryHeader(header.name.c_str(), categoryLabel.c_str(), isExpanded, header.count);
	}

	// Update expansion state
	if (categoryExpansionStates[header.name] != isExpanded)
		ImGui::MarkIniSettingsDirty();
	categoryExpansionStates[header.name] = isExpanded;
}

void FeatureListRenderer::ListMenuVisitor::operator()(Feature* feat)
{
	MenuFonts::FontRoleGuard fontGuard(Menu::FontRole::Subheading);

	const auto featureName = feat->GetShortName();
	ImGui::PushID(featureName.c_str());
	bool isDisabled = globals::state->IsFeatureDisabled(featureName);
	bool isLoaded = feat->loaded;
	bool hasFailedMessage = !feat->failedLoadedMessage.empty();
	auto& themeSettings = globals::menu->GetSettings().Theme;

	ImVec4 textColor;

	// Determine the text color based on the state
	if (isDisabled) {
		textColor = themeSettings.StatusPalette.Disable;
	} else if (feat->GetUnavailableMessage()) {
		textColor = themeSettings.StatusPalette.Error;
	} else if (isLoaded) {
		textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
	} else if (hasFailedMessage) {
		textColor = feat->version.empty() ? themeSettings.StatusPalette.Disable : themeSettings.StatusPalette.Error;
	} else if (!feat->conflictMessage.empty()) {
		textColor = themeSettings.StatusPalette.Warning;
	} else {
		// Installed but not loaded means the feature is only pending a restart (green),
		// otherwise it is simply missing (grey).
		textColor = feat->installed ? themeSettings.StatusPalette.RestartNeeded : themeSettings.StatusPalette.Disable;
	}

	// Create selectable item with semantic color
	const float edgeInset = std::max(ImGui::GetStyle().FramePadding.x, ThemeManager::Constants::ANIM_SELECTED_BAR_WIDTH * Util::GetUIScale());
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + edgeInset);
	const float rowTop = ImGui::GetCursorScreenPos().y;
	const float rowHeight = ImGui::GetTextLineHeight();
	const auto status = globals::state->GetSettingsStatus(feat);
	const bool highlighted = status.user || status.preset;
	auto* drawList = ImGui::GetWindowDrawList();
	// The selectable uses its own splitter for the animated selection.
	static ImDrawListSplitter background;
	if (highlighted) {
		background.Split(drawList, 2);
		background.SetCurrentChannel(drawList, 1);
	}
	ImGui::PushStyleColor(ImGuiCol_Text, textColor);
	if (Util::Selectable(fmt::format("{} ###{}", feat->GetDisplayName(), featureName).c_str(), selectedMenuRef == listId, ImGuiSelectableFlags_SpanAllColumns)) {
		selectedMenuRef = listId;
	}
	ImGui::PopStyleColor();
	if (highlighted) {
		using C = ThemeManager::Constants;
		const auto color = status.user ? Util::Colors::GetSuccess() : Util::Colors::GetWarning();
		const auto min = ImGui::GetItemRectMin();
		const auto max = ImGui::GetItemRectMax();
		const float fade = std::min(rowHeight, (max.x - min.x) * C::FEATURE_ROW_EDIT_FADE_LIMIT);
		const float peak = min.x + fade;
		const float radius = std::min({ ImGui::GetStyle().FrameRounding, fade, (max.y - min.y) * 0.5f });
		background.SetCurrentChannel(drawList, 0);
		const int first = drawList->VtxBuffer.Size;
		// Start the triangle fan at the fade boundary so neither gradient crosses it.
		drawList->PathLineTo({ peak, min.y });
		drawList->PathArcToFast({ max.x - radius, min.y + radius }, radius, 9, 12);
		drawList->PathArcToFast({ max.x - radius, max.y - radius }, radius, 0, 3);
		drawList->PathLineTo({ peak, max.y });
		drawList->PathArcToFast({ min.x + radius, max.y - radius }, radius, 3, 6);
		drawList->PathArcToFast({ min.x + radius, min.y + radius }, radius, 6, 9);
		drawList->PathFillConvex(ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, color.w * C::LIST_HIGHLIGHT_FILL_ALPHA)));
		drawList->AddRect(min, max, ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, color.w * C::FEATURE_ROW_EDIT_ALPHA)),
			radius, ImDrawFlags_None, C::CONTROL_OUTLINE_WIDTH * Util::GetUIScale());
		for (int i = first; i < drawList->VtxBuffer.Size; ++i) {
			auto& vertex = drawList->VtxBuffer[i];
			const float x = vertex.pos.x;
			const float strength = x < peak ? std::lerp(0.5f, 1.0f, ImSaturate((x - min.x) / std::max(1.0f, fade))) :
			                                  ImSaturate((max.x - x) / std::max(1.0f, max.x - peak));
			const auto alpha = static_cast<ImU32>(static_cast<float>(vertex.col >> IM_COL32_A_SHIFT) * strength);
			vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
		}
		background.Merge(drawList);
	}
	RenderRowContextMenu(feat);

	// Drawn first, so a long name cannot push the lock past the edge of the list.
	const bool showLock = isLoaded || Feature::IsFeatureReplaced(featureName, Feature::ReplacementState::Effective);
	if (const auto lock = showLock ? Feature::FindSettingsLock(featureName) : Feature::SettingsLock{}) {
		{
			const float height = ImGui::GetTextLineHeight();
			const Icons::GlyphRef glyph = Icons::TI(ICON_TI_LOCK);
			Icons::FontGuard lockFont(glyph, ThemeManager::Constants::FEATURE_ROW_PIN_SCALE);
			const ImVec2 lockBox(ImGui::CalcTextSize(glyph.utf8).x, height);
			ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
			const ImVec2 origin(ImGui::GetCursorScreenPos().x, rowTop + (rowHeight - height) * 0.5f);
			ImGui::SetCursorScreenPos(origin);
			ImGui::Dummy(lockBox);
			ImGui::GetWindowDrawList()->AddText(Icons::GetCenteredGlyphPos(origin, lockBox, glyph.utf8),
				ImGui::GetColorU32(Util::Colors::GetWarning()), glyph.utf8);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(I18n::GetSingleton()->Format("menu.features.controlled_by", { { "owner", lock.owner->GetDisplayName() } }, "Controlled by {owner}").c_str());
			ImGui::TextUnformatted(lock.reason);
		}
	}

	if (showVersions && globals::menu->GetSettings().FeatureListSort == Menu::FeatureSortMode::Alphabetical) {
		if (const auto icon = Util::GetCategoryIcon(feat->GetCategory())) {
			ImGui::SameLine();
			const float iconSize = ImGui::GetTextLineHeight();
			ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, rowTop + (rowHeight - iconSize) * 0.5f));
			ImGui::Image(icon, ImVec2(iconSize, iconSize));
		}
	}

	// Display the stage marker behind the name, regardless of loaded state
	if (const auto stage = feat->GetReleaseStage(); stage != Feature::ReleaseStage::Release) {
		MenuFonts::FontRoleGuard badgeFont(Menu::FontRole::Subtext);
		BrowserUI::InlineBadge(stage == Feature::ReleaseStage::Alpha ? T("menu.features.badge_alpha", "Alpha") : T("menu.features.badge_beta", "Beta"),
			Feature::GetReleaseStageColor(stage), rowHeight, rowTop);
	}

	// Indicator icons stack after the name and badge: a standard gap before the first, a space between the rest
	const float lineHeight = ImGui::GetTextLineHeight();
	const float spaceWidth = ImGui::CalcTextSize(" ").x;
	bool firstIcon = true;
	const auto nextIconBox = [&](float width) {
		ImGui::SameLine(0.0f, firstIcon ? -1.0f : spaceWidth);
		firstIcon = false;
		const ImVec2 origin(ImGui::GetCursorScreenPos().x, rowTop + (rowHeight - lineHeight) * 0.5f);
		ImGui::SetCursorScreenPos(origin);
		ImGui::Dummy(ImVec2(width, lineHeight));
		return origin;
	};
	const auto indicatorDot = [&](ImU32 color, bool filled) {
		const float radius = lineHeight * ThemeManager::Constants::SCENE_INDICATOR_RADIUS_RATIO;
		const ImVec2 origin = nextIconBox(radius * 2.0f);
		Util::DrawIconCircle(ImVec2(origin.x + radius, origin.y + lineHeight * 0.5f), radius, color, filled);
	};

	// Favorites are pinned at the top of the list, marked by a pin
	if (isLoaded && globals::state->IsFeatureFavorite(featureName)) {
		const Icons::GlyphRef pin = Icons::TI(ICON_TI_PIN);
		Icons::FontGuard pinFont(pin, ThemeManager::Constants::FEATURE_ROW_PIN_SCALE);
		const ImVec2 pinBox(ImGui::CalcTextSize(pin.utf8).x, lineHeight);
		const ImVec2 origin = nextIconBox(pinBox.x);
		ImGui::GetWindowDrawList()->AddText(Icons::GetCenteredGlyphPos(origin, pinBox, pin.utf8),
			ImGui::GetColorU32(Util::Colors::GetAccent()), pin.utf8);
	}

	// A feature only authored for other scenes still gets a hollow dot, so its settings stay discoverable.
	if (auto* sceneManager = globals::sceneSettingsManager; sceneManager->HasAnySceneEntriesForFeature(featureName)) {
		const bool applying = sceneManager->IsFeatureOverridingBase(featureName);
		indicatorDot(ImGui::GetColorU32(Util::Colors::GetInfo()), applying);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(applying ?
									   T("menu.features.scene_indicator_overriding",
										   "Scene Manager is overriding settings here. Blue settings show its values.") :
									   T("menu.features.scene_indicator_configured",
										   "Has Scene Manager settings for other times, weathers or locations."));

		if (sceneManager->HasSketches(featureName)) {
			indicatorDot(ImGui::GetColorU32(Util::Colors::GetSuccess()), true);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("menu.features.scene_indicator_sketched",
					"Has settings sketched over the Scene Manager's values. They revert once you leave this feature."));
		}
	}
	ImGui::PopID();
}

void FeatureListRenderer::ListMenuVisitor::RenderRowContextMenu(Feature* feat) const
{
	if (!ImGui::BeginPopupContextItem("##RowMenu"))
		return;

	{
		MenuFonts::FontRoleGuard menuFont(Menu::FontRole::Body);
		auto* state = globals::state;
		const auto featureName = feat->GetShortName();
		const bool isLoaded = feat->loaded;
		const bool isDisabled = state->IsFeatureDisabled(featureName);

		const bool isFavorite = state->IsFeatureFavorite(featureName);
		if (ImGui::MenuItem(isFavorite ? T("menu.features.unpin", "Unpin") : T("menu.features.pin", "Pin to Top"), nullptr, false, isLoaded))
			ToggleFavorite(feat);
		if (!isLoaded)
			Util::AddTooltip(T("menu.features.pin_needs_loaded", "Only loaded features can be pinned"), Util::kTooltipWhenDisabled);

		if (SceneSettingsUI::CanEditFeaturePage(feat)) {
			const bool editing = SceneSettingsUI::IsFeatureToolbarOpen(featureName);
			if (ImGui::MenuItem(T("feature.scene_manager.name", "Scene Manager"), nullptr, editing, isLoaded && !isDisabled)) {
				if (editing)
					SceneSettingsUI::HideFeaturePageEditing(featureName);
				else {
					globals::menu->SelectFeatureMenu(featureName);
					SceneSettingsUI::BeginFeaturePageEditing(feat);
				}
			}
		}

		// Row actions always target the entire feature.
		const bool canRestore = isLoaded && (!isDisabled || feat->HasCustomBootUI()) && feat->UsesMainSettings();
		const auto status = state->GetSettingsStatus(feat);
		if (ImGui::MenuItem(T("menu.features.restore_defaults", "Restore Defaults"), nullptr, false,
				canRestore && status.restoreDefaults)) {
			globals::state->RestoreFeatureLayers(feat);
		}
		Util::AddTooltip(canRestore ? T("menu.features.restore_defaults_tooltip", "Restore this feature's defaults, taking priority over Base Settings presets until you reapply them.") :
									  T("menu.features.restore_unavailable", "Only loaded features that keep their settings in the user config can be restored"),
			Util::kTooltipWhenDisabled);
		if (ImGui::MenuItem(T("menu.reapply_preset_settings", "Reapply Preset Settings"), nullptr, false,
				canRestore && status.applyPreset))
			feat->ReapplyOverrideSettings();

		if (!feat->HasCustomBootUI()) {
			if (ImGui::MenuItem(T("menu.features.load_at_boot", "Load at Boot"), nullptr, !isDisabled)) {
				const bool disabled = feat->ToggleAtBootSetting();
				logger::info("{}: {} at boot.", featureName, disabled ? "Disabled" : "Enabled");
			}
			Util::AddTooltip(T("menu.features.load_at_boot_tooltip", "Whether the game loads this feature at startup. Takes effect after a restart."));
		}

		ImGui::Separator();
		if (ImGui::MenuItem(T("menu.features.copy_name", "Copy Name")))
			ImGui::SetClipboardText(feat->GetDisplayName().c_str());
	}
	ImGui::EndPopup();
}

void FeatureListRenderer::DrawMenuVisitor::operator()(const BuiltInMenu& menu)
{
	if (ImGui::BeginChild("##FeatureConfigFrame", { 0, 0 }, true)) {
		menu.func();
	}
	ImGui::EndChild();
}

void FeatureListRenderer::DrawMenuVisitor::operator()(const std::string&)
{
	// std::unreachable() from c++23
	// you are not supposed to have selected a label!
}

void FeatureListRenderer::DrawMenuVisitor::operator()(const CategoryHeader&)
{
	// Category headers are not selectable in the right panel
	ImGui::TextDisabled("%s", T("menu.features.select_feature_left", "Please select a feature from the left."));
}

void FeatureListRenderer::DrawMenuVisitor::operator()(Feature* feat)
{
	SettingHint hint;
	const auto previousHint = std::exchange(currentSettingHint, &hint);
	const SKSE::stl::scope_exit restoreHint([previousHint]() noexcept { currentSettingHint = previousHint; });
	if (hooks && hooks->onFeatureShown)
		hooks->onFeatureShown(feat);
	const auto featureName = feat->GetShortName();
	const bool disabled = globals::state->IsFeatureDisabled(featureName);
	const bool settingsDisabled = disabled && !feat->HasCustomBootUI();
	if (feat->loaded && feat->UsesMainSettings() && !settingsDisabled && !SceneSettingsUI::IsFeaturePageEditing(feat))
		globals::menu->WatchFeatureUndo(feat);
	const auto& style = ImGui::GetStyle();
	const float railWidth = BrowserUI::IconButtonSize() + style.FramePadding.x * 2.0f;
	const bool showRail = featureName != "SceneManager";
	ImGui::PushID(featureName.c_str());
	if (ImGui::BeginChild("##FeatureConfigFrame", ImVec2(0, 0), true,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
		const float width = std::max(ImGui::GetFontSize(), ImGui::GetContentRegionAvail().x - (showRail ? railWidth + style.ItemSpacing.x : 0.0f));
		if (ImGui::BeginChild("##FeaturePageContent", ImVec2(width, 0), false,
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground)) {
			if (showRail)
				RenderFeatureHeader(feat, feat->loaded);
			SceneSettingsUI::DrawFeaturePageControls(feat, !settingsDisabled && feat->loaded);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(style.ItemSpacing.x, 0.0f));
			const bool settingsVisible = ImGui::BeginChild("##FeatureSettingsScroll", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
			ImGui::PopStyleVar();
			if (settingsVisible) {
				if (!showRail) {
					const auto start = ImGui::GetCursorPos();
					RenderFeatureHeader(feat, feat->loaded);
					const auto afterHeader = ImGui::GetCursorPos();
					ImGui::SetCursorPos(ImVec2(start.x + ImGui::GetContentRegionAvail().x - BrowserUI::IconButtonSize() - style.FramePadding.x,
						start.y + style.FramePadding.y));
					RenderFavoriteButton(feat);
					ImGui::SetCursorPos(afterHeader);
				}
				RenderFeatureSettings(feat, disabled, feat->loaded, !feat->failedLoadedMessage.empty());
			}
			ImGui::EndChild();
		}
		ImGui::EndChild();
		if (showRail) {
			ImGui::SameLine();
			RenderFeatureActions(feat, settingsDisabled, feat->loaded);
		}
	}
	ImGui::EndChild();
	ImGui::PopID();
	DrawConstraintWarningDialog(pendingFeatureSelection);
}

void FeatureListRenderer::DrawMenuVisitor::RenderFeatureHeader(Feature* feat, bool loaded)
{
	auto [description, details] = feat->GetFeatureSummary();
	const auto stage = feat->GetReleaseStage();
	const auto featureName = feat->GetShortName();
	const bool showCost = loaded && feat != &globals::features::csEditor && !globals::state->IsFeatureDisabled(featureName);
	const float costChipWidth = showCost ? ProfilingRenderer::MeasureFeatureCostChip(featureName) : 0.0f;

	// The cost chip follows the title, or drops under it when the title leaves no room
	const auto drawToolbar = [&](const FeatureHeaderSlot& slot) {
		if (costChipWidth <= 0.0f)
			return 0.0f;
		const auto& style = ImGui::GetStyle();
		const float iconSize = ImGui::GetFrameHeight();
		const bool ownRow = slot.trailingX - slot.titleMin.x + costChipWidth > slot.availableWidth;
		ImGui::SetCursorScreenPos(ownRow ? slot.belowTitle : ImVec2(slot.trailingX, slot.titleMin.y + slot.titleHeight - iconSize));
		ProfilingRenderer::RenderFeatureCostChip(featureName, slot.titleMin.x + slot.availableWidth + 1.0f);
		return ownRow ? iconSize + style.ItemSpacing.y * 0.5f : 0.0f;
	};

	DrawFeatureHeader(feat->GetDisplayName(), loaded && !IsUtilityFeature(feat) ? feat->version : "", description,
		stage, drawToolbar);
}

void FeatureListRenderer::DrawMenuVisitor::RenderFeatureActions(Feature* feat, bool disabled, bool loaded)
{
	const auto name = feat->GetShortName();
	const auto& style = ImGui::GetStyle();
	const float size = BrowserUI::IconButtonSize();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, style.FramePadding);
	ImGui::PushStyleColor(ImGuiCol_ChildBg, style.Colors[ImGuiCol_FrameBg]);
	const bool visible = ImGui::BeginChild("##FeatureActionRail", ImVec2(size + style.FramePadding.x * 2.0f, 0),
		ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar();
	if (visible) {
		const float actionsHeight = std::max(1.0f, ImGui::GetContentRegionAvail().y - size - style.ItemSpacing.y);
		if (ImGui::BeginChild("##FeatureActionButtons", ImVec2(0.0f, actionsHeight), ImGuiChildFlags_None,
				ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar)) {
			const auto action = [&](const char* id, Icons::GlyphRef icon, const char* label, bool enabled, bool selected, auto&& run,
									const std::optional<Util::FeatureFlipImpact::Impact>& impact = std::nullopt) {
				ImGui::BeginDisabled(!enabled);
				if (BrowserUI::IconButton(id, icon, nullptr, selected,
						impact ? ImGui::GetColorU32(FlipImpactDisplay::Color(impact->tier)) : 0))
					run();
				ImGui::EndDisabled();
				if (impact) {
					const auto details = FlipImpactDisplay::Tooltip(*impact);
					DrawFeatureActionHint(label, details.c_str(), false, FlipImpactDisplay::Color(impact->tier));
				} else {
					DrawFeatureActionHint(label);
				}
			};
			if (!feat->IsAlwaysEnabled() && !feat->HasCustomBootUI())
				action("##Boot", Icons::TI(ICON_TI_BULB), T("menu.features.enable_at_boot", "Enable at Boot"), true, !disabled, [&] { feat->ToggleAtBootSetting(); }, FlipImpactDisplay::Of(*feat));
			RenderFavoriteButton(feat);
			auto* manager = globals::sceneSettingsManager;
			if (SceneSettingsUI::CanEditFeaturePage(feat))
				action("##Scene", Icons::TI(ICON_TI_STACK_2), T("feature.scene_manager.name", "Scene Manager"), loaded && !disabled,
					SceneSettingsUI::IsFeaturePageEditing(feat), [&] {
						if (SceneSettingsUI::IsFeaturePageEditing(feat))
							SceneSettingsUI::HideFeaturePageEditing();
						else
							SceneSettingsUI::BeginFeaturePageEditing(feat);
					});
			if (!SceneSettingsUI::IsFeaturePageEditing(feat) && manager->HasCurrentSceneSettingsForFeature(name)) {
				bool active = !manager->IsFeaturePaused(name);
				const auto origin = ImGui::GetCursorPos();
				const ImVec2 toggleSize(size, size * ThemeManager::Constants::FEATURE_SCENE_TOGGLE_HEIGHT_RATIO);
				ImGui::SetCursorPosY(origin.y + (size - toggleSize.y) * 0.5f);
				if (Util::FeatureToggle("##PauseSceneSettings", &active, toggleSize))
					manager->SetFeaturePaused(name, !active);
				DrawFeatureActionHint(T("menu.features.scene_specific_settings", "Active Scene Settings"), active ?
																											   T("menu.features.scene_active_tooltip", "Active - click to pause") :
																											   T("menu.features.scene_paused_tooltip", "Paused - click to resume"));
				ImGui::SetCursorPos(ImVec2(origin.x, origin.y + size + style.ItemSpacing.y));
			}
			const bool page = feat->HasScopedDefaultSettings() && !ImGui::GetIO().KeyShift;
			const auto status = globals::state->GetSettingsStatus(feat, page);
			if (feat->UsesMainSettings()) {
				action("##Defaults", SettingsActionIcons::kRestoreDefaults, page ? T("menu.features.restore_defaults_tab", "Restore Defaults (Tab)") : T("menu.features.restore_defaults", "Restore Defaults"),
					loaded && !disabled && status.restoreDefaults,
					false, [&] { globals::state->RestoreFeatureLayers(feat, page); });
				action("##RestoreSaved", SettingsActionIcons::kRestoreSaved, page ? T("menu.features.restore_saved_tab", "Restore Saved Settings (Tab)") : T("menu.restore_settings", "Restore Saved Settings"),
					loaded && !disabled && status.restoreSaved,
					false, [&] {
						if (page)
							feat->RestoreCurrentPageSavedSettings();
						else
							globals::state->RestoreSavedFeatureSettings(feat);
					});
			}
			const auto pageKeys = page ? feat->GetCurrentPageSettingKeys() : std::vector<std::string>{};
			if (feat->UsesMainSettings())
				action("##ApplyBaseline", SettingsActionIcons::kReapplyOverride, page ? T("menu.features.reapply_preset_tab", "Reapply Preset Settings (Tab)") : T("menu.reapply_preset_settings", "Reapply Preset Settings"),
					loaded && !disabled && status.applyPreset,
					false, [&] {
						if (page)
							feat->ReapplyCurrentPageOverrideSettings();
						else
							feat->ReapplyOverrideSettings();
					});
			if (SceneSettingsUI::IsFeaturePageEditing(feat)) {
				action("##ExportCS", SceneActionIcons::kExport, T("cs_editor.export_preset", "Export Preset..."),
					loaded && !disabled, false, [&] {
						if (manager->HasPendingContextEdit())
							SceneSettingsUI::WarnPendingContextEdit();
						else
							PresetExportPanel::OpenCS(name, page ? std::optional{ pageKeys } : std::nullopt);
					});
			} else if (feat->UsesMainSettings()) {
				action("##ExportBaseline", SceneActionIcons::kExport, T("cs_editor.export_preset", "Export Preset..."),
					loaded && !disabled, false, [&] { PresetExportPanel::OpenBaseline(name, page ? std::optional{ pageKeys } : std::nullopt); });
			}
		}
		ImGui::EndChild();
		const bool showInformation = globals::menu->GetSettings().ShowSettingInformation;
		const bool hasHint = showInformation && currentSettingHint && !currentSettingHint->message.empty();
		auto informationColor = hasHint ? Util::Colors::GetInfo() : style.Colors[ImGuiCol_TextDisabled];
		if (!showInformation)
			informationColor.w *= style.DisabledAlpha * style.DisabledAlpha;
		const ImU32 iconColor = ImGui::GetColorU32(informationColor);
		const bool toggleInformation = showInformation ?
		                                   BrowserUI::IconButton("##SettingInformation", Icons::TI(ICON_TI_EXCLAMATION_CIRCLE), nullptr, false, iconColor) :
		                                   BrowserUI::PaintedIconButton("##SettingInformation", DrawDisabledSettingInformationIcon, iconColor, nullptr);
		if (toggleInformation)
			globals::state->SetSettingInformationVisible(!showInformation);
		if (showInformation && hasHint) {
			DrawFeatureActionHint(nullptr, currentSettingHint->message.c_str(), true);
		} else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
			DrawFeatureActionHint(nullptr, showInformation ? T("menu.features.setting_information_hint", "Click to hide setting messages.") : T("menu.features.setting_information_disabled", "Setting messages disabled. Click to show them."), true);
		}
	}
	ImGui::EndChild();
}

void FeatureListRenderer::SetSettingHint(std::string message)
{
	if (!currentSettingHint)
		return;
	*currentSettingHint = { std::move(message) };
}

void FeatureListRenderer::DrawFeatureBody(Feature* feat)
{
	assert(feat && feat->loaded);

	if (const auto* note = Feature::FindPartialReplacementNote(feat->GetShortName()))
		ImGui::TextWrapped("%s", note);

	const ImVec2 cursorPosBefore = ImGui::GetCursorPos();
	{
		SceneWidgetInterceptor::Scope baselineScope({ .feature = feat, .baseline = true });
		// ImGui raises this flag for any value edit; set only inside the call, it means this feature changed.
		// Buttons that rewrite settings (a reset, a preset) raise no flag, so a finished click is checked instead.
		const auto& context = *ImGui::GetCurrentContext();
		const bool editedBefore = context.ActiveIdHasBeenEditedThisFrame;
		SettingReveal::BeginFeatureBody(feat);
		feat->DrawSettings();
		if (feat->HasDebugSection())
			feat->DrawDebugSection();
		SettingReveal::EndFeatureBody();
		if (feat->UsesMainSettings()) {
			auto* state = globals::state;
			const bool edited = !editedBefore && context.ActiveIdHasBeenEditedThisFrame;
			const bool interactionEnded = Util::InteractionEndedThisFrame();
			if (interactionEnded) {
				// Those buttons also bypass the interceptor, so the scene layer's cached apply document must
				// take their values before anything replays it.
				globals::sceneSettingsManager->CaptureExternalFeatureChanges(feat);
			}
			// Diffed only once an edit settles (a release, or a middle-click reset that never activates), so an edit back to the saved value clears it.
			if (interactionEnded || (edited && !context.ActiveId))
				state->CheckFeatureSettingsChanged(feat);
			else if (edited)
				state->MarkSettingsChanged();
			if (interactionEnded)
				state->InvalidateEditsUnderBaselines(feat);
		}
	}
	const ImVec2 cursorPosAfter = ImGui::GetCursorPos();

	DetectReactiveConstraints();

	const float cursorEpsilon = 0.1f;
	bool cursorMoved = (std::abs(cursorPosAfter.x - cursorPosBefore.x) > cursorEpsilon ||
						std::abs(cursorPosAfter.y - cursorPosBefore.y) > cursorEpsilon);
	if (!cursorMoved) {
		ImGui::TextColored(globals::menu->GetSettings().Theme.StatusPalette.Disable, "%s", T("menu.features.no_settings_available", "There are no settings available for this feature."));
	}
}

void FeatureListRenderer::DrawMenuVisitor::RenderFeatureSettings(Feature* feat, bool isDisabled, bool isLoaded, bool hasFailedMessage)
{
	auto& themeSettings = globals::menu->GetSettings().Theme;

	if (feat->HasCustomBootUI() && feat->installed && !isLoaded) {
		feat->DrawUnloadedUI();
		return;
	}
	if (!isLoaded && Feature::IsFeatureReplaced(feat->GetShortName(), Feature::ReplacementState::Effective)) {
		if (const auto lock = Feature::FindSettingsLock(feat->GetShortName())) {
			ImGui::TextWrapped("%s", lock.reason);
			return;
		}
	}
	if (isDisabled && !feat->HasCustomBootUI()) {
		BrowserUI::EmptyState(T("menu.features.settings_hidden_disabled", "Feature settings are hidden because this feature is disabled at boot."),
			T("menu.features.enable_at_boot_hint", "Load it at boot to use it the next time the game starts."));
		ImGui::Spacing();
		const char* label = T("menu.features.enable_at_boot", "Enable at Boot");
		const float width = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - width) * 0.5f));
		const auto impact = FlipImpactDisplay::Of(*feat);
		if (impact)
			ImGui::PushStyleColor(ImGuiCol_Text, FlipImpactDisplay::Color(impact->tier));
		const bool bootToggled = Util::Button(label);
		if (impact) {
			ImGui::PopStyleColor();
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(FlipImpactDisplay::Tooltip(*impact).c_str());
		}
		if (bootToggled)
			feat->ToggleAtBootSetting();
	} else if (const auto unavailableMessage = feat->GetUnavailableMessage()) {
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", unavailableMessage);
		ImGui::PopTextWrapPos();
	} else {
		if (isLoaded) {
			SceneLayerHeader::DrawPresetHandoff(feat->GetShortName());
			if (SceneSettingsUI::IsFeaturePageEditing(feat))
				SceneSettingsUI::DrawFeaturePageBody(feat);
			else
				DrawFeatureBody(feat);
		} else {
			if (FeatureIssues::IsObsoleteFeature(feat->GetShortName())) {
				feat->DrawUnloadedUI();
			} else if (!feat->conflictMessage.empty()) {
				ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s", feat->conflictMessage.c_str());
			} else if (feat->installed) {
				ImGui::Text("%s", T("menu.features.available_after_restart", "This feature will be available after restart."));
			} else {
				feat->DrawUnloadedUI();
				if (!feat->GetFeatureModLink().empty()) {
					ImGui::Spacing();
					auto featureModLink = feat->GetFeatureModLink();
					const auto downloadText = std::vformat(
						T("menu.features.download_link", "Click here to download this feature ({})"), std::make_format_args(featureModLink));
					if (Util::RoundedSelectable(downloadText.c_str(), false)) {
						ShellExecuteA(NULL, "open", featureModLink.c_str(), NULL, NULL, SW_SHOWNORMAL);
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("%s", T("menu.features.download_tooltip", "Download the feature from the mod page."));
					}
				}
			}
		}
	}

	if (hasFailedMessage && feat->DrawFailLoadMessage() && !FeatureIssues::IsObsoleteFeature(feat->GetShortName())) {
		ImGui::Spacing();
		Util::SeparatorTextWithFont(T("menu.features.error_header", "Error"), Menu::FontRole::Subheading);
		ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", feat->failedLoadedMessage.c_str());
	}
}

void FeatureListRenderer::DrawMenuVisitor::RenderUseBaselinesButton(Feature* feat)
{
	const float size = ImGui::GetFrameHeight();
	{
		auto style = Util::TransparentIconButtonStyle();
		if (Util::LabeledButton("##UseBaselines", Icons::TI(ICON_TI_STACK_2), ImVec2(size, size)))
			globals::state->ClearFeatureEditsUnderBaselines(feat);
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T("menu.features.use_baselines_tooltip",
							  "Use Base Settings preset values: your changes override settings your Base Settings presets set. "
							  "Click to drop those changes and use the presets' values. Your other changes stay."));
	}
}

void FeatureListRenderer::DrawMenuVisitor::RenderRestoreDefaultsButton(Feature* feat)
{
	const float size = ImGui::GetFrameHeight();
	{
		auto style = Util::TransparentIconButtonStyle();
		if (Util::LabeledButton("##RestoreDefaults", SettingsActionIcons::kRestoreDefaults, ImVec2(size, size))) {
			// Restored defaults remain personal values above enabled Base Settings.
			globals::state->RestoreFeatureLayers(feat);
		}
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T("menu.features.restore_defaults_tooltip", "Restore this feature's defaults, taking priority over Base Settings presets until you reapply them."));
	}
}

void FeatureListRenderer::DrawMenuVisitor::RenderFavoriteButton(Feature* feat)
{
	const auto featureName = feat->GetShortName();
	const bool isFavorite = globals::state->IsFeatureFavorite(featureName);
	const Util::DisableGuard disabled(!feat->loaded);
	if (BrowserUI::IconButton("##Favorite", Icons::TI(ICON_TI_PIN), nullptr, false,
			ImGui::GetColorU32(isFavorite ? Util::Colors::GetAccent() : Util::Colors::GetSecondary())))
		if (globals::state->SetFeatureFavorite(featureName, !isFavorite))
			globals::menu->SelectFeatureMenu(featureName);
	DrawFeatureActionHint(isFavorite ? T("menu.features.remove_from_favorites", "Unpin Feature") : T("menu.features.add_to_favorites", "Pin Feature"));
}

void FeatureListRenderer::DrawConstraintWarningDialog(std::string& pendingFeatureSelection)
{
	if (!g_reactiveWarningShow) {
		return;
	}

	constexpr const char* popupId = "###SettingChangeWarning";
	const std::string popupTitle = fmt::format("{}{}", T("menu.features.setting_change_warning_title", "Setting Change Warning"), popupId);

	// OpenPopup is idempotent while the popup is already open, so calling it
	// every frame while the flag is set is safe and ensures we don't miss the
	// one-frame window where ImGui expects it.
	ImGui::OpenPopup(popupId);

	// Center the popup (ImGuiCond_Always matches the Clear Cache dialog pattern)
	ImVec2 center = ImGui::GetMainViewport()->GetCenter();
	ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));

	if (Util::BeginPopupModalWithRoundedClose(popupTitle.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::TextWrapped("%s", T("menu.features.settings_adjusted_warning", "Some of your settings have been automatically adjusted due to feature incompatibilities."));
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		std::string navigationTarget;  // Set on a link click so the table and popup still end cleanly.

		// Table columns: Impacted Feature | Setting | Constrained By | Forced To
		if (ImGui::BeginTable("##ReactiveConstraintTable", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
			ImGui::TableSetupColumn(T("menu.features.col_impacted_feature", "Impacted Feature"), ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn(T("menu.features.col_setting", "Setting"), ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn(T("menu.features.col_constrained_by", "Constrained By"), ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn(T("menu.features.col_forced_to", "Forced To"), ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableHeadersRow();

			size_t rowIndex = 0;
			for (const auto& [settingId, result] : g_reactiveWarningConstraints) {
				ImGui::TableNextRow();

				// --- Column 0: Impacted Feature (clickable -> navigate to that feature) ---
				ImGui::TableSetColumnIndex(0);
				{
					// Look up the display name of the target feature from its short name
					std::string targetDisplayName = settingId.featureShortName;
					for (auto* f : Feature::GetFeatureList()) {
						if (f->GetShortName() == settingId.featureShortName) {
							targetDisplayName = f->GetDisplayName();
							break;
						}
					}
					if (ImGui::Selectable(fmt::format("{}##imp{}", targetDisplayName, rowIndex).c_str())) {
						navigationTarget = settingId.featureShortName;
						break;
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text(T("menu.features.click_to_navigate", "Click to navigate to %s"), targetDisplayName.c_str());
					}
				}

				// --- Column 1: Setting name ---
				ImGui::TableSetColumnIndex(1);
				ImGui::Text("%s", settingId.settingPath.c_str());

				// --- Column 2: Constrained By (source features, clickable) ---
				ImGui::TableSetColumnIndex(2);
				if (!result.sources.empty()) {
					if (ImGui::Selectable(fmt::format("{}##src{}", result.sources[0].featureName, rowIndex).c_str())) {
						navigationTarget = result.sources[0].featureShortName;
						break;
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text(T("menu.features.click_to_navigate", "Click to navigate to %s"), result.sources[0].featureName.c_str());
						if (result.sources.size() > 1) {
							ImGui::Separator();
							for (size_t i = 1; i < result.sources.size(); ++i) {
								ImGui::Text(T("menu.features.also_feature", "Also: %s"), result.sources[i].featureName.c_str());
							}
						}
						ImGui::Separator();
						ImGui::Text("%s", result.sources[0].reason.c_str());
					}
				}

				// --- Column 3: Forced value ---
				ImGui::TableSetColumnIndex(3);
				ImGui::Text("%s", FeatureConstraints::FormatConstraintValue(result.forcedValue).c_str());

				rowIndex++;
			}

			ImGui::EndTable();
		}

		if (!navigationTarget.empty()) {
			pendingFeatureSelection = navigationTarget;
			g_reactiveWarningShow = false;
			g_reactiveWarningConstraints.clear();
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			return;
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		ImGui::TextWrapped(
			"%s",
			T("menu.features.constraints_explanation",
				"These settings are disabled in their respective feature menus while the constraints are active. "
				"Adjust the constraining features to remove them."));

		ImGui::Spacing();

		// "Don't show again" checkbox -- same pattern as Clear Cache dialog
		ImGui::Checkbox(T("menu.features.dont_show_warning", "Don't show this warning again"), &g_dontShowAgainCheckbox);

		ImGui::Spacing();

		// Centered OK button
		const float buttonWidth = ThemeManager::Constants::POPUP_BUTTON_WIDTH * Util::GetUIScale();
		const float windowWidth = ImGui::GetWindowWidth();
		const float offset = (windowWidth - buttonWidth) * 0.5f;
		if (offset > 0)
			ImGui::SetCursorPosX(offset);

		if (Util::Button(T("menu.features.ok_button", "OK"), ImVec2(buttonWidth, 0))) {
			if (g_dontShowAgainCheckbox) {
				if (auto* menu = globals::menu) {
					menu->GetSettings().SkipConstraintWarning = true;
				}
			}
			g_reactiveWarningShow = false;
			g_reactiveWarningConstraints.clear();
			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();
	} else {
		// Popup was closed externally (e.g. clicked outside), reset state
		g_reactiveWarningShow = false;
		g_reactiveWarningConstraints.clear();
	}
}

std::uint32_t FeatureListRenderer::GetFilterBits(Feature* feat)
{
	auto* sceneManager = globals::sceneSettingsManager;
	const auto shortName = feat->GetShortName();
	std::uint32_t bits = 0;
	if (feat->loaded && globals::state->IsFeatureFavorite(shortName))
		bits |= FeatureListFilter::kFavorites;
	if (globals::state->HasUserEdits(feat))
		bits |= FeatureListFilter::kModified;
	if (sceneManager && sceneManager->HasAnySceneEntriesForFeature(shortName))
		bits |= FeatureListFilter::kScene;
	if (feat->GetReleaseStage() != Feature::ReleaseStage::Release)
		bits |= FeatureListFilter::kPreRelease;
	if (!feat->loaded)
		bits |= FeatureListFilter::kUnloaded;
	if (SceneSettingsUI::CanEditFeaturePage(feat))
		bits |= FeatureListFilter::kSceneEditable;
	return bits;
}

bool FeatureListRenderer::PassesFilter(std::uint32_t bits, std::uint32_t filter)
{
	const std::uint32_t required = filter & FeatureListFilter::kKnown;
	return (bits & required) == required;
}

void FeatureListRenderer::ToggleFavorite(Feature* feat)
{
	const auto name = feat->GetShortName();
	globals::state->SetFeatureFavorite(name, !globals::state->IsFeatureFavorite(name));
}

void FeatureListRenderer::RenderSortPopup(const char* popupId)
{
	if (!ImGui::BeginPopup(popupId))
		return;
	auto& menuSettings = globals::menu->GetSettings();

	using enum Menu::FeatureSortMode;
	auto& sort = menuSettings.FeatureListSort;
	if (ImGui::MenuItem(T("menu.features.sort_by_category", "By Category"), nullptr, sort == Category))
		globals::state->SetFeatureListSort(false);
	if (ImGui::MenuItem(T("menu.features.sort_alphabetically", "Alphabetical"), nullptr, sort == Alphabetical))
		globals::state->SetFeatureListSort(true);
	ImGui::Separator();
	auto& filter = menuSettings.FeatureListFilter;
	if (ImGui::MenuItem(T("feature.scene_manager.name", "Scene Manager"), nullptr, (filter & FeatureListFilter::kSceneEditable) != 0))
		filter ^= FeatureListFilter::kSceneEditable;

	ImGui::EndPopup();
}

void FeatureListRenderer::RenderFilterPopup(const char* popupId)
{
	if (!ImGui::BeginPopup(popupId))
		return;
	struct FilterCounts
	{
		int favorites = 0, modified = 0, scene = 0, preRelease = 0, unloaded = 0;
	} counts;
	globals::state->PrimeUserEdits();
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature->IsInMenu() || feature->IsHiddenUnreleased())
			continue;
		const auto bits = GetFilterBits(feature);
		counts.favorites += (bits & FeatureListFilter::kFavorites) != 0;
		counts.modified += (bits & FeatureListFilter::kModified) != 0;
		counts.scene += (bits & FeatureListFilter::kScene) != 0;
		counts.preRelease += (bits & FeatureListFilter::kPreRelease) != 0;
		counts.unloaded += (bits & FeatureListFilter::kUnloaded) != 0;
	}
	auto& menuSettings = globals::menu->GetSettings();

	auto& filter = menuSettings.FeatureListFilter;
	struct Item
	{
		std::uint32_t bit;
		int count;
		const char* label;
		const char* tooltip;
	};
	const Item items[] = {
		{ FeatureListFilter::kFavorites, counts.favorites, T("menu.features.filter_label_favorites", "Pinned"),
			T("menu.features.filter_favorites", "Pinned features") },
		{ FeatureListFilter::kModified, counts.modified, T("menu.features.filter_label_modified", "Modified"),
			T("menu.features.filter_modified", "Modified: settings differ from defaults and your Base Settings presets") },
		{ FeatureListFilter::kScene, counts.scene, T("menu.features.filter_label_scene", "Scene"),
			T("menu.features.filter_scene", "Scene: has Scene Manager settings") },
		{ FeatureListFilter::kPreRelease, counts.preRelease, T("menu.features.filter_label_pre_release", "Pre-release"),
			T("menu.features.filter_pre_release", "Pre-release: alpha and beta features") },
		{ FeatureListFilter::kUnloaded, counts.unloaded, T("menu.features.filter_label_unloaded", "Unloaded"),
			T("menu.features.filter_unloaded", "Unloaded: missing, failed, or disabled at boot. Only these are listed while it is on") },
	};
	// Filters combine, so toggling one leaves the popup open
	ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
	for (const auto& item : items) {
		const bool active = (filter & item.bit) != 0;
		const std::string countText = std::to_string(item.count);
		// A filter with nothing to show stays greyed unless it is on, so it can still be turned off
		if (ImGui::MenuItem(item.label, countText.c_str(), active, item.count > 0 || active))
			filter ^= item.bit;
		Util::AddTooltip(item.tooltip, Util::kTooltipWhenDisabled);
	}
	ImGui::PopItemFlag();

	ImGui::Separator();
	if (ImGui::MenuItem(T("menu.features.clear_filter_chips", "Clear filters"), nullptr, false, (filter & FeatureListFilter::kKnown) != 0))
		filter = 0;
	ImGui::EndPopup();
}
