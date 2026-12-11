#include "Features/GPUParticles/RuntimeKernel.h"

#include <catch2/catch_test_macros.hpp>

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
			kernel.ConfigurePool(0, a_superblocks, 1000, {});
			kernel.ResetAll(Presets());
			Step(0.0f);
		}

		bool Step(float a_dt, bool a_paused = false) { return kernel.ConsumeAndAdvance(a_dt, a_paused, clears); }
	};

	SpawnRequest At(const char* a_preset, float a_x = 0.0f)
	{
		return { .presetName = a_preset, .worldPos = { a_x, 2.0f, 3.0f } };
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

TEST_CASE("GPU particle overrides change only the fields they carry", "[gpuparticles][kernel]")
{
	Kernel k;
	const auto token = k.kernel.Spawn(At("Smoke", 5.0f));
	k.Step(0.016f);

	DynamicOverrides tint{ .fields = DynamicOverrides::kTint, .colorTint = { 1.0f, 0.0f, 0.0f, 1.0f } };
	REQUIRE(k.kernel.SetOverrides(token, tint));
	k.Step(0.016f);
	const auto* record = k.kernel.Find(token);
	REQUIRE(record);
	CHECK(record->worldPos[0] == 5.0f);
	CHECK(record->worldPos[1] == 2.0f);
	CHECK(record->colorTint[1] == 0.0f);
	CHECK(record->rateScale == 1.0f);

	DynamicOverrides move{ .fields = DynamicOverrides::kPosition | DynamicOverrides::kRate, .rateScale = 2.0f, .worldPos = { 9.0f, 8.0f, 7.0f } };
	REQUIRE(k.kernel.SetOverrides(token, move));
	k.Step(0.016f);
	CHECK(record->worldPos[0] == 9.0f);
	CHECK(record->rateScale == 2.0f);
	CHECK(record->colorTint[1] == 0.0f);
}

TEST_CASE("GPU particle bursts by tag land on the render thread and saturate", "[gpuparticles][kernel]")
{
	Kernel k;
	auto request = At("Sparks");
	request.hasTag = true;
	request.tagKey = { 42, HashTag("hands") };
	const auto token = k.kernel.Spawn(request);
	REQUIRE(k.kernel.BurstByTag(request.tagKey, 10));
	k.Step(0.016f);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->pendingBurstCount == 10);
	REQUIRE(k.kernel.Burst(token, UINT32_MAX));
	k.Step(0.016f);
	CHECK(k.kernel.Find(token)->pendingBurstCount == UINT32_MAX);
	REQUIRE(k.kernel.BurstByTag({ 42, HashTag("feet") }, 5));
	k.Step(0.016f);
	CHECK(k.kernel.Find(token)->pendingBurstCount == UINT32_MAX);
}

TEST_CASE("GPU particle tag reuse replaces the old instance even in a full pool", "[gpuparticles][kernel]")
{
	Kernel k{ 1 };
	auto request = At("Big");
	request.hasTag = true;
	request.tagKey = { 7, HashTag("aura") };
	const auto first = k.kernel.Spawn(request);
	k.Step(0.016f);
	REQUIRE(k.kernel.Find(first));

	const auto second = k.kernel.Spawn(request);
	k.Step(0.016f);
	CHECK(k.kernel.Find(first) == nullptr);
	REQUIRE(k.kernel.Find(second));
	CHECK(k.kernel.Live().size() == 1);

	const auto untagged = k.kernel.Spawn(At("Sparks"));
	k.Step(0.016f);
	CHECK(k.kernel.Find(untagged) == nullptr);
	CHECK(k.kernel.Find(second));
}

TEST_CASE("GPU particle owner stops reach every instance of one effect", "[gpuparticles][kernel]")
{
	Kernel k;
	const ActiveEffectKey owner{ 99, 3, 0x12345 };
	auto hands = At("Sparks");
	hands.hostKind = HostKind::ActiveEffectTriple;
	hands.effectKey = owner;
	auto body = At("Smoke");
	body.hostKind = HostKind::ActiveEffectTriple;
	body.effectKey = owner;
	const auto a = k.kernel.Spawn(hands);
	const auto b = k.kernel.Spawn(body);
	k.Step(0.016f);
	REQUIRE(k.kernel.StopByOwner(owner, false));
	k.Step(0.016f);
	CHECK(k.kernel.Find(a) == nullptr);
	CHECK(k.kernel.Find(b) == nullptr);
	CHECK(k.kernel.Live().empty());
	CHECK(k.kernel.Slabs().FreeSuperblockCount() == 4);
}

TEST_CASE("GPU particle instances drain after their time and free everything", "[gpuparticles][kernel]")
{
	Kernel k;
	auto request = At("Sparks");
	request.durationSeconds = 0.1f;
	const auto token = k.kernel.Spawn(request);
	k.Step(0.016f);
	k.Step(0.2f, true);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->state == InstanceState::Active);
	k.Step(0.2f);
	REQUIRE(k.kernel.Find(token));
	CHECK(k.kernel.Find(token)->state == InstanceState::Draining);
	CHECK_FALSE(k.kernel.Find(token)->active);
	k.Step(0.6f);
	CHECK(k.kernel.Find(token) == nullptr);
	CHECK(k.kernel.Live().empty());
	CHECK(k.kernel.Slabs().FreeSuperblockCount() == 4);
	CHECK_FALSE(k.kernel.Stop(token));
}

TEST_CASE("GPU particle kernel keeps the dense live list exact through churn", "[gpuparticles][kernel]")
{
	Kernel k{ 8 };
	std::vector<InstanceToken> tokens;
	for (int round = 0; round < 200; ++round) {
		for (int spawn = 0; spawn < 5; ++spawn)
			tokens.push_back(k.kernel.Spawn(At(spawn % 2 ? "Sparks" : "Smoke")));
		if (tokens.size() > 8) {
			k.kernel.Stop(tokens.front(), round % 3 == 0);
			tokens.erase(tokens.begin());
		}
		k.Step(0.1f);
		size_t live = 0;
		for (const auto token : tokens)
			live += k.kernel.Find(token) ? 1 : 0;
		uint32_t counted = 0;
		for (const auto slot : k.kernel.Live()) {
			CHECK(k.kernel.Record(slot).state != InstanceState::Free);
			++counted;
		}
		CHECK(counted >= live);
		CHECK(counted <= 16);
	}
}

TEST_CASE("GPU particle kernel bounds its queue and resets cleanly", "[gpuparticles][kernel]")
{
	Kernel k;
	const ActiveEffectKey owner{ 1, 1, 1 };
	for (size_t i = 0; i < RuntimeKernel::kMaxQueuedCommands; ++i)
		REQUIRE(k.kernel.StopByOwner(owner));
	CHECK_FALSE(k.kernel.StopByOwner(owner));
	CHECK(k.kernel.Spawn(At("Sparks")) == kInvalidToken);
	k.Step(0.016f);

	const auto token = k.kernel.Spawn(At("Sparks"));
	REQUIRE(token != kInvalidToken);
	k.Step(0.016f);
	REQUIRE(k.kernel.Find(token));
	k.kernel.ResetAll();
	CHECK(k.kernel.Find(token) == nullptr);
	CHECK_FALSE(k.kernel.Stop(token));
	CHECK(k.Step(0.016f));
	CHECK_FALSE(k.Step(0.016f));
	CHECK(k.kernel.Live().empty());
}
