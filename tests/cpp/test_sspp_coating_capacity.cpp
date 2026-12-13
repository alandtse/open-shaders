#include "Features/ScreenSpacePhysicalParticles/Actors/CoatingCapacity.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::CoatingSurfaceCapacity;
using ScreenSpacePhysicalParticles::kCoatingSurfaceStep;

TEST_CASE("Coating capacity starts small and doubles with demand", "[sspp]")
{
	CHECK(CoatingSurfaceCapacity(0, 0, 800) == kCoatingSurfaceStep);
	CHECK(CoatingSurfaceCapacity(64, 64, 800) == 64);
	CHECK(CoatingSurfaceCapacity(64, 65, 800) == 128);
	CHECK(CoatingSurfaceCapacity(128, 600, 800) == 800);
}

TEST_CASE("Coating capacity is kept when demand falls", "[sspp]")
{
	CHECK(CoatingSurfaceCapacity(256, 3, 800) == 256);
}

TEST_CASE("Coating capacity never exceeds the maximum", "[sspp]")
{
	CHECK(CoatingSurfaceCapacity(0, 0, 16) == 16);
	CHECK(CoatingSurfaceCapacity(800, 10, 160) == 160);
	CHECK(CoatingSurfaceCapacity(0, 5000, 800) == 800);
}
