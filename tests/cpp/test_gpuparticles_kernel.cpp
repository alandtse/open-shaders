#include "Features/GPUParticles/RuntimeKernel.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <vector>

using namespace GPUParticlesRuntime;

namespace
{
	std::shared_ptr<const ArchetypeRegistry> Presets()
	{
		std::vector<ArchetypeSummary> items(3);
		items[0] = { .name = "Smoke", .requestedQuota = 256, .lifeMax = 2.0f };
		items[1] = { .name = "Sparks", .requestedQuota = 64, .lifeMax = 0.5f };
		items[2] = { .name = "Big", .requestedQuota = 4096, .lifeMax = 1.0f };
		return std::make_shared<const ArchetypeRegistry>(std::move(items));
	}

	struct Kernel
	{
		RuntimeKernel kernel{ 16 };
		std::vector<PendingSlabClear> clears;

		explicit Kernel(uint32_t a_superblocks = 4)
		{
			kernel.ConfigurePool(0, a_superblocks, 1000);
			kernel.ResetAll(Presets());
			Step(0.0f);
		}

		bool Step(float a_dt, bool a_paused = false) { return kernel.ConsumeAndAdvance(a_dt, a_paused, clears); }
	};

	SpawnRequest At(const char* a_preset, float a_x = 0.0f, float a_seconds = -1.0f)
	{
		return { .presetName = a_preset, .worldPos = { a_x, 2.0f, 3.0f }, .durationSeconds = a_seconds };
	}
}

TEST_CASE("GPU particle kernel starts a spawned instance at the next drain", "[gpuparticles][kernel]")
{
	Kernel k;
	CHECK(k.kernel.Spawn(At("Nothing")) == kInvalidToken);
	const auto token = k.kernel.Spawn(At("Smoke", 7.0f));
	REQUIRE(token != kInvalidToken);
	CHECK(k.kernel.Find(token) == nullptr);
	k.Step(0.016f);
	const auto* record = k.kernel.Find(token);
	REQUIRE(record);
	CHECK(record->state == InstanceState::Active);
	CHECK(record->worldPos[0] == 7.0f);
	CHECK(k.kernel.Live().size() == 1);
	REQUIRE(k.clears.size() == 1);
	CHECK(k.clears[0].quota == 256);
	CHECK(k.clears[0].deadCountIndex == 1000 + TokenSlot(token));
}

TEST_CASE("GPU particle instances drain after their time and free everything", "[gpuparticles][kernel]")
{
	Kernel k;
	const auto token = k.kernel.Spawn(At("Sparks", 0.0f, 0.1f));
	k.Step(0.016f);
	k.Step(0.2f, true);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->state == InstanceState::Active);
	k.Step(0.2f);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->state == InstanceState::Draining);
	// the drain starts at the preset's longest life (0.5 s) and is not aged in the step that ended the effect: its last-born
	// particles skip that step's aging on the GPU
	CHECK(k.kernel.Find(token)->drainRemaining == 0.5f);
	k.Step(0.2f);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->drainRemaining > 0.29f);
	CHECK(k.kernel.Find(token)->drainRemaining < 0.31f);
	k.Step(0.6f);
	CHECK(k.kernel.Find(token) == nullptr);
	CHECK(k.kernel.Live().empty());
	CHECK(k.kernel.Slabs().FreeSuperblockCount() == 4);
	REQUIRE(k.clears.size() == 1);
	CHECK(k.clears[0].deadCountIndex == 1000 + TokenSlot(token));

	// every reaped instance gives its token back: the whole table fills, ends and fills again
	std::vector<InstanceToken> round;
	for (int spawn = 0; spawn < 16; ++spawn)
		round.push_back(k.kernel.Spawn(At("Sparks", 0.0f, 0.1f)));
	CHECK(std::ranges::none_of(round, [](InstanceToken a_t) { return a_t == kInvalidToken; }));
	for (int frame = 0; frame < 10; ++frame)
		k.Step(0.2f);
	CHECK(k.kernel.Live().empty());
	for (int spawn = 0; spawn < 16; ++spawn)
		CHECK(k.kernel.Spawn(At("Sparks")) != kInvalidToken);
}

TEST_CASE("GPU particle reap clears the ended instance's own dead count", "[gpuparticles][kernel]")
{
	Kernel k;
	const auto stays = k.kernel.Spawn(At("Smoke"));
	const auto ends = k.kernel.Spawn(At("Sparks", 0.0f, 0.1f));
	REQUIRE(TokenSlot(ends) != 0);
	k.Step(0.016f);
	for (int frame = 0; frame < 3 && k.kernel.Find(ends); ++frame)
		k.Step(0.3f);
	CHECK(k.kernel.Find(ends) == nullptr);
	REQUIRE(k.kernel.Find(stays));
	REQUIRE(k.clears.size() == 1);
	CHECK(k.clears[0].deadCountIndex == 1000 + TokenSlot(ends));
	CHECK(k.clears[0].quota == 64);
}

TEST_CASE("GPU particle kernel without a duration runs until reset", "[gpuparticles][kernel]")
{
	Kernel k;
	const auto token = k.kernel.Spawn(At("Sparks"));
	for (int frame = 0; frame < 100; ++frame)
		k.Step(0.5f);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->state == InstanceState::Active);
}

TEST_CASE("GPU particle kernel refuses a spawn the pool cannot hold and gives its token back", "[gpuparticles][kernel]")
{
	Kernel k{ 1 };
	const auto first = k.kernel.Spawn(At("Big"));
	k.Step(0.016f);
	REQUIRE(k.kernel.Find(first));
	CHECK(k.kernel.RefusedSpawns() == 0);

	const auto second = k.kernel.Spawn(At("Big"));
	REQUIRE(second != kInvalidToken);
	k.clears.clear();
	k.Step(0.016f);
	CHECK(k.kernel.Find(second) == nullptr);
	CHECK(k.kernel.RefusedSpawns() == 1);
	CHECK(k.kernel.Live().size() == 1);
	CHECK(k.clears.empty());

	for (int spawn = 0; spawn < 15; ++spawn)
		CHECK(k.kernel.Spawn(At("Sparks")) != kInvalidToken);
	CHECK(k.kernel.Spawn(At("Sparks")) == kInvalidToken);
	k.Step(0.016f);
	CHECK(k.kernel.Live().size() == 1);
	CHECK(k.kernel.Spawn(At("Sparks")) != kInvalidToken);
}

TEST_CASE("GPU particle kernel keeps the dense live list exact through churn", "[gpuparticles][kernel]")
{
	Kernel k{ 8 };
	std::vector<InstanceToken> tokens;
	for (int round = 0; round < 200; ++round) {
		for (int spawn = 0; spawn < 3; ++spawn) {
			const float seconds = 0.1f * static_cast<float>((round + spawn) % 4);
			if (const auto token = k.kernel.Spawn(At(spawn % 2 ? "Sparks" : "Smoke", 0.0f, seconds > 0.0f ? seconds : 0.05f)); token != kInvalidToken)
				tokens.push_back(token);
		}
		k.Step(0.1f);
		std::erase_if(tokens, [&](InstanceToken a_token) { return k.kernel.Find(a_token) == nullptr; });
		CHECK(k.kernel.Live().size() == tokens.size());
		for (const auto slot : k.kernel.Live()) {
			CHECK(k.kernel.Record(slot).state != InstanceState::Free);
			CHECK(k.kernel.Find(k.kernel.Record(slot).token) == &k.kernel.Record(slot));
		}
		CHECK(k.kernel.Live().size() <= 16);
	}
}

TEST_CASE("GPU particle kernel resets cleanly", "[gpuparticles][kernel]")
{
	Kernel k;
	const auto token = k.kernel.Spawn(At("Sparks"));
	REQUIRE(token != kInvalidToken);
	k.Step(0.016f);
	REQUIRE(k.kernel.Find(token));
	const auto queued = k.kernel.Spawn(At("Smoke"));
	k.kernel.ResetAll();
	CHECK(k.kernel.Find(token) == nullptr);
	CHECK(k.Step(0.016f));
	CHECK(k.kernel.Find(queued) == nullptr);
	CHECK_FALSE(k.Step(0.016f));
	CHECK(k.kernel.Live().empty());
	CHECK(k.kernel.Slabs().FreeSuperblockCount() == 4);
}
