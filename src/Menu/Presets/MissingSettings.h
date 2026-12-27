#pragma once

#include "BaselineManager.h"
#include "Utils/UILayout.h"

namespace PresetMissingSettings
{
	inline constexpr auto kPopup = "##MissingSettings";

	/** @brief Opens the missing settings list beside the preset metadata. */
	inline void DrawButton(bool hasMetadata, float size, auto drawIcon)
	{
		if (hasMetadata)
			Util::SameLineIfFits(size);
		if (drawIcon("##ShowMissingSettings"))
			ImGui::OpenPopup(kPopup);
	}

	/** @brief Shows the original setting paths under their localized feature names. */
	inline void DrawPopup(const BaselineManager::MissingSettings& missing, const char* title, const char* note, auto displayName)
	{
		const auto* viewport = ImGui::GetWindowViewport();
		const auto& style = ImGui::GetStyle();
		const auto buttonMax = ImGui::GetItemRectMax();
		const float center = (ImGui::GetItemRectMin().x + buttonMax.x) * 0.5f;
		const float left = viewport->WorkPos.x + style.DisplaySafeAreaPadding.x;
		const float available = std::max(1.0f, viewport->WorkSize.x - style.DisplaySafeAreaPadding.x * 2.0f);
		const float width = std::min(ImGui::GetFontSize() * ThemeManager::Constants::PRESET_MISSING_SETTINGS_WIDTH_EM, available);
		const float x = std::clamp(center - width * 0.5f, left, left + (available - width));
		const float y = buttonMax.y + style.ItemInnerSpacing.y;
		const float below = viewport->WorkPos.y + viewport->WorkSize.y - style.DisplaySafeAreaPadding.y - y;
		const float height = std::min(ImGui::GetFontSize() * ThemeManager::Constants::PRESET_MISSING_SETTINGS_MAX_HEIGHT_EM, std::max(1.0f, below));
		ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
		ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, height));
		if (!ImGui::BeginPopup(kPopup, ImGuiWindowFlags_NoMove))
			return;
		ImGui::TextUnformatted(title);
		ImGui::TextWrapped("%s", note);
		for (const auto& [featureName, paths] : missing) {
			ImGui::SeparatorText(displayName(featureName).c_str());
			for (const auto& path : paths)
				ImGui::TextWrapped("%s", path.c_str());
		}
		ImGui::EndPopup();
	}
}
