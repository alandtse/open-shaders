#include "Features/NRD/Policy.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("NRD guide resources reject invalid SDK extents", "[NRD]")
{
	CHECK_FALSE(NRDPolicy::ValidExtent(0, 1080));
	CHECK_FALSE(NRDPolicy::ValidExtent(1920, 0));
	CHECK_FALSE(NRDPolicy::ValidExtent(65536, 1080));
	CHECK(NRDPolicy::ValidExtent(1920, 1080));
	CHECK(NRDPolicy::DispatchGroups(0) == 0);
	CHECK(NRDPolicy::DispatchGroups(8) == 1);
	CHECK(NRDPolicy::DispatchGroups(9) == 2);
}

TEST_CASE("NRD guides grow without reallocating during ordinary dynamic resolution", "[NRD]")
{
	CHECK(NRDPolicy::GuideExtent(1920, 1001, 0, false) == 1008);
	CHECK(NRDPolicy::GuideExtent(1920, 960, 1008, false) == 1008);
	CHECK(NRDPolicy::GuideExtent(1920, 960, 1008, true) == 960);
	CHECK(NRDPolicy::GuideExtent(1919, 1919, 0, false) == 1919);
	CHECK(NRDPolicy::GuideExtent(1920, 1921, 0, false) == 0);
	CHECK(NRDPolicy::GuideExtent(1920, 0, 0, false) == 0);
}

TEST_CASE("NRD clears history on discontinuities but not consecutive frames", "[NRD]")
{
	CHECK(NRDPolicy::RestartHistory(false, 1, 0, false, false));
	CHECK_FALSE(NRDPolicy::RestartHistory(true, 2, 1, false, false));
	CHECK(NRDPolicy::RestartHistory(true, 3, 1, false, false));
	CHECK(NRDPolicy::RestartHistory(true, 2, 1, true, false));
	CHECK(NRDPolicy::RestartHistory(true, 2, 1, false, true));
	CHECK_FALSE(NRDPolicy::RestartHistory(true, 0, UINT32_MAX, false, false));
}

TEST_CASE("NRD stereo crops reject empty and out-of-range eye rectangles", "[NRD]")
{
	CHECK(NRDPolicy::ValidCrop(960, 1080, 0, 1920, 1080));
	CHECK(NRDPolicy::ValidCrop(960, 1080, 960, 1920, 1080));
	CHECK_FALSE(NRDPolicy::ValidCrop(961, 1080, 960, 1920, 1080));
	CHECK_FALSE(NRDPolicy::ValidCrop(960, 1081, 960, 1920, 1080));
	CHECK_FALSE(NRDPolicy::ValidCrop(0, 1080, 960, 1920, 1080));
	CHECK_FALSE(NRDPolicy::ValidCrop(960, 1080, UINT32_MAX, 1920, 1080));
}
