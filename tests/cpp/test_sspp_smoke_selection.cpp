#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeSelection.h"

#include <catch2/catch_test_macros.hpp>

namespace Smoke = ScreenSpacePhysicalParticles::Smoke;

namespace
{
	using Candidates = std::vector<Smoke::Candidate<int>>;
	constexpr int kFires[4]{};
	constexpr float kLimit = 3000.0F;
}

TEST_CASE("Smoke volumes go to visible fires first, then to the nearest", "[sspp][smoke]")
{
	Candidates candidates{ { &kFires[0], 100.0F, false }, { &kFires[1], 900.0F, true }, { &kFires[2], 500.0F, true }, { &kFires[3], kLimit, true } };
	const auto two = Smoke::PickFires(candidates, 2, kLimit);
	CHECK(two == std::vector<const int*>{ &kFires[2], &kFires[1] });
	CHECK(Smoke::PickFires(candidates, 4, kLimit) == std::vector<const int*>{ &kFires[2], &kFires[1], &kFires[0] });
}

TEST_CASE("A smoke volume keeps its place until another fire is clearly nearer", "[sspp][smoke]")
{
	Candidates atLimit{ { &kFires[0], 1.05F * kLimit, true, true }, { &kFires[1], 1.05F * kLimit, true, false } };
	CHECK(Smoke::PickFires(atLimit, 2, kLimit) == std::vector<const int*>{ &kFires[0] });

	Candidates close{ { &kFires[0], 1000.0F, true, true }, { &kFires[1], 950.0F, true, false } };
	CHECK(Smoke::PickFires(close, 1, kLimit) == std::vector<const int*>{ &kFires[0] });
	Candidates clear{ { &kFires[0], 1000.0F, true, true }, { &kFires[1], 850.0F, true, false } };
	CHECK(Smoke::PickFires(clear, 1, kLimit) == std::vector<const int*>{ &kFires[1] });
}

TEST_CASE("A smoke grid stretches with a windblown plume and never flickers between two sizes", "[sspp][smoke]")
{
	constexpr std::uint32_t kGrid = 40, kMargin = 2;
	constexpr float kFinest = 4.0F, kCoarsest = 16.0F, kUsable = 36.0F;
	const auto fit = [&](float current, float extent) { return Smoke::FitVoxelSize(current, extent, kGrid, kMargin, kFinest, kCoarsest); };
	CHECK(fit(kFinest, 0.0F) == kFinest);
	CHECK(fit(kFinest, kFinest * kUsable) == kFinest);
	for (float extent = 150.0F; extent < kCoarsest * kUsable; extent += 10.0F) {
		const float size = fit(kFinest, extent);
		CHECK(size * kUsable >= extent);
		CHECK(size <= extent / kUsable * Smoke::kVoxelSizeStep * 1.001F);
		CHECK(fit(size, extent) == size);
		CHECK(fit(size, extent / Smoke::kVoxelSizeStep) == size);
		CHECK(fit(size, extent / 4.0F) < size);
	}
	CHECK(fit(kFinest, 100000.0F) == kCoarsest);
	CHECK(fit(kCoarsest, 0.0F) == kFinest);
}

TEST_CASE("Smoke dispatch covers the smoke and its margin but never more than the grid", "[sspp][smoke]")
{
	CHECK(Smoke::LayerGroups(0.0F, 4.0F, 2, 64, 8) == 1);
	CHECK(Smoke::LayerGroups(24.0F, 4.0F, 2, 64, 8) == 1);
	CHECK(Smoke::LayerGroups(24.1F, 4.0F, 2, 64, 8) == 2);
	CHECK(Smoke::LayerGroups(1000.0F, 4.0F, 2, 64, 8) == 8);
}
