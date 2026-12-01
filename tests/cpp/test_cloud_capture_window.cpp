#include "Features/CloudCaptureWindow.h"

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
	CHECK_FALSE(window.IsCurrent(9 + window.framesPerCube));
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
