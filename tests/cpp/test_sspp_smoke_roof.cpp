#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeRoof.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <functional>
#include <optional>
#include <vector>

namespace Smoke = ScreenSpacePhysicalParticles::Smoke;

namespace
{
	constexpr float kRadius = 20.0F;
	constexpr float kFrame = 1.0F / 60.0F;
	constexpr float kRise = 1.0F;
	constexpr float kRoof = 150.0F;
	constexpr float kGap = Smoke::kRoofGapRadii * kRadius;
	const float3 kFire{ 0.0F, 0.0F, 0.0F };

	/** @brief A place described by its ceiling and by which points lie beyond a wall. */
	struct Room
	{
		std::function<float(float, float)> ceiling = [](float, float) { return Smoke::kNoRoof; };
		std::function<bool(const float3&)> outside = [](const float3&) { return false; };

		[[nodiscard]] float Ceiling(float a_x, float a_y) const { return ceiling(a_x, a_y); }
		[[nodiscard]] bool HasWall(const float3& a_from, const float3& a_to) const { return outside(a_from) != outside(a_to); }
	};

	/** @brief One puff that the game moves straight up, a frame at a time. */
	struct Climb
	{
		float seed{ 1.0F };
		float3 place{};
		std::optional<Smoke::RoofTrack> track;
		float age{};

		const Smoke::RoofTrack& Move(const Room& a_room, const float3& a_move = { 0.0F, 0.0F, kRise })
		{
			age += kFrame;
			place += a_move;
			track = Smoke::AdvanceRoof(track ? &*track : nullptr, { seed, age, place, kRadius }, kFire, a_room);
			return *track;
		}
	};

	float Sideways(const float3& a_point) { return std::hypot(a_point.x, a_point.y); }
	Room FlatRoof(float a_halfWidth)
	{
		return { .ceiling = [a_halfWidth](float x, float y) { return std::max(std::abs(x), std::abs(y)) < a_halfWidth ? kRoof : Smoke::kNoRoof; } };
	}
}

TEST_CASE("Smoke in the open goes where the game sends it", "[sspp][smoke]")
{
	Climb puff;
	for (int frame = 0; frame < 300; ++frame) {
		const auto& track = puff.Move({}, { 0.5F, -0.25F, kRise });
		REQUIRE(float3::Distance(track.center, puff.place) < 0.01F);
		REQUIRE(track.visibility == 1.0F);
		REQUIRE(track.Growth() == 1.0F);
	}
}

TEST_CASE("Smoke spreads out below a roof instead of passing it", "[sspp][smoke]")
{
	const Room room = FlatRoof(1000.0F);
	Climb puff;
	float growth = 1.0F;
	for (int frame = 0; frame < 300; ++frame) {
		const auto& track = puff.Move(room);
		REQUIRE(track.center.z <= kRoof - kGap + 0.01F);
		REQUIRE(track.visibility > 0.99F);
		REQUIRE(track.Growth() >= growth);
		growth = track.Growth();
	}
	// All the rise the roof stopped became sliding.
	CHECK(Sideways(puff.track->center) == Catch::Approx(300.0F - (kRoof - kGap)).margin(1.0F));
	CHECK(growth > 1.5F);
}

TEST_CASE("Smoke spreads in every direction", "[sspp][smoke]")
{
	const Room room = FlatRoof(1000.0F);
	float3 sum{};
	constexpr int kPuffs = 32;
	for (int index = 0; index < kPuffs; ++index) {
		Climb puff{ .seed = 3.0F + 0.137F * static_cast<float>(index) };
		for (int frame = 0; frame < 240; ++frame)
			(void)puff.Move(room);
		sum += puff.track->center / Sideways(puff.track->center);
	}
	CHECK(Sideways(sum) / kPuffs < 0.35F);
}

TEST_CASE("Smoke rises again beyond the roof's edge", "[sspp][smoke]")
{
	const Room room = FlatRoof(60.0F);
	Climb puff;
	for (int frame = 0; frame < 400; ++frame)
		(void)puff.Move(room);
	CHECK(std::max(std::abs(puff.track->center.x), std::abs(puff.track->center.y)) >= 60.0F);
	CHECK(puff.track->center.z > kRoof + 50.0F);
	CHECK(puff.track->visibility == 1.0F);
}

TEST_CASE("Walls keep smoke in the room", "[sspp][smoke]")
{
	Room room = FlatRoof(1000.0F);
	room.outside = [](const float3& point) { return std::max(std::abs(point.x), std::abs(point.y)) > 80.0F; };
	for (int index = 0; index < 16; ++index) {
		Climb puff{ .seed = 3.0F + 0.137F * static_cast<float>(index) };
		for (int frame = 0; frame < 600; ++frame)
			REQUIRE_FALSE(room.outside(puff.Move(room, { 0.3F, 0.0F, kRise }).center));
	}
}

TEST_CASE("Smoke in a tent flows along the ridge and out of its ends", "[sspp][smoke]")
{
	// The ridge runs along y; the sides fall away steeply.
	const Room room{ .ceiling = [](float x, float y) { return std::abs(y) < 120.0F ? kRoof - 1.5F * std::abs(std::floor(x / 24.0F + 0.5F) * 24.0F) : Smoke::kNoRoof; } };
	int left = 0;
	constexpr int kPuffs = 16;
	for (int index = 0; index < kPuffs; ++index) {
		Climb puff{ .seed = 3.0F + 0.137F * static_cast<float>(index) };
		for (int frame = 0; frame < 900 && std::abs(puff.place.z) < 850.0F; ++frame) {
			const auto& track = puff.Move(room);
			if (std::abs(track.center.y) < 120.0F)
				REQUIRE(std::abs(track.center.x) < 48.0F);
		}
		left += std::abs(puff.track->center.y) >= 120.0F ? 1 : 0;
	}
	CHECK(left == kPuffs);
}

TEST_CASE("Smoke from an open fire drifts over a neighbouring roof unchanged", "[sspp][smoke]")
{
	const Room room{ .ceiling = [](float x, float) { return x > 100.0F ? kRoof : Smoke::kNoRoof; } };
	Climb puff{ .place = { 60.0F, 0.0F, 200.0F } };
	for (int frame = 0; frame < 200; ++frame) {
		const auto& track = puff.Move(room, { 1.0F, 0.0F, 0.0F });
		REQUIRE(float3::Distance(track.center, puff.place) < 0.01F);
		REQUIRE(track.visibility == 1.0F);
	}
}

TEST_CASE("Smoke first seen above the roof over its fire is put below it", "[sspp][smoke]")
{
	Climb puff{ .place = { 0.0F, 0.0F, 300.0F } };
	const auto& track = puff.Move(FlatRoof(1000.0F));
	CHECK(track.center.z <= kRoof - kGap + 0.01F);
	CHECK(Sideways(track.center) > 100.0F);
}

TEST_CASE("A lower roof never moves smoke down at once", "[sspp][smoke]")
{
	Climb puff{ .place = { 0.0F, 0.0F, 145.0F } };
	(void)puff.Move({}, {});
	const auto& track = puff.Move(FlatRoof(1000.0F), {});
	CHECK(145.0F - track.center.z <= Smoke::kRoofShiftSpeed * kFrame + 0.01F);
}

TEST_CASE("A roof map looks columns and walls up once and notices later changes", "[sspp][smoke]")
{
	Smoke::RoofMap map;
	int lookups = 0;
	int rays = 0;
	bool door = false;
	float roof = kRoof;
	const auto find = [&](float x, float) { ++lookups; return x < 0.0F ? roof : Smoke::kNoRoof; };
	const auto blocked = [&](const float3&, const float3&) { ++rays; return !door; };
	CHECK(map.Ceiling(-1.0F, 5.0F, find) == kRoof);
	CHECK(map.Ceiling(-20.0F, 1.0F, find) == kRoof);
	CHECK(lookups == 1);
	CHECK(map.Ceiling(1.0F, 5.0F, find) == Smoke::kNoRoof);
	CHECK(map.Columns() == 2);
	CHECK(map.Lowest() == kRoof);

	const float3 west{ -5.0F, 5.0F, 50.0F };
	const float3 east{ 5.0F, 5.0F, 50.0F };
	CHECK_FALSE(map.HasWall(west, { -9.0F, 5.0F, 50.0F }, find, blocked));
	CHECK(rays == 0);
	CHECK(map.HasWall(west, east, find, blocked));
	CHECK(map.HasWall(west, east, find, blocked));
	CHECK(rays == 1);

	roof = 90.0F;
	door = true;
	map.RefreshNext(find);
	map.RefreshNext(find);
	CHECK(lookups == 4);
	CHECK(map.Ceiling(-1.0F, 5.0F, find) == 90.0F);
	CHECK_FALSE(map.HasWall(west, east, find, blocked));
}
