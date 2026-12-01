#pragma once
#include <cstdint>

namespace NRDRendering
{
	/** @brief Reports available system and local GPU memory around resource allocation. */
	void LogMemory(const char* phase, uint32_t width, uint32_t height);
}
