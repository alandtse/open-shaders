#include <chrono>
#include <cstdint>

#include "Features/ScreenSpacePhysicalParticles/Fields/SwingSuppression.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/WakeRateLimiter.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::SwingSuppression;
using ScreenSpacePhysicalParticles::WakeRateLimiter;

namespace
{
	constexpr std::uint8_t kCollisionAdd = 1;
	constexpr std::uint8_t kHitFrame = 2;
}

TEST_CASE("Swing suppression merges events inside one swing window", "[sspp][fields]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + std::chrono::milliseconds(50)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(200)));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + std::chrono::milliseconds(300)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(1600)));
}

TEST_CASE("Swing suppression tracks actors independently", "[sspp][fields]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK(suppression.Begin(2, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(2, kCollisionAdd, start + std::chrono::milliseconds(100)));
}

TEST_CASE("Swing suppression reset tag re-arms the actor", "[sspp][fields]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, 0, start + std::chrono::milliseconds(50)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(100)));
	suppression.Reset();
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(150)));
}

TEST_CASE("Wake limiter admits one wake per interval", "[sspp][fields]")
{
	WakeRateLimiter limiter;
	CHECK(limiter.Accept(7, 1000, 33));
	CHECK_FALSE(limiter.Accept(7, 1010, 33));
	CHECK_FALSE(limiter.Accept(7, 1032, 33));
	CHECK(limiter.Accept(7, 1033, 33));
	CHECK(limiter.Accept(8, 1033, 33));
	CHECK_FALSE(limiter.Accept(7, 1040, 33));
}

TEST_CASE("Wake limiter evicts the oldest identity at capacity", "[sspp][fields]")
{
	WakeRateLimiter limiter;
	for (std::uint64_t identity = 1; identity <= 128; ++identity)
		CHECK(limiter.Accept(identity, 1000, 1000));
	CHECK_FALSE(limiter.Accept(1, 1010, 1000));
	CHECK_FALSE(limiter.Accept(2, 1010, 1000));
	CHECK(limiter.Accept(129, 1010, 1000));
	CHECK(limiter.Accept(1, 1010, 1000));
	CHECK(limiter.Accept(2, 1010, 1000));
	limiter.Reset();
	CHECK(limiter.Accept(1, 1020, 1000));
}
