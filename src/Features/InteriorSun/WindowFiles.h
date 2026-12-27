#pragma once

#include "Utils/StringUtils.h"

namespace InteriorSunWindows
{
	/** @brief Moves the original window list to the front, so it has first choice of each texture, and keeps the rest in order. */
	inline void PutOriginalFirst(std::vector<std::filesystem::path>& files)
	{
		std::ranges::stable_partition(files, [](const auto& path) {
			return Util::IEquals(Util::PathToUtf8(path.filename()), "InteriorSunWindows.json");
		});
	}
}
