#include <array>
#include <cstdint>
#include <span>

#include "Features/ScreenSpacePhysicalParticles/Core/NewbornRequests.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::Core::RouteNewbornRequests;

namespace
{
	struct FakeInitializer
	{
		bool ready{};
		int discards{};

		[[nodiscard]] bool IsReady() const noexcept { return ready; }
		void DiscardRequests() { ++discards; }
	};

	struct FakeSlot
	{
		std::uint32_t id{};
		FakeInitializer* initializer{};
	};
}

TEST_CASE("Newborn requests run on ready initializers and are discarded by the others", "[sspp][newborn]")
{
	FakeInitializer ready{ .ready = true };
	FakeInitializer unready;
	FakeInitializer idle;
	const std::array slots{ FakeSlot{ 0, &ready }, FakeSlot{ 1, &unready }, FakeSlot{ 2, &idle }, FakeSlot{ 3, nullptr } };

	CHECK(RouteNewbornRequests(std::span<const FakeSlot>(slots), 0b1011U) == 0b0001U);
	CHECK(ready.discards == 0);
	CHECK(unready.discards == 1);
	CHECK(idle.discards == 0);
}

TEST_CASE("A frame that consumed no newborn requests discards nothing", "[sspp][newborn]")
{
	FakeInitializer unready;
	const std::array slots{ FakeSlot{ 5, &unready } };

	CHECK(RouteNewbornRequests(std::span<const FakeSlot>(slots), 0U) == 0U);
	CHECK(unready.discards == 0);
}

TEST_CASE("Newborn requests use the initializer ID, not its position in the plan", "[sspp][newborn]")
{
	FakeInitializer first{ .ready = true };
	FakeInitializer second{ .ready = true };
	const std::array slots{ FakeSlot{ 4, &first }, FakeSlot{ 31, &second } };

	CHECK(RouteNewbornRequests(std::span<const FakeSlot>(slots), (1U << 4) | (1U << 31)) == ((1U << 4) | (1U << 31)));
	CHECK(RouteNewbornRequests(std::span<const FakeSlot>(slots), 1U) == 0U);
}
