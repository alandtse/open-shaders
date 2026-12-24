#include "Features/RealRain/RainMotion.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <numbers>

namespace
{
	float PositiveModulo(float a_value, float a_modulus)
	{
		const float remainder = std::fmod(a_value, a_modulus);
		return remainder < 0.0f ? remainder + a_modulus : remainder;
	}
}

TEST_CASE("Raindrop world Z stays anchored across HMD pitch, camera elevation, and storm instances", "[rain]")
{
	constexpr float kCubeSize = 1500.0f;
	constexpr float kSeedZ = 312.5f;
	constexpr float kFallPhase = -4180.0f;
	constexpr float kSpeedScale = 1.25f;

	const auto computeWorldZModCube = [&](float a_cameraZ, float a_pitchDegrees, float a_engineZOffset, float a_instanceOffsetZ) {
		const float pitchRadians = a_pitchDegrees * std::numbers::pi_v<float> / 180.0f;
		const float fVars1Z = 0.5f * kCubeSize * std::sin(pitchRadians);
		const float compositeZ = std::fmod(a_engineZOffset - a_cameraZ, kCubeSize);
		const float fVars0Z = compositeZ - fVars1Z + a_instanceOffsetZ;
		const float msZ = RealRainMotion::WrapDropPositionZ(fVars0Z, fVars1Z, kCubeSize, kSeedZ, kFallPhase, kSpeedScale, a_engineZOffset);
		return PositiveModulo(a_cameraZ + msZ, kCubeSize);
	};

	const float baseline = computeWorldZModCube(0.0f, 0.0f, -240.0f, 0.0f);
	for (float cameraZ : { -1200.0f, 0.0f, 450.0f, 4800.0f, 28500.0f }) {
		for (float pitchDegrees : { -75.0f, -30.0f, 0.0f, 20.0f, 65.0f }) {
			for (float engineZOffset : { -1499.0f, -620.0f, 0.0f, 735.0f }) {
				const float wrappedWorldZ = computeWorldZModCube(cameraZ, pitchDegrees, engineZOffset, 0.0f);
				const float diff = RealRainMotion::ShortestCubeStep(wrappedWorldZ, baseline, kCubeSize);
				CHECK(std::abs(diff) < 1e-2f);
			}
		}
	}

	const float stormInstanceShift = 375.0f;
	const float stormWorldZ = computeWorldZModCube(1200.0f, 35.0f, -500.0f, stormInstanceShift);
	CHECK(RealRainMotion::ShortestCubeStep(stormWorldZ, baseline, kCubeSize) == Catch::Approx(stormInstanceShift).margin(1e-2f));
}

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
