#include "Features/CloudCaptureWindow.h"
#include "WaterReflectionSchedule.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("Cloud occlusion is current only after a full cube of captures", "[cloud-shadows]")
{
	CloudCaptureWindow window;
	CHECK_FALSE(window.IsCurrent(0));

	// A first capture within the first cube of frames must still start a run
	for (uint32_t frame = 2; frame < 8; ++frame) {
		window.Record(frame);
		CHECK_FALSE(window.IsCurrent(frame));
	}
	window.Record(8);
	CHECK(window.IsCurrent(8));
	CHECK(window.IsCurrent(8 + window.framesPerCube));
	CHECK(window.IsCurrent(8 + window.maxGapFrames));
	CHECK_FALSE(window.IsCurrent(9 + window.maxGapFrames));
}

TEST_CASE("Cloud occlusion waits for a new cube after a capture gap", "[cloud-shadows]")
{
	CloudCaptureWindow window;
	for (uint32_t frame = 100; frame <= 110; ++frame)
		window.Record(frame);

	// Nothing recorded yet for the new sky, so the old faces are not current
	CHECK_FALSE(window.IsCurrent(500));
	for (uint32_t frame = 500; frame < 506; ++frame) {
		window.Record(frame);
		CHECK_FALSE(window.IsCurrent(frame));
	}
	window.Record(506);
	CHECK(window.IsCurrent(506));
}

TEST_CASE("Scheduled reflection pauses preserve cloud occlusion until a real capture gap", "[cloud-shadows]")
{
	CloudCaptureWindow window;
	WaterReflectionClock clock;
	for (uint32_t frame = 0; frame < 6; ++frame)
		window.Record(clock.Frame(frame));

	for (uint32_t frame = 6; frame < 96; ++frame) {
		CHECK(window.IsCurrent(clock.Frame(frame)));
		clock.Defer(frame);
		clock.Defer(frame);
		CHECK(clock.Frame(frame) == 6);
	}
	window.Record(clock.Frame(96));
	CHECK(window.IsCurrent(clock.Frame(96)));
	CHECK(window.IsCurrent(clock.Frame(103)));
	CHECK_FALSE(window.IsCurrent(clock.Frame(97 + window.maxGapFrames)));
	window.Record(clock.Frame(97 + window.maxGapFrames));
	CHECK_FALSE(window.IsCurrent(clock.Frame(97 + window.maxGapFrames)));
}
