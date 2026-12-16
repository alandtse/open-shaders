#pragma once

#include <format>
#include <string>
#include <string_view>

namespace Util
{
	/** @brief Preserves native menu item shortcuts, checkmarks and navigation with a themed rounded highlight. */
	bool RoundedMenuItem(const char* label, const char* shortcut = nullptr, bool selected = false, bool enabled = true);

	/** @brief Shows the formatted default and restores the exact float when selected. */
	inline bool MenuItemResetFloat(const char* a_caption, float& a_value, float a_default, std::string_view a_defaultText, bool a_enabled = true)
	{
		const std::string label = std::format("{} ({})", a_caption, a_defaultText);
		if (!RoundedMenuItem(label.c_str(), nullptr, false, a_enabled))
			return false;
		a_value = a_default;
		return true;
	}
}
