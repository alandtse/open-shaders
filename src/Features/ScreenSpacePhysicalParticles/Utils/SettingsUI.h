#pragma once

#include <algorithm>
#include <cfloat>
#include <imgui.h>
#include <span>

#include "Globals.h"
#include "State.h"

namespace ScreenSpacePhysicalParticles::SettingsUI
{
	/** @brief True when developer-only diagnostics and test controls may be shown. */
	inline bool DeveloperMode()
	{
		return globals::state && globals::state->IsDeveloperMode();
	}

	/** @brief Returns the label in developer mode and null otherwise, which hides the page in Pages(). */
	inline const char* DeveloperPage(const char* a_label)
	{
		return DeveloperMode() ? a_label : nullptr;
	}

	/** @brief Draws a tab bar whose null labels are hidden, clamping a_page away from them. */
	inline void Pages(const char* a_id, int& a_page, std::span<const char* const> a_labels)
	{
		if (a_labels.empty())
			return;
		a_page = std::clamp(a_page, 0, static_cast<int>(a_labels.size()) - 1);
		if (!a_labels[a_page])
			a_page = 0;
		if (ImGui::BeginTabBar(a_id, ImGuiTabBarFlags_FittingPolicyScroll)) {
			for (int i = 0; i < static_cast<int>(a_labels.size()); ++i) {
				if (a_labels[i] && ImGui::BeginTabItem(a_labels[i])) {
					a_page = i;
					ImGui::EndTabItem();
				}
			}
			ImGui::EndTabBar();
		}
	}

	/** @brief Draws a wrapped label unless it is an ID-only "##" label, and makes the next item full width. */
	inline void Label(const char* a_label)
	{
		if (a_label[0] != '#' || a_label[1] != '#')
			ImGui::TextWrapped("%s", a_label);
		ImGui::SetNextItemWidth(-FLT_MIN);
	}

	/** @brief Labelled float slider under its own ID; true when the value changed. */
	inline bool SliderFloat(const char* a_label, float* a_value, float a_minimum, float a_maximum,
		const char* a_format = "%.3f", ImGuiSliderFlags a_flags = 0)
	{
		ImGui::PushID(a_label);
		Label(a_label);
		const bool changed = ImGui::SliderFloat("##Value", a_value, a_minimum, a_maximum, a_format, a_flags);
		ImGui::PopID();
		return changed;
	}

	/** @brief Labelled integer slider under its own ID; true when the value changed. */
	inline bool SliderInt(const char* a_label, int* a_value, int a_minimum, int a_maximum,
		const char* a_format = "%d", ImGuiSliderFlags a_flags = 0)
	{
		ImGui::PushID(a_label);
		Label(a_label);
		const bool changed = ImGui::SliderInt("##Value", a_value, a_minimum, a_maximum, a_format, a_flags);
		ImGui::PopID();
		return changed;
	}

	/** @brief Checkbox followed by a wrapped clickable label; true when the value changed. */
	inline bool Checkbox(const char* a_label, bool* a_value)
	{
		ImGui::PushID(a_label);
		ImGui::BeginGroup();
		bool changed = ImGui::Checkbox("##Enabled", a_value);
		ImGui::SameLine();
		ImGui::TextWrapped("%s", a_label);
		if (ImGui::IsItemClicked()) {
			*a_value = !*a_value;
			changed = true;
		}
		ImGui::EndGroup();
		ImGui::PopID();
		return changed;
	}
}
