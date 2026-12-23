#pragma once

#include <cstdint>

namespace Util
{
	/** @brief Side length of an exterior cell in world units. */
	inline constexpr float ExteriorCellSize = 4096.0f;

	inline constexpr uint8_t kMeshLODSingleLevel = 0x80u;
}
