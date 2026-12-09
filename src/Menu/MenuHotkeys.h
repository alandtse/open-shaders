#pragma once

#include "Menu.h"

/** @brief One persisted hotkey; every hotkey list in the menu is derived from these rows. */
struct Menu::HotkeyBinding
{
	const char* key;                                              ///< Settings name, also the id features bind to.
	std::vector<InputCombo> Settings::* member;                   ///< Stored binding.
	bool Menu::* capturing;                                       ///< True while the settings UI records a new binding.
	void (*action)(Menu&) = nullptr;                              ///< Built-in action; null when a feature binds one.
	const char* legacyKey = nullptr;                              ///< Older settings name still read on load.
	std::vector<InputCombo> Settings::* previewMember = nullptr;  ///< Binding used instead while the CS Editor previews.
	bool swallowInImGui = true;                                   ///< Hide the key from ImGui while the menu has focus.
	bool consumesEscape = false;                                  ///< Firing it skips the Escape close handling.
};
