#include <catch2/catch_test_macros.hpp>

#include "Utils/RadiancePassBindings.h"

TEST_CASE("Far generation coverage requires all inputs", "[radiance]")
{
	using namespace RadiancePassBindings;
	for (unsigned mask = 0; mask < 8; ++mask)
		CHECK(FarCoverageActive((mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0) == (mask == 7));

	int views[6]{};
	const auto enabled = FarGenerationViews(&views[0], &views[1], &views[2], &views[3], &views[4], &views[5], true);
	CHECK((enabled == std::array<int*, 7>{ &views[0], &views[1], &views[2], &views[3], nullptr, &views[4], &views[5] }));
	const auto disabled = FarGenerationViews(&views[0], &views[1], &views[2], static_cast<int*>(nullptr), &views[4], &views[5], false);
	CHECK((disabled == std::array<int*, 7>{ &views[0], &views[1], &views[2], nullptr, nullptr, nullptr, nullptr }));
}

TEST_CASE("Water reflection cleanup retains foreign bindings", "[radiance]")
{
	using namespace RadiancePassBindings;
	CHECK((WaterSlots == std::array<std::uint32_t, 6>{ 12, 13, 23, 24, 27, 28 }));
	int owned = 0, other = 0;
	CHECK(OwnsBinding(&owned, &owned));
	CHECK_FALSE(OwnsBinding(&other, &owned));
	CHECK_FALSE(OwnsBinding(nullptr, &owned));
	CHECK_FALSE(OwnsBinding(nullptr, nullptr));
}

TEST_CASE("Reflection captures require a current world and fresh resources", "[radiance]")
{
	using namespace RadiancePassBindings;
	int world = 0, other = 0;
	CHECK(CaptureReady(&world, &world, true, false, true, 129.99, 100));
	CHECK_FALSE(CaptureReady(&world, &world, true, false, true, 130, 100));
	CHECK_FALSE(CaptureReady(&world, &world, true, false, true, 99, 100));
	CHECK_FALSE(CaptureReady(&world, &other, true, false, true, 100, 100));
	CHECK_FALSE(CaptureReady(nullptr, nullptr, true, false, true, 100, 100));
	CHECK_FALSE(CaptureReady(&world, &world, false, false, true, 100, 100));
	CHECK_FALSE(CaptureReady(&world, &world, true, true, true, 100, 100));
	CHECK_FALSE(CaptureReady(&world, &world, true, false, false, 100, 100));
}
