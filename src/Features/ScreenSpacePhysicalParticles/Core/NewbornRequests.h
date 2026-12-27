#pragma once

#include <cstdint>
#include <span>

namespace ScreenSpacePhysicalParticles::Core
{
	/**
	 * @brief Picks the requested newborn initializers that can run this frame and tells the others to discard their requests.
	 * @param a_plan Slots with an initializer ID and a possibly null initializer.
	 * @param a_requested Bit mask of the initializer IDs whose requests this frame consumed.
	 */
	template <class Slot>
	[[nodiscard]] std::uint32_t RouteNewbornRequests(std::span<const Slot> a_plan, std::uint32_t a_requested)
	{
		std::uint32_t ready{};
		for (const auto& slot : a_plan) {
			const auto bit = 1U << slot.id;
			if ((a_requested & bit) == 0 || !slot.initializer)
				continue;
			if (slot.initializer->IsReady())
				ready |= bit;
			else
				slot.initializer->DiscardRequests();
		}
		return ready;
	}
}
