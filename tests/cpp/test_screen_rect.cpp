// Unit tests for the engine-free rectangle helpers that split one side-by-side VR target into
// per-eye dispatch regions and pad them for the separable blur.

#include "Utils/ScreenRect.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Util::BlurReachPadding;
using Util::PlaceRectInEye;
using Util::ScreenRect;

TEST_CASE("ScreenRect::Include ignores empty rectangles and grows to the union", "[screenrect]")
{
	ScreenRect rect;
	rect.Include({ 5, 5, 5, 9 });
	REQUIRE(rect.Empty());

	rect.Include({ 10, 20, 30, 40 });
	rect.Include({ 0, 25, 15, 60 });
	rect.Include({});
	REQUIRE(rect.left == 0);
	REQUIRE(rect.top == 20);
	REQUIRE(rect.right == 30);
	REQUIRE(rect.bottom == 60);
	REQUIRE(rect.Width() == 30);
	REQUIRE(rect.Height() == 40);
}

TEST_CASE("PlaceRectInEye leaves a flat rectangle untouched", "[screenrect]")
{
	const auto rect = PlaceRectInEye({ 100, 50, 300, 250 }, 1920.0f, 1920.0f, 0, 1);
	REQUIRE(rect.left == 100);
	REQUIRE(rect.top == 50);
	REQUIRE(rect.right == 300);
	REQUIRE(rect.bottom == 250);
}

TEST_CASE("PlaceRectInEye offsets the right eye by one eye width", "[screenrect]")
{
	const auto left = PlaceRectInEye({ 100, 0, 300, 10 }, 1440.0f, 2880.0f, 0, 2);
	REQUIRE(left.left == 100);
	REQUIRE(left.right == 300);

	const auto right = PlaceRectInEye({ 100, 0, 300, 10 }, 1440.0f, 2880.0f, 1, 2);
	REQUIRE(right.left == 1540);
	REQUIRE(right.right == 1740);
	REQUIRE(right.top == 0);
	REQUIRE(right.bottom == 10);
}

TEST_CASE("PlaceRectInEye clips the left eye at the seam", "[screenrect]")
{
	const auto rect = PlaceRectInEye({ 1400, 0, 1500, 10 }, 1440.0f, 2880.0f, 0, 2);
	REQUIRE(rect.left == 1400);
	REQUIRE(rect.right == 1440);
}

TEST_CASE("PlaceRectInEye reports an empty result when the eye is out of range", "[screenrect]")
{
	// Starts past the seam of the left eye.
	REQUIRE(PlaceRectInEye({ 1440, 0, 1500, 10 }, 1440.0f, 2880.0f, 0, 2).Empty());
	// A rectangle that was already empty stays empty.
	REQUIRE(PlaceRectInEye({ 50, 0, 50, 10 }, 1440.0f, 2880.0f, 1, 2).Empty());
}

TEST_CASE("PlaceRectInEye keeps the floor as the eye stride and the ceiling at the target edge", "[screenrect]")
{
	// An odd target width gives each eye a fractional width; the stride is its floor and the last eye ends at the target ceiling.
	const float eyeWidth = 1439.5f;
	const float targetWidth = 2879.0f;

	const auto left = PlaceRectInEye({ 1400, 0, 1440, 10 }, eyeWidth, targetWidth, 0, 2);
	REQUIRE(left.right == 1439);

	const auto right = PlaceRectInEye({ 1400, 0, 1440, 10 }, eyeWidth, targetWidth, 1, 2);
	REQUIRE(right.left == 1439 + 1400);
	REQUIRE(right.right == 2879);

	const auto ceilEnd = PlaceRectInEye({ 0, 0, 1500, 10 }, 1440.25f, 2880.5f, 1, 2);
	REQUIRE(ceilEnd.left == 1440);
	REQUIRE(ceilEnd.right == 2881);
}

TEST_CASE("BlurReachPadding scales with kernel range and blur radius", "[screenrect]")
{
	REQUIRE(BlurReachPadding(2.0f, 0.5f, 1, 1920.0f, 1080.0f) == Catch::Approx(2.0f));
	REQUIRE(BlurReachPadding(3.0f, 0.0f, 2, 1440.0f, 1600.0f) == Catch::Approx(0.0f));
}

TEST_CASE("BlurReachPadding uses the eye count or the aspect, whichever reaches further", "[screenrect]")
{
	// Flat landscape: the eye count of 1 wins over a height/width below 1.
	REQUIRE(BlurReachPadding(2.0f, 1.0f, 1, 1920.0f, 1080.0f) == Catch::Approx(4.0f));
	// VR landscape eye: two eyes stretch horizontal reach more than the aspect does.
	REQUIRE(BlurReachPadding(2.0f, 1.0f, 2, 1920.0f, 1080.0f) == Catch::Approx(8.0f));
	// Tall eye: height/width of 1600/1440 is below 2, so the eye count still wins.
	REQUIRE(BlurReachPadding(2.0f, 1.0f, 2, 1440.0f, 1600.0f) == Catch::Approx(8.0f));
	// Very tall eye: the aspect exceeds the eye count.
	REQUIRE(BlurReachPadding(2.0f, 1.0f, 2, 500.0f, 1500.0f) == Catch::Approx(12.0f));
}
