#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <random>
#include <vector>

#include "Features/ScreenSpacePhysicalParticles/Core/FeatureActivity.h"
#include "Features/ScreenSpacePhysicalParticles/Core/IdleTracker.h"

#include <catch2/catch_test_macros.hpp>

using ScreenSpacePhysicalParticles::Core::IdleTracker;
using ScreenSpacePhysicalParticles::Core::ParticleUses;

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

namespace
{
	constexpr std::size_t kFeatures = 3;
	using Activity = ScreenSpacePhysicalParticles::Core::FeatureActivity<kFeatures>;
	using Counts = std::array<std::uint32_t, kFeatures>;
	constexpr double kNever = std::numeric_limits<double>::infinity();
}

TEST_CASE("Work nothing ever requested stays idle", "[sspp][idle]")
{
	Activity activity;
	activity.Advance(1.0F);
	CHECK(activity.EmptySeconds(&ParticleUses::renderClasses, 0) == kNever);
	activity.Request(0, { .renderClasses = 0b010, .eventRoutes = 0b001 });
	activity.Advance(1.0F);
	CHECK(activity.EmptySeconds(&ParticleUses::renderClasses, 1) == 0.0);
	CHECK(activity.EmptySeconds(&ParticleUses::eventRoutes, 0) == 0.0);
	CHECK(activity.EmptySeconds(&ParticleUses::renderClasses, 0) == kNever);
	CHECK(activity.EmptySeconds(&ParticleUses::persistentLists, 0) == kNever);
	CHECK(activity.WindEmptySeconds() == kNever);
	activity.Reset();
	CHECK(activity.EmptySeconds(&ParticleUses::renderClasses, 1) == kNever);
}

TEST_CASE("Shared work rests only after its last user", "[sspp][idle]")
{
	Activity activity;
	activity.Request(0, { .eventRoutes = 0b1 });
	activity.Request(1, { .eventRoutes = 0b1, .wind = true });
	activity.Observe(activity.Epochs(), Counts{ 0, 5, 0 });
	activity.Advance(1.0F);
	CHECK(activity.EmptySeconds(&ParticleUses::eventRoutes, 0) == 0.0);
	CHECK(activity.WindEmptySeconds() == 0.0);
	activity.Observe(activity.Epochs(), Counts{});
	activity.Advance(0.5F);
	CHECK(activity.EmptySeconds(&ParticleUses::eventRoutes, 0) == 0.5);
	CHECK(activity.WindEmptySeconds() == 0.5);
	activity.Request(0, { .eventRoutes = 0b1 });
	activity.Advance(0.5F);
	CHECK(activity.EmptySeconds(&ParticleUses::eventRoutes, 0) == 0.0);
	CHECK(activity.WindEmptySeconds() == 1.0);
}

TEST_CASE("Skipped work never has a live particle or an unfinished leftover", "[sspp][idle]")
{
	// Mirrors the runtime: requests arrive, empty times advance, idle work is skipped, particles simulate, and every
	// 15th frame a counter readback starts that returns several frames later. A landing leaves a mark for kLinger.
	struct Readback
	{
		int due;
		Activity::RequestEpochs epochs;
		Counts live;
	};
	constexpr std::array uses{
		ParticleUses{ .renderClasses = 0b001, .eventRoutes = 0b01 },
		ParticleUses{ .renderClasses = 0b010, .eventRoutes = 0b11, .wind = true },
		ParticleUses{ .renderClasses = 0b010, .persistentLists = 0b1, .wind = true }
	};
	constexpr std::array<double, 2> kLinger{ 0.0, 0.8 };
	constexpr float kFrameSeconds = 0.01F;
	std::mt19937 random(1741);
	for (int run = 0; run < 50; ++run) {
		Activity activity;
		std::array<std::vector<int>, kFeatures> lifetimes;
		std::array<int, kFeatures> emitterFrames{};
		std::array<int, 2> marksUntil{};
		std::deque<Readback> readbacks;
		std::array<int, 2> skippedClasses{}, skippedRoutes{};
		for (int frame = 0; frame < 3000; ++frame) {
			for (std::uint32_t feature = 0; feature < kFeatures; ++feature) {
				if (random() % 400 == 0)
					emitterFrames[feature] = 1 + int(random() % 100);
				const bool emitting = emitterFrames[feature] > 0 && emitterFrames[feature]-- > 0;
				if (!emitting && random() % 300 != 0)
					continue;
				activity.Request(feature, uses[feature]);
				if (!emitting || random() % 10 == 0)
					lifetimes[feature].push_back(1 + int(random() % 60));
			}
			activity.Advance(kFrameSeconds);

			const auto hasUser = [&](std::uint32_t ParticleUses::* kind, std::uint32_t id) {
				for (std::size_t feature = 0; feature < kFeatures; ++feature)
					if (((uses[feature].*kind >> id) & 1U) != 0 && !lifetimes[feature].empty())
						return true;
				return false;
			};
			for (std::uint32_t id = 0; id < 2; ++id) {
				if (activity.EmptySeconds(&ParticleUses::renderClasses, id) > 0.0) {
					CHECK_FALSE(hasUser(&ParticleUses::renderClasses, id));
					++skippedClasses[id];
				}
				if (activity.EmptySeconds(&ParticleUses::eventRoutes, id) > kLinger[id]) {
					CHECK_FALSE(hasUser(&ParticleUses::eventRoutes, id));
					CHECK(marksUntil[id] <= frame);
					++skippedRoutes[id];
				}
			}
			if (activity.EmptySeconds(&ParticleUses::persistentLists, 0) > 0.0)
				CHECK_FALSE(hasUser(&ParticleUses::persistentLists, 0));
			if (activity.WindEmptySeconds() > 0.0)
				CHECK((lifetimes[1].empty() && lifetimes[2].empty()));

			while (!readbacks.empty() && readbacks.front().due <= frame) {
				activity.Observe(readbacks.front().epochs, readbacks.front().live);
				readbacks.pop_front();
			}
			Counts live{};
			for (std::size_t feature = 0; feature < kFeatures; ++feature) {
				const auto landed = std::erase_if(lifetimes[feature], [](int& remaining) { return --remaining <= 0; });
				live[feature] = static_cast<std::uint32_t>(lifetimes[feature].size());
				for (std::uint32_t id = 0; id < 2; ++id)
					if (landed != 0 && ((uses[feature].eventRoutes >> id) & 1U) != 0)
						marksUntil[id] = frame + int(kLinger[id] / kFrameSeconds);
			}
			if (frame % 15 == 0)
				readbacks.push_back({ frame + 1 + int(random() % 4), activity.Epochs(), live });
		}
		for (std::uint32_t id = 0; id < 2; ++id) {
			CHECK(skippedClasses[id] > 0);
			CHECK(skippedRoutes[id] > 0);
		}
	}
}
