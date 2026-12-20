#include "Utils/LightingOwnership.h"

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

TEST_CASE("Render pass filters preserve particle observation and reject stale geometry", "[lighting]")
{
	using LightingOwnership::ShouldSkipRenderPass;
	std::string calls;
	bool cullParticle = false;
	bool skipFeature = false;
	const auto observe = [&] {
		calls += 'P';
		return cullParticle;
	};
	const auto filter = [&] {
		calls += 'F';
		return skipFeature;
	};

	SECTION("Ordinary draws observe particles before a feature can veto the draw")
	{
		skipFeature = true;
		CHECK(ShouldSkipRenderPass<false>(observe, filter));
		CHECK(calls == "PF");
	}
	SECTION("Culled particles bypass ordinary feature filters")
	{
		cullParticle = true;
		CHECK(ShouldSkipRenderPass<false>(observe, filter));
		CHECK(calls == "P");
	}
	SECTION("Stale shadow passes are rejected before touching particle data")
	{
		skipFeature = true;
		CHECK(ShouldSkipRenderPass<true>(observe, filter));
		CHECK(calls == "F");
	}
	SECTION("Both paths admit a valid draw and visit each filter once")
	{
		CHECK_FALSE(ShouldSkipRenderPass<false>(observe, filter));
		CHECK(calls == "PF");
		calls.clear();
		CHECK_FALSE(ShouldSkipRenderPass<true>(observe, filter));
		CHECK(calls == "FP");
	}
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

TEST_CASE("Geometry ownership follows runtime unload and session changes", "[lighting]")
{
	using LightingOwnership::GeometryActivation;
	CHECK_FALSE(GeometryActivation{}.IsEnabled());
	bool loaded = true;
	const GeometryActivation ordinary{ .loaded = &loaded };
	CHECK(ordinary.IsEnabled());
	loaded = false;
	CHECK_FALSE(ordinary.IsEnabled());

	static bool active;
	const GeometryActivation session{ .sessionActive = [] { return active; } };
	active = false;
	CHECK_FALSE(session.IsEnabled());
	active = true;
	CHECK(session.IsEnabled());
}
