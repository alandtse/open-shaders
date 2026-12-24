#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

#include "Features/ScreenSpacePhysicalParticles/Core/IdleTracker.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::Core::IdleTracker;
using ScreenSpacePhysicalParticles::Core::ResidentLifetime;

TEST_CASE("Particle pool counts as busy until a readback of the current epoch finds it empty", "[sspp][idle]")
{
	IdleTracker tracker;
	CHECK(tracker.Advance(0, false, 1.0F) == 0.0);
	tracker.Observe(0, false);
	CHECK(tracker.Advance(0, false, 1.0F) == 0.0);
	tracker.Observe(0, true);
	CHECK(tracker.Advance(0, false, 0.5F) == 0.5);
	CHECK(tracker.Advance(0, false, 0.0F) == 0.5);
	CHECK(tracker.Advance(0, false, 0.25F) == 0.75);
	CHECK(tracker.EmptySeconds() == 0.75);
}

TEST_CASE("A newer particle request outdates every earlier empty readback", "[sspp][idle]")
{
	IdleTracker tracker;
	tracker.Observe(4, true);
	CHECK(tracker.Advance(4, false, 1.0F) == 1.0);
	CHECK(tracker.Advance(5, false, 1.0F) == 0.0);
	tracker.Observe(4, true);
	CHECK(tracker.Advance(5, false, 1.0F) == 0.0);
	tracker.Observe(5, true);
	CHECK(tracker.Advance(5, false, 1.0F) == 1.0);
}

TEST_CASE("Queued work and resets restart the empty time", "[sspp][idle]")
{
	IdleTracker tracker;
	tracker.Observe(1, true);
	CHECK(tracker.Advance(1, false, 1.0F) == 1.0);
	CHECK(tracker.Advance(1, true, 1.0F) == 0.0);
	CHECK(tracker.Advance(1, false, 1.0F) == 1.0);
	tracker.Reset();
	CHECK(tracker.EmptySeconds() == 0.0);
	CHECK(tracker.Advance(0, false, 1.0F) == 0.0);
}

TEST_CASE("Delayed readbacks never report an occupied pool as empty", "[sspp][idle]")
{
	// Mirrors the runtime: a request bumps the epoch when queued, a frame records the epoch it was submitted with,
	// counters come back several frames later, and nothing is simulated or read back while idle.
	struct Readback
	{
		int due;
		std::uint32_t epoch;
		bool empty;
	};
	constexpr double kIdleAfter = 0.2;
	constexpr float kFrameSeconds = 0.01F;
	std::mt19937 random(1741);
	for (int run = 0; run < 50; ++run) {
		IdleTracker tracker;
		std::vector<int> lifetimes, queued;
		std::deque<Readback> readbacks;
		std::uint32_t epoch{};
		int idleFrames{};
		for (int frame = 0; frame < 2000; ++frame) {
			if (random() % 200 == 0) {
				queued.push_back(1 + int(random() % 60));
				++epoch;
			}
			const bool idle = tracker.Advance(epoch, !queued.empty(), kFrameSeconds) > kIdleAfter;
			if (idle) {
				CHECK(queued.empty());
				CHECK(lifetimes.empty());
				++idleFrames;
				continue;
			}
			while (!readbacks.empty() && readbacks.front().due <= frame) {
				tracker.Observe(readbacks.front().epoch, readbacks.front().empty);
				readbacks.pop_front();
			}
			const auto submittedEpoch = epoch;
			lifetimes.insert(lifetimes.end(), queued.begin(), queued.end());
			queued.clear();
			std::erase_if(lifetimes, [](int& remaining) { return --remaining <= 0; });
			if (frame % 15 == 0)
				readbacks.push_back({ frame + 1 + int(random() % 4), submittedEpoch, lifetimes.empty() });
		}
		CHECK(idleFrames > 0);
	}
}

TEST_CASE("A shorter lifetime applies only once every longer-lived record has expired", "[sspp][idle]")
{
	ResidentLifetime lifetime;
	CHECK(lifetime.Seconds() == 0.0F);
	lifetime.Record(0.0F, 10.0F);
	CHECK(lifetime.Seconds() == 10.0F);
	lifetime.Record(1.0F, 2.0F);
	CHECK(lifetime.Seconds() == 10.0F);
	lifetime.Record(9.0F, 2.0F);
	CHECK(lifetime.Seconds() == 10.0F);
	lifetime.Record(10.0F, 2.0F);
	CHECK(lifetime.Seconds() == 2.0F);
	lifetime.Record(10.5F, 30.0F);
	CHECK(lifetime.Seconds() == 30.0F);
	lifetime.Reset();
	CHECK(lifetime.Seconds() == 0.0F);
}

TEST_CASE("Records never outlive the bound while the lifetime changes", "[sspp][idle]")
{
	struct Record
	{
		float expiry;
		float lifetime;
	};
	constexpr std::array lifetimes{ 0.5F, 1.25F, 7.0F, 20.0F };
	constexpr float frameSeconds = 0.25F;
	constexpr int frames = 20000;
	std::mt19937 random(11);
	ResidentLifetime bound;
	std::vector<Record> alive;
	float current = lifetimes.front();
	bool outlived = false;
	int tight = 0;
	for (int frame = 0; frame < frames; ++frame) {
		const float now = static_cast<float>(frame) * frameSeconds;
		if (random() % 40 == 0)
			current = lifetimes[random() % lifetimes.size()];
		std::erase_if(alive, [&](const Record& a_record) { return a_record.expiry <= now; });
		alive.push_back({ now + current, current });
		bound.Record(now, current);
		const auto longest = std::ranges::max(alive, {}, &Record::lifetime).lifetime;
		outlived |= bound.Seconds() < longest;
		tight += bound.Seconds() == longest;
	}
	CHECK_FALSE(outlived);
	CHECK(tight > frames / 2);
}
