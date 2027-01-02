#pragma once
#include "NativeWorldClusterPolicy.h"

#include <array>
#include <cstdint>
#include <ranges>
#include <vector>

namespace DX12Native
{
	/** @brief The spheres of one frame's shadow lights, used to leave out characters that no traced shadow can involve. */
	struct CharacterLightReach
	{
		static constexpr uint32_t kMaxAgeFrames = 1;
		/** @brief Covers the movement of lights and characters while the lights of the previous frame are used. */
		static constexpr float kMotionMargin = 256.0f;

		uint32_t frame = UINT32_MAX, scope = 0;
		std::vector<WorldClusters::Sphere> lights;

		/** @brief Reports whether the lights are recent enough to leave characters out in a frame. */
		[[nodiscard]] bool Usable(uint32_t currentFrame, uint32_t currentScope) const noexcept
		{
			return frame != UINT32_MAX && scope == currentScope && currentFrame - frame <= kMaxAgeFrames;
		}

		/** @brief Reports whether a bound may touch a light; a bound without a usable size always does. */
		[[nodiscard]] bool MayReach(const std::array<float, 3>& center, float radius) const noexcept
		{
			if (!(radius > 0.0f))
				return true;
			return std::ranges::any_of(lights, [&](const auto& light) {
				const float x = light.center[0] - center[0], y = light.center[1] - center[1], z = light.center[2] - center[2];
				const float reach = light.radius + radius + kMotionMargin;
				return !(x * x + y * y + z * z > reach * reach);
			});
		}
	};
}
