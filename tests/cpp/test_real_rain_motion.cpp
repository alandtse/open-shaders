#include "Features/RealRain/RainMotion.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <limits>

TEST_CASE("Effects 11 preset MotionStretch maps onto Real Rain exposure scale", "[rain]")
{
	using namespace RealRainMotion;
	CHECK(ScalePresetMotionStretch(0.0f) == 0.0f);
	CHECK(ScalePresetMotionStretch(kPresetDefaultMotionStretch) == Catch::Approx(0.84f));
	CHECK(ScalePresetMotionStretch(0.30f) == Catch::Approx(kDefaultMotionStretch));
	CHECK(ScalePresetMotionStretch(kPresetMaxMotionStretch) == Catch::Approx(kMaxMotionStretch));
	CHECK(ScalePresetMotionStretch(-0.5f) == 0.0f);
	CHECK(ScalePresetMotionStretch(2.0f) == Catch::Approx(kMaxMotionStretch));
	CHECK(ScalePresetMotionStretch(std::numeric_limits<float>::quiet_NaN()) == Catch::Approx(kDefaultMotionStretch));
	CHECK(ScalePresetMotionStretch(std::numeric_limits<float>::infinity()) == Catch::Approx(kDefaultMotionStretch));
}

TEST_CASE("Rain emitter drift tracker wraps across cube edges and resets on frame gaps or emitter switches", "[rain]")
{
	RealRainMotion::EmitterDriftTracker tracker;
	constexpr std::uintptr_t kEmitterA = 0x1000u;
	constexpr std::uintptr_t kEmitterB = 0x2000u;
	constexpr float kCubeSize = 1000.0f;

	CHECK_FALSE(tracker.Step(kEmitterA, 10u, 985.0f, 12.0f, kCubeSize).has_value());

	const auto wrappedStep = tracker.Step(kEmitterA, 11u, 15.0f, 990.0f, kCubeSize);
	REQUIRE(wrappedStep.has_value());
	CHECK((*wrappedStep)[0] == Catch::Approx(30.0f));
	CHECK((*wrappedStep)[1] == Catch::Approx(-22.0f));

	CHECK_FALSE(tracker.Step(kEmitterB, 12u, 450.0f, 300.0f, kCubeSize).has_value());
	const auto emitterBStep = tracker.Step(kEmitterB, 13u, 455.0f, 295.0f, kCubeSize);
	REQUIRE(emitterBStep.has_value());
	CHECK((*emitterBStep)[0] == Catch::Approx(5.0f));
	CHECK((*emitterBStep)[1] == Catch::Approx(-5.0f));

	CHECK_FALSE(tracker.Step(kEmitterB, 15u, 470.0f, 280.0f, kCubeSize).has_value());
	CHECK_FALSE(tracker.Step(0u, 16u, 0.0f, 0.0f, kCubeSize).has_value());
}
