#include "Features/ScreenSpacePhysicalParticles/Flames/FlameSelection.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace Flames = ScreenSpacePhysicalParticles::Flames;

namespace
{
	using Candidates = std::vector<Flames::Candidate<int>>;
	using Picked = std::vector<const int*>;
	constexpr int kSystems[4]{};
	constexpr float kLimit = 3000.0F;
	constexpr std::uint32_t kBudget = 100;
}

TEST_CASE("Flame cards go to the nearest systems that fit the budget together", "[sspp][flames]")
{
	Candidates candidates{ { &kSystems[0], 900.0F, 30 }, { &kSystems[1], 100.0F, 60 }, { &kSystems[2], 500.0F, 50 }, { &kSystems[3], kLimit, 1 } };
	CHECK(Flames::PickSystems(candidates, kLimit, kBudget) == Picked{ &kSystems[1], &kSystems[0] });
	CHECK(Flames::PickSystems(candidates, kLimit, 2 * kBudget) == Picked{ &kSystems[1], &kSystems[2], &kSystems[0] });
}

TEST_CASE("A flame system keeps its cards until another is clearly nearer", "[sspp][flames]")
{
	Candidates close{ { &kSystems[0], 1000.0F, kBudget, true }, { &kSystems[1], 950.0F, kBudget } };
	CHECK(Flames::PickSystems(close, kLimit, kBudget) == Picked{ &kSystems[0] });
	Candidates clear{ { &kSystems[0], 1000.0F, kBudget, true }, { &kSystems[1], 850.0F, kBudget } };
	CHECK(Flames::PickSystems(clear, kLimit, kBudget) == Picked{ &kSystems[1] });
}

TEST_CASE("Flames fade with distance as the game's sprites do", "[sspp][flames]")
{
	constexpr Flames::DistanceFade fade{ .farEnd = 2000.0F, .farStart = 1000.0F, .nearEnd = 100.0F, .nearStart = 50.0F };
	CHECK(fade.At(50.0F) == 0.0F);
	CHECK(fade.At(75.0F) == Catch::Approx(0.5F));
	CHECK(fade.At(500.0F) == 1.0F);
	CHECK(fade.At(1500.0F) == Catch::Approx(0.5F));
	CHECK(fade.At(2000.0F) == 0.0F);

	constexpr Flames::DistanceFade never{};
	CHECK(never.At(1.0F) == 1.0F);
	CHECK(never.At(100000.0F) == 1.0F);
}
