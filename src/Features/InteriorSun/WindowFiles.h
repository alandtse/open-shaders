#pragma once

#include "Utils/StringUtils.h"

namespace InteriorSunWindows
{
	/** @brief Keep JSON files in filename order, giving the original window list first choice of each texture. */
	inline void SelectWindowFiles(std::vector<std::filesystem::path>& files)
	{
		std::erase_if(files, [](const auto& path) { return !Util::IEquals(Util::PathToUtf8(path.extension()), ".json"); });
		std::ranges::stable_partition(files, [](const auto& path) {
			return Util::IEquals(Util::PathToUtf8(path.filename()), "InteriorSunWindows.json");
		});
	}
}
