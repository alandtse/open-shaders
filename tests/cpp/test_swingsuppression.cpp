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
	constexpr double start = 100.0;
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + 0.05));
	CHECK(suppression.Begin(1, kCollisionAdd, start + 0.2));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + 0.3));
	CHECK(suppression.Begin(1, kCollisionAdd, start + 1.6));
}

TEST_CASE("Swing suppression tracks actors independently", "[wind][swing]")
{
	SwingSuppression suppression;
	constexpr double start = 100.0;
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK(suppression.Begin(2, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(2, kCollisionAdd, start + 0.1));
}

TEST_CASE("Swing suppression reset tag re-arms the actor", "[wind][swing]")
{
	SwingSuppression suppression;
	constexpr double start = 100.0;
	CHECK(suppression.Begin(1, kCollisionAdd, start));
	CHECK_FALSE(suppression.Begin(1, 0, start + 0.05));
	CHECK(suppression.Begin(1, kCollisionAdd, start + 0.1));
	suppression.Reset();
	CHECK(suppression.Begin(1, kCollisionAdd, start + 0.15));
}

TEST_CASE("Swing suppression merges the VR callback with animation events", "[wind][swing]")
{
	SwingSuppression suppression;
	constexpr double start = 100.0;
	CHECK(suppression.Begin(1, SwingSuppression::kVrCallbackBit, start));
	CHECK_FALSE(suppression.Begin(1, kHitFrame, start + 0.3));
	CHECK(suppression.Begin(1, SwingSuppression::kVrCallbackBit, start + 0.6));
}

TEST_CASE("Swing suppression lets a VR power attack claim its swing", "[wind][swing]")
{
	SwingSuppression suppression;
	constexpr double start = 100.0;
	CHECK(suppression.Begin(1, SwingSuppression::kVrCallbackBit, start));
	CHECK_FALSE(suppression.Begin(1, 0, start + 0.5));
	CHECK(suppression.Begin(1, SwingSuppression::kVrPowerAttackBit, start + 0.5));
	CHECK_FALSE(suppression.Begin(1, SwingSuppression::kVrCallbackBit, start + 0.5));
	CHECK(suppression.Begin(1, SwingSuppression::kVrCallbackBit, start + 1.0));
}
