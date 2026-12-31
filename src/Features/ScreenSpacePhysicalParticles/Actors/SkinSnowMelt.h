#pragma once
#include "../../../../features/Screen Space Physical Particles/Shaders/ScreenSpacePhysicalParticles/Actors/ActorCoatingLimits.hlsli"

#include <algorithm>
#include <cmath>

namespace ScreenSpacePhysicalParticles
{
	// ln 256: one lifetime drives the exp() decay scale to 1/256.
	inline constexpr float kDecayPerLifetime = 5.54517744448F;
	/// Stored snow below this is cleared when a surface restarts its fade.
	inline constexpr float kFadedSnow = .001F;
	/// Longest time a full snow deposit stays frozen on bare skin.
	inline constexpr float kMaximumSkinSnowSeconds = 1.0F;
	/// Shorter settings count as no meltwater, which keeps the exponent finite.
	inline constexpr float kMinimumMeltwaterDuration = 0.01F;
	/// Lower exponents need stored amounts too small for the coating texture before the meltwater dries.
	inline constexpr float kMinimumMeltwaterExponent = 1.0F / 12.0F;

	/// Fade of snow on bare skin: frozen above SSPP_SKIN_THAW_LEVEL, meltwater below it.
	struct SkinSnowMelt
	{
		float lifetime{};
		/// Shapes the stored amount into meltwater that dries over its own duration; zero disables meltwater.
		float meltwaterExponent{};
		/// Stored amount whose meltwater has dried to 1/256.
		float driedAmount{ kFadedSnow };
	};

	/** @brief Derives the skin fade from the snow lifetime and the seconds meltwater takes to dry to 1/256. */
	inline SkinSnowMelt MeltOnSkin(float a_snowLifetime, float a_meltwaterDuration) noexcept
	{
		if (a_snowLifetime <= 0 || a_meltwaterDuration < kMinimumMeltwaterDuration)
			return { .lifetime = a_snowLifetime };
		const float frozenSeconds = std::min(a_snowLifetime, kMaximumSkinSnowSeconds);
		const float lifetime = std::max(frozenSeconds * kDecayPerLifetime / -std::log(SSPP_SKIN_THAW_LEVEL), a_meltwaterDuration * kMinimumMeltwaterExponent);
		return { lifetime, lifetime / a_meltwaterDuration, SSPP_SKIN_THAW_LEVEL * std::exp(-kDecayPerLifetime * a_meltwaterDuration / lifetime) };
	}
}
