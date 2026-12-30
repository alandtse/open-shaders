#pragma once

#include "Features/Wind/TransientWindImpulse.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace WindEffects
{
	inline constexpr std::size_t kMaximumPendingProjectiles = WindField::kTransientImpulseCapacity;

	/** @brief Keeps the newest observation of each projectile; past the limit it drops new ones and sets @p a_limitReached. */
	template <class Observation>
	void StoreObservation(std::unordered_map<std::uintptr_t, Observation>& a_pending, bool& a_limitReached,
		std::uintptr_t a_projectile, const Observation& a_observation)
	{
		if (a_pending.size() < kMaximumPendingProjectiles || a_pending.contains(a_projectile))
			a_pending.insert_or_assign(a_projectile, a_observation);
		else
			a_limitReached = true;
	}
}
