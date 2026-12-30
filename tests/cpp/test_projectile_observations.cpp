#include "Features/Wind/WindEffects/ProjectileObservations.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Projectile observations keep the newest state up to the limit", "[wind][projectile]")
{
	std::unordered_map<std::uintptr_t, int> pending;
	bool limitReached = false;
	const auto store = [&](std::uintptr_t projectile, int observation) {
		WindEffects::StoreObservation(pending, limitReached, projectile, observation);
	};
	constexpr int first = 1, newest = 2;
	constexpr auto limit = WindEffects::kMaximumPendingProjectiles;
	for (std::uintptr_t projectile = 0; projectile < limit; ++projectile)
		store(projectile, first);
	store(0, newest);
	CHECK(pending.size() == limit);
	CHECK(pending.at(0) == newest);
	CHECK_FALSE(limitReached);

	store(limit, first);
	CHECK(pending.size() == limit);
	CHECK_FALSE(pending.contains(limit));
	CHECK(limitReached);
}
