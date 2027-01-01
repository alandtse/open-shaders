#pragma once

#include <algorithm>
#include <cstdint>

namespace Util
{
	/** Share of the logical processors that shader compiles may use until the game has created its input devices. */
	inline constexpr int32_t kStartupCompileThreadDivisor = 2;

	/**
	 * @brief Number of shader compiles that may run at once.
	 *
	 * Graphics drivers start idle-priority threads that hold the module loader, so without free processors the game's start-up waits for them.
	 */
	[[nodiscard]] constexpr int32_t GetCompileThreadLimit(int32_t a_selected, int32_t a_logicalProcessors, bool a_startingUp)
	{
		return std::max(a_startingUp ? std::min(a_selected, a_logicalProcessors / kStartupCompileThreadDivisor) : a_selected, 1);
	}
}
