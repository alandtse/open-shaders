#pragma once

#include "RE/T/TESObjectCELL.h"
#include <cstdint>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Identifies the loaded scene: the interior cell's form, or the worldspace's form for an exterior cell. */
	inline std::uint32_t GetSceneKey(const RE::TESObjectCELL& a_cell)
	{
		const auto* world = a_cell.GetRuntimeData().worldSpace;
		return a_cell.IsInteriorCell() || !world ? a_cell.GetFormID() : world->GetFormID();
	}
}
