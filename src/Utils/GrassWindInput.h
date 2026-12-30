#pragma once

#include "Globals.h"

#include <algorithm>

namespace Util
{
	/** @brief Vanilla RunGrass wave timer before the material-specific period. */
	inline float GrassWindPhase()
	{
		constexpr float kTimeScale = 0.0016666667f, kPhaseScale = 6.2831802f;
		return globals::game::smState->timerValues[4] * kTimeScale * kPhaseScale;
	}

	/** @brief Engine grass wind amount including the game setting multiplier. */
	inline float GrassWindIntensity()
	{
		static const auto* amount = reinterpret_cast<const float*>(REL::VariantID(527802, 414753, 0x34240B8).address());
		static const auto* multiplier = reinterpret_cast<const float*>(REL::VariantID(513337, 391112, 0x1ED3E48).address());
		constexpr float kMaximumWind = 60.0f;
		return std::min(*amount, kMaximumWind) * *multiplier;
	}
}
