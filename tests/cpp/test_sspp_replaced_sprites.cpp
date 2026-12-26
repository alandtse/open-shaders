#include "Features/ScreenSpacePhysicalParticles/Utils/ReplacedSprites.h"

#include <catch2/catch_test_macros.hpp>

namespace ReplacedSprites = ScreenSpacePhysicalParticles::ReplacedSprites;

namespace
{
	struct Tracked
	{
		std::uint32_t missedFrames{};
	};
	constexpr int kSystems[2]{};
	constexpr std::uint32_t kFrame = 100;
}

TEST_CASE("Tracked effects are forgotten once the game stops updating them", "[sspp][sprites]")
{
	std::vector<Tracked> effects(2);
	for (std::uint32_t frame = 0; frame < ReplacedSprites::kMaximumMissedFrames; ++frame) {
		ReplacedSprites::AgeTracked(effects, false);
		effects.front().missedFrames = 0;
	}
	REQUIRE(effects.size() == 2);
	ReplacedSprites::AgeTracked(effects, false);
	REQUIRE(effects.size() == 1);
	CHECK(effects.front().missedFrames == 1);
}

TEST_CASE("Tracked effects do not age while time stands still", "[sspp][sprites]")
{
	std::vector<Tracked> effects{ { ReplacedSprites::kMaximumMissedFrames } };
	for (std::uint32_t frame = 0; frame < 2 * ReplacedSprites::kMaximumMissedFrames; ++frame)
		ReplacedSprites::AgeTracked(effects, true);
	REQUIRE(effects.size() == 1);
	ReplacedSprites::AgeTracked(effects, false);
	CHECK(effects.empty());
}

TEST_CASE("A replacement is drawn exactly for the sprites the world pass left out", "[sspp][sprites]")
{
	ReplacedSprites::HiddenSystems<int> hidden;
	CHECK_FALSE(hidden.Skip(&kSystems[0], kFrame));
	CHECK(hidden.Take(kFrame).empty());

	hidden.Pick({ &kSystems[0] }, kFrame);
	CHECK(hidden.Skip(&kSystems[0], kFrame + 1));
	CHECK_FALSE(hidden.Skip(&kSystems[1], kFrame + 1));
	CHECK(hidden.Take(kFrame + 1) == std::vector<const int*>{ &kSystems[0] });
	CHECK_FALSE(hidden.Skip(&kSystems[0], kFrame + 1));
}

TEST_CASE("A picked system the game no longer draws gets no replacement", "[sspp][sprites]")
{
	ReplacedSprites::HiddenSystems<int> hidden;
	hidden.Pick({ &kSystems[0], &kSystems[1] }, kFrame);
	CHECK(hidden.Skip(&kSystems[1], kFrame + 1));
	CHECK(hidden.Take(kFrame + 1) == std::vector<const int*>{ &kSystems[1] });
}

TEST_CASE("Sprites return when their replacement stops drawing", "[sspp][sprites]")
{
	ReplacedSprites::HiddenSystems<int> hidden;
	hidden.Pick({ &kSystems[0] }, kFrame);
	const std::uint32_t stale = kFrame + ReplacedSprites::kHiddenFrames + 1;
	CHECK_FALSE(hidden.Skip(&kSystems[0], stale));
	CHECK(hidden.Take(stale).empty());
}
