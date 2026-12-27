#pragma once

#include "Features/ScreenSpacePhysicalParticles/Utils/ReplacedSprites.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

/** @brief Which flame systems are drawn as cards and how they fade; free of engine calls so it can be tested alone. */
namespace ScreenSpacePhysicalParticles::Flames
{
	/** @brief The fade by distance that the game applies to each sprite of a particle system, in world units. */
	struct DistanceFade
	{
		float farEnd{};
		float farStart{};  // zero when the system never fades out with distance
		float nearEnd{};
		float nearStart{};

		/** @brief Factor for the opacity of a particle at @p a_distance from the viewer. */
		[[nodiscard]] constexpr float At(float a_distance) const noexcept
		{
			const bool fadesOut = farStart > 0.0F;
			if ((fadesOut && a_distance >= farEnd) || a_distance <= nearStart)
				return 0.0F;
			if (fadesOut && a_distance >= farStart)
				return 1.0F - (a_distance - farStart) / (farEnd - farStart);
			return a_distance <= nearEnd ? (a_distance - nearStart) / (nearEnd - nearStart) : 1.0F;
		}
	};

	/** @brief One tracked flame system as the selection sees it. */
	template <class T>
	struct Candidate
	{
		const T* system{};
		float distance{};  // of its nearest flame
		std::uint32_t flameCount{};
		bool replaced{};
	};

	/** @brief The nearest systems within @p a_maximumDistance that together stay within @p a_flameBudget; one that does not fit keeps its sprites. */
	template <class T>
	[[nodiscard]] std::vector<const T*> PickSystems(std::vector<Candidate<T>>& a_candidates, float a_maximumDistance, std::uint32_t a_flameBudget)
	{
		const auto rank = [](const Candidate<T>& candidate) { return ReplacedSprites::RankDistance(candidate.distance, candidate.replaced); };
		std::ranges::sort(a_candidates, std::ranges::less{}, rank);
		std::vector<const T*> picked;
		for (const auto& candidate : a_candidates) {
			if (rank(candidate) >= a_maximumDistance)
				break;
			if (candidate.flameCount > a_flameBudget)
				continue;
			a_flameBudget -= candidate.flameCount;
			picked.push_back(candidate.system);
		}
		return picked;
	}
}
