#include "Utils/LightingOwnership.h"

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <vector>

TEST_CASE("Geometry ownership preserves full LLF and lighting-only fallback", "[lighting]")
{
	int populated = 0;
	int classified = 0;
	const auto populate = [&] { ++populated; };
	const auto lighting = [&] {
		++classified;
		return true;
	};
	const auto effect = [&] {
		++classified;
		return false;
	};

	CHECK_FALSE(LightingOwnership::PopulateIfOwned(false, true, lighting, populate));
	CHECK(populated == 0);
	CHECK(classified == 0);
	CHECK(LightingOwnership::PopulateIfOwned(true, true, lighting, populate));
	CHECK_FALSE(LightingOwnership::PopulateIfOwned(true, true, effect, populate));
	CHECK(populated == 1);
	CHECK(classified == 2);
	CHECK(LightingOwnership::PopulateIfOwned(true, false, effect, populate));
	CHECK(populated == 2);
	CHECK(classified == 2);
}

TEST_CASE("Particle queue retains the captured payload and skips replaced live data", "[lighting]")
{
	using Payload = std::shared_ptr<int>;
	std::vector<Payload> queued;
	auto live = std::make_shared<int>(1);
	std::weak_ptr<int> original = live;
	Payload captured;
	LightingOwnership::CapturePayload(captured, live);
	REQUIRE(LightingOwnership::TryEnqueue(queued, captured, 1));
	CHECK_FALSE(captured);
	CHECK(LightingOwnership::PayloadForCollection(queued.front(), live) == live.get());

	live = std::make_shared<int>(2);
	CHECK_FALSE(original.expired());
	CHECK(LightingOwnership::PayloadForCollection(queued.front(), live) == nullptr);
	std::vector<Payload> retired;
	retired.swap(queued);
	retired.clear();
	CHECK(original.expired());
	CHECK(live.use_count() == 1);
}

TEST_CASE("Rejected particle enqueue does not transfer ownership", "[lighting]")
{
	using Payload = std::shared_ptr<int>;
	std::vector<Payload> queued{ std::make_shared<int>(1) };
	auto live = std::make_shared<int>(2);
	std::weak_ptr<int> original = live;
	{
		Payload captured;
		LightingOwnership::CapturePayload(captured, live);
		REQUIRE_FALSE(LightingOwnership::TryEnqueue(queued, captured, 1));
		CHECK(captured == live);
		CHECK(*queued.front() == 1);
		live = std::make_shared<int>(3);
		CHECK_FALSE(original.expired());
		CHECK(LightingOwnership::PayloadForCollection(captured, live) == nullptr);
	}
	CHECK(original.expired());
	CHECK(queued.size() == 1);
	CHECK(live.use_count() == 1);
}
