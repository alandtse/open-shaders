#pragma once

#include "I18n/I18n.h"

#include <cstddef>

namespace PresetCompatibility
{
	struct ConflictPrompt
	{
		const char* message;
		const char* confirmLabel;
	};

	/** @brief Matches the confirmation text to the number of presets that will be disabled. */
	inline ConflictPrompt GetConflictPrompt(std::size_t count)
	{
		if (count == 0)
			return { "", T("menu.presets.apply", "Enable Preset") };
		if (count == 1)
			return { T("menu.presets.replace_conflict", "Enabling this preset will disable the following conflicting preset:"),
				T("menu.presets.disable_single", "Disable Preset") };
		return { T("menu.presets.replace_conflicts", "Enabling this preset will disable the following conflicting presets:"),
			T("menu.presets.disable", "Disable Presets") };
	}
}
