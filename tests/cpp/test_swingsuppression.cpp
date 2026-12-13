#include <chrono>
#include <cstdint>

#include "Features/Wind/WindEffects/SwingSuppression.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	constexpr auto kCollisionAdd = SwingSuppression::kCollisionAddBit;
	constexpr auto kHitFrame = SwingSuppression::kHitFrameBit;
}

TEST_CASE("Swing suppression merges events inside one swing window", "[wind][swing]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + std::chrono::milliseconds(50)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(200)));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + std::chrono::milliseconds(300)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(1600)));
}

TEST_CASE("Swing suppression tracks actors independently", "[wind][swing]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK(suppression.Begin(2, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(2, kCollisionAdd, start + std::chrono::milliseconds(100)));
}

TEST_CASE("Swing suppression reset tag re-arms the actor", "[wind][swing]")
{
	SwingSuppression suppression;
	const SwingSuppression::Clock::time_point start{};
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, 0, start + std::chrono::milliseconds(50)));
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(100)));
	suppression.Reset();
	CHECK(suppression.Begin(1, kCollisionAdd, start + std::chrono::milliseconds(150)));
}
