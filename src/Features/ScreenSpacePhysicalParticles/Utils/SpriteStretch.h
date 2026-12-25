#pragma once

#include <RE/N/NiParticlesData.h>

#include <cmath>
#include <cstdint>
#include <optional>

namespace ScreenSpacePhysicalParticles
{
	/** @brief How the game stretches the sprites of a particle system, as NativeParticleBillboard.hlsli takes it. */
	struct SpriteStretch
	{
		std::uint32_t flags{};  // 1 = turned along the movement, 2 = aspect follows the speed; 0 = plain squares
		float aspect{ 1 };      // width over height
		float fastAspect{ 1 };  // reached at endSpeed
		float startSpeed{};     // world units per second
		float endSpeed{ 1 };
	};

	/** @brief The stretch of a system's sprites; nullopt when its values cannot be drawn. The game stretches only particles that store no rotation. */
	[[nodiscard]] inline std::optional<SpriteStretch> ReadSpriteStretch(const RE::NiParticlesData& a_data, float a_worldScale)
	{
		const auto& data = a_data.GetParticlesRuntimeData();
		SpriteStretch stretch;
		if (data.rotationAngles)
			return stretch;
		stretch.flags = (data.unk88 ? 1U : 0U) | (data.unk89 ? 2U : 0U);
		if (stretch.flags) {
			stretch.aspect = data.aspectRatio;
			if (!std::isfinite(stretch.aspect) || stretch.aspect <= 0)
				return std::nullopt;
		}
		if (data.unk89) {
			stretch.fastAspect = data.speedToAspectAspect2;
			// Aspect1 holds the first speed threshold in LoadBinary.
			stretch.startSpeed = data.speedToAspectAspect1 * a_worldScale;
			stretch.endSpeed = data.speedToAspectSpeed2 * a_worldScale;
			if (!std::isfinite(stretch.fastAspect) || stretch.fastAspect <= 0 || !std::isfinite(stretch.startSpeed) || stretch.startSpeed < 0 ||
				!std::isfinite(stretch.endSpeed) || stretch.endSpeed <= stretch.startSpeed)
				return std::nullopt;
		}
		return stretch;
	}
}
