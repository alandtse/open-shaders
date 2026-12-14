#pragma once

#include <algorithm>
#include <cmath>

namespace ShadowmapCascadeBias
{
	/** @brief Distinct depth values of the D16 sun shadow map. */
	inline constexpr float kDepthSteps = 65536.0f;
	/** @brief Bias granularity; it keeps a cascade refit from rebuilding rasterizer states every frame. */
	inline constexpr int kBiasRounding = 4;

	/** @brief Converts a bias in game units into D3D DepthBias steps for a cascade spanning depthRange units. */
	inline int DepthBiasSteps(float offset, float depthRange)
	{
		const float fraction = std::min(offset / depthRange, 1.0f);
		const int steps = static_cast<int>(std::lround(fraction * kDepthSteps / kBiasRounding)) * kBiasRounding;
		return std::max(steps, kBiasRounding);
	}
}
