#include "Features/Wind/WindShift.h"
#include "Features/Wind/WindStorm.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;

TEST_CASE("Storminess approaches an instant weather change without popping", "[wind-storm]")
{
	float storminess = 0.0f;
	const float first = WindStorm::Approach(storminess, 1.0f, 1.0f / 60.0f);
	REQUIRE(first > 0.0f);
	REQUIRE(first < 0.01f);
	REQUIRE(WindStorm::Approach(first, 1.0f, 0.0f) == first);
	for (int frame = 0; frame < 60 * 60; ++frame)
		storminess = WindStorm::Approach(storminess, 1.0f, 1.0f / 60.0f);
	REQUIRE(storminess == Approx(1.0f).margin(1e-3f));
}

TEST_CASE("Calm weather leaves the gust settings unchanged", "[wind-storm]")
{
	const auto shape = WindStorm::ShapeGusts({ 0.5f, 1.0f }, 0.0f);
	REQUIRE(shape.coverage == 0.5f);
	REQUIRE(shape.amplitude == 1.0f);
	REQUIRE(WindStorm::RippleScale(0.0f, 0.3f) == 1.0f);
}

TEST_CASE("Storms raise gust coverage and peak but keep disabled gusts off", "[wind-storm]")
{
	const auto storm = WindStorm::ShapeGusts({ 0.5f, 1.0f }, 1.0f);
	REQUIRE(storm.coverage == Approx(0.75f));
	REQUIRE(storm.amplitude == Approx(1.75f));
	const auto off = WindStorm::ShapeGusts({ 0.0f, 0.0f }, 1.0f);
	REQUIRE(off.coverage == 0.0f);
	REQUIRE(off.amplitude == 0.0f);
	REQUIRE(WindStorm::ShapeGusts({ 0.9f, 1.0f }, 1.0f).coverage == 1.0f);
	REQUIRE(WindStorm::RippleScale(1.0f, 0.3f) == Approx(0.3f));
}

TEST_CASE("Storm timers wrap into a range where sine stays precise", "[wind-storm]")
{
	constexpr double half = 0.5 * WindStorm::kStormTimerWrap;
	REQUIRE(WindStorm::WrapStormTimer(0.0) == 0.0);
	REQUIRE(WindStorm::WrapStormTimer(WindStorm::kStormTimerWrap) == Approx(0.0).margin(1e-9));
	REQUIRE(WindStorm::WrapStormTimer(half + 1.0) == Approx(1.0 - half));
	REQUIRE(WindStorm::WrapStormTimer(-half - 1.0) == Approx(half - 1.0));
	for (double phase : { -1.0e6, -12345.678, 3.0, 5.0e5, 8.0e8 }) {
		const double wrapped = WindStorm::WrapStormTimer(phase);
		REQUIRE(wrapped >= -half);
		REQUIRE(wrapped < half);
		REQUIRE(std::sin(wrapped * 0.23) == Approx(std::sin(phase * 0.23)).margin(1e-3));
	}
}

TEST_CASE("Storm time only advances in a storm and never runs backwards", "[wind-storm]")
{
	REQUIRE(WindStorm::StormTimeStep(1.0, 1.0f, 0.0f) == 0.0);
	REQUIRE(WindStorm::StormTimeStep(1.0, 1.0f, 1.0f) == Approx(1.0));
	REQUIRE(WindStorm::StormTimeStep(1.0, 2.0f, 5.0f) == Approx(2.0));
	REQUIRE(WindStorm::StormTimeStep(-1.0, 1.0f, 1.0f) == 0.0);
	REQUIRE(WindStorm::StormTimeStep(100.0, 1.0f, 1.0f) == Approx(WindStorm::kMaxStormTimeStep));
	REQUIRE(WindStorm::StormTimeStep(std::nan(""), 1.0f, 1.0f) == 0.0);
}

TEST_CASE("Storm wind shifts leave clear weather and disabled shifts alone", "[wind-shift]")
{
	WindShift::Tuning tuning;
	for (double seconds : { 0.0, 13.7, 500.25, 86400.0 }) {
		const auto clear = WindShift::ShiftAt(seconds, { 0.0f, 0.0f, 0.0f, 0.8f }, tuning);
		REQUIRE(clear.angle == 0.0f);
		REQUIRE(clear.speedScale == 1.0f);
		const auto calmSnow = WindShift::ShiftAt(seconds, { 0.5f, 0.0f, 1.0f, 0.1f }, tuning);
		REQUIRE(calmSnow.angle == 0.0f);
		REQUIRE(calmSnow.speedScale == 1.0f);
	}
	tuning.enabled = false;
	const auto off = WindShift::ShiftAt(42.0, { 1.0f, 1.0f, 0.0f, 1.0f }, tuning);
	REQUIRE(off.angle == 0.0f);
	REQUIRE(off.speedScale == 1.0f);
}

TEST_CASE("Storm wind shifts stay bounded, continuous and deterministic", "[wind-shift]")
{
	const WindShift::Tuning tuning;
	const WindShift::Weather rain{ 1.0f, 1.0f, 0.0f, 0.8f };
	constexpr double step = 1.0 / 60.0;
	auto previous = WindShift::ShiftAt(0.0, rain, tuning);
	float maxAngle = 0.0f;
	for (int frame = 1; frame < 60 * 600; ++frame) {
		const double seconds = frame * step;
		const auto shift = WindShift::ShiftAt(seconds, rain, tuning);
		const auto again = WindShift::ShiftAt(seconds, rain, tuning);
		REQUIRE(shift.angle == again.angle);
		REQUIRE(shift.speedScale == again.speedScale);
		REQUIRE(std::abs(shift.angle) <= 150.0f * WindShift::kDegreesToRadians);
		REQUIRE(shift.speedScale >= 0.0f);
		REQUIRE(shift.speedScale <= WindShift::kMaxSpeedScale);
		REQUIRE(shift.turn >= 0.0f);
		REQUIRE(shift.turn <= 1.0f);
		// The fastest turn edge is a 0.3 s snap of at most 110 degrees, so a frame moves well under half a radian.
		REQUIRE(std::abs(shift.angle - previous.angle) < 0.4f);
		maxAngle = std::max(maxAngle, std::abs(shift.angle));
		previous = shift;
	}
	REQUIRE(maxAngle > 5.0f * WindShift::kDegreesToRadians);
}

TEST_CASE("Zero turn chance and zero turbulence take the turns and wander out", "[wind-shift]")
{
	WindShift::Tuning tuning;
	tuning.turbulence = 0.0f;
	tuning.turnChance = 0.0f;
	tuning.lulls = 0.0f;
	for (double seconds = 0.0; seconds < 600.0; seconds += 0.37) {
		const auto shift = WindShift::ShiftAt(seconds, { 1.0f, 1.0f, 0.0f, 0.8f }, tuning);
		REQUIRE(shift.angle == 0.0f);
		REQUIRE(shift.speedScale == 1.0f);
	}
}

TEST_CASE("Smoothed shift lags the raw shift and snaps on a time jump", "[wind-shift]")
{
	WindShift::SmoothedShift smoothed;
	WindShift::Shift raw;
	raw.angle = 1.0f;
	raw.speedScale = 2.0f;
	WindShift::Smooth(smoothed, raw, 10.0, 0.5f);
	REQUIRE(smoothed.angle == 1.0f);
	raw.angle = 0.0f;
	WindShift::Smooth(smoothed, raw, 10.0 + 1.0 / 60.0, 0.5f);
	REQUIRE(smoothed.angle > 0.9f);
	REQUIRE(smoothed.angle < 1.0f);
	WindShift::Smooth(smoothed, raw, 20.0, 0.5f);
	REQUIRE(smoothed.angle == 0.0f);
	WindShift::Smooth(smoothed, raw, 5.0, 0.5f);
	REQUIRE(smoothed.angle == 0.0f);
}

TEST_CASE("Precipitation push gates on weather wind and wraps without flipping sign", "[wind-shift]")
{
	REQUIRE(WindShift::PrecipitationGate(0.2f, false) == 0.0);
	REQUIRE(WindShift::PrecipitationGate(0.7f, false) == 1.0);
	REQUIRE(WindShift::PrecipitationGate(0.2f, true) == Approx(0.5));
	REQUIRE(WindShift::PrecipitationGustSpeed(0.0f, 1.0, 1.0f) == 0.0);
	REQUIRE(WindShift::PrecipitationGustSpeed(1.0f, 1.0, 5.0f) == Approx(WindShift::kPrecipitationGustSpeed));
	REQUIRE(WindShift::ApplySpeedScale(0.5f, 3.0f) == 1.0f);
	REQUIRE(WindShift::ApplySpeedScale(2.0f, 3.0f) == 2.0f);
	const float positive = WindShift::WrapEmitterOffset(-250.0, 10.0f, 100.0);
	REQUIRE(positive >= 0.0f);
	REQUIRE(positive < 100.0f);
	const float negative = WindShift::WrapEmitterOffset(250.0, -10.0f, 100.0);
	REQUIRE(negative < 0.0f);
	REQUIRE(negative >= -100.0f);
	REQUIRE(positive == Approx(50.0f));
	REQUIRE(negative == Approx(-50.0f));
}
