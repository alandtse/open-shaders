#pragma once

#include "Globals.h"

#include <algorithm>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Vanilla distance fog in the layout SceneFog.hlsli reads; all zero when the scene has none. */
	struct SceneFog
	{
		float4 parameters{};  // near distance / range, 1 / range, power, maximum
		float4 nearColor{};
		float4 farColor{};

		/** @brief Reads the current scene's fog property; render thread only. */
		static SceneFog Read()
		{
			SceneFog result{};
			if (auto* node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr) {
				if (const auto& fog = node->GetRuntimeData().fogProperty) {
					const float range = std::max(fog->farDistance - fog->nearDistance, 1.0F);
					result.parameters = float4{ fog->nearDistance / range, 1.0F / range, fog->power, fog->clamp };
					result.nearColor = float4{ fog->nearColor.red, fog->nearColor.green, fog->nearColor.blue, 0 };
					result.farColor = float4{ fog->farColor.red, fog->farColor.green, fog->farColor.blue, 0 };
				}
			}
			return result;
		}
	};
}
