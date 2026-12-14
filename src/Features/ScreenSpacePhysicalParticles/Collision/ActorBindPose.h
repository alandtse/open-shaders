#pragma once
#include <RE/N/NiTransform.h>
#include <cstdint>
#include <optional>
#include <span>

namespace ScreenSpacePhysicalParticles
{
	inline void CompleteActorBindPose(std::span<const std::int16_t> parents, std::span<const RE::NiTransform> local,
		std::span<std::optional<RE::NiTransform>> bind)
	{
		for (size_t i = bind.size(); i-- > 0;) {
			const auto parent = parents[i];
			if (parent >= 0 && static_cast<size_t>(parent) < i && bind[i] && !bind[parent])
				bind[parent] = *bind[i] * local[i].Invert();
		}
		for (size_t i = 0; i < bind.size(); ++i) {
			const auto parent = parents[i];
			if (parent >= 0 && static_cast<size_t>(parent) < i && !bind[i] && bind[parent])
				bind[i] = *bind[parent] * local[i];
		}
	}
}
