#include "Features/GPUParticles/FramePlan.h"

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <vector>

using namespace GPUParticlesRuntime;

namespace
{
	constexpr uint32_t kDeadCountBase = 7;

	struct Rig
	{
		RuntimeKernel kernel{ 16 };
		std::vector<EmitterParams> params;
		std::vector<PendingSlabClear> clears;
		FramePlan plan;

		Rig()
		{
			kernel.ConfigurePool(0, 4, kDeadCountBase);
			kernel.ResetAll(std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{
				{ .name = "steady", .requestedQuota = 200, .lifeMax = 2.0f },
				{ .name = "still", .requestedQuota = 64, .lifeMax = 1.0f },
			}));
			params = {
				{ .rate = 120.0f, .maxPerFrame = 1000, .spread = 0.25f, .speedMin = 1.0f, .speedMax = 2.0f, .gravity = { 0.0f, 0.0f, -9.0f }, .lifeMin = 1.0f, .lifeMax = 2.0f, .shapeType = 2, .shapeMode = 3, .radius = 5.0f, .height = 8.0f, .surfaceBias = 0.5f },
				{ .rate = 0.0f, .maxPerFrame = 1000 },
			};
		}

		InstanceToken Spawn(const char* a_preset, float a_x = 0.0f, float a_seconds = -1.0f)
		{
			return kernel.Spawn({ .presetName = a_preset, .worldPos = { a_x, 2.0f, 3.0f }, .durationSeconds = a_seconds });
		}

		void Frame(float a_dt = 0.1f, bool a_paused = false, uint32_t a_budget = 100000)
		{
			kernel.ConsumeAndAdvance(a_dt, a_paused, clears);
			BuildFramePlan(kernel, params, kDeadCountBase, a_dt, a_paused, a_budget, plan);
		}
	};
}

TEST_CASE("GPU particle frame plan mirrors the shader structs' rows", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("steady", 10.0f);
	rig.Frame();

	REQUIRE(rig.plan.instances.size() == 1);
	const auto& row = rig.plan.instances[0];
	const auto* record = rig.kernel.Find(token);
	REQUIRE(record);
	CHECK(row.positionAndRadius[0] == 10.0f);
	CHECK(row.positionAndRadius[3] == 5.0f);
	CHECK(row.prevPositionAndSpread[0] == 10.0f);
	CHECK(row.prevPositionAndSpread[3] == 0.25f);
	CHECK(row.gravityAndSpeedMax[2] == -9.0f);
	CHECK(row.gravityAndSpeedMax[3] == 2.0f);
	CHECK(row.lifeAndSurfaceBias[2] == 0.5f);
	CHECK(row.halfExtentsAndHeight[3] == 8.0f);
	CHECK(row.slotParams[0] == record->slab.slotBase);
	CHECK(row.slotParams[1] == 256);
	CHECK(row.slotParams[2] == TokenSlot(token));
	CHECK(row.slotParams[3] == kDeadCountBase + TokenSlot(token));
	CHECK(row.shapeParams[0] == 2);
	CHECK(row.shapeParams[1] == 3);
	CHECK(row.shapeParams[3] == 1);

	REQUIRE(rig.plan.chunks.size() == 4);
	for (uint32_t index = 0; index < 4; ++index) {
		CHECK(rig.plan.chunks[index].chunkBase == record->slab.slotBase + index * kChunkSlots);
		CHECK(rig.plan.chunks[index].instanceRow == 0);
	}
	REQUIRE(rig.plan.prefix.size() == 1);
	CHECK(rig.plan.prefix[0].prefixStart == 0);
	CHECK(rig.plan.prefix[0].prefixEnd == 12);
	CHECK(rig.plan.prefix[0].spawnCount == 12);
	CHECK(rig.plan.totalSpawns == 12);
}

TEST_CASE("GPU particle frame plan lays spawn lanes end to end", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.Spawn("steady");
	rig.Spawn("still");
	const auto third = rig.Spawn("steady");
	rig.Frame();

	REQUIRE(rig.plan.instances.size() == 3);
	REQUIRE(rig.plan.prefix.size() == 2);
	uint32_t lane = 0;
	for (const auto& entry : rig.plan.prefix) {
		CHECK(entry.prefixStart == lane);
		CHECK(entry.prefixEnd == lane + entry.spawnCount);
		CHECK(entry.instanceRow < rig.plan.instances.size());
		CHECK(rig.plan.instances[entry.instanceRow].shapeParams[0] == 2);
		lane = entry.prefixEnd;
	}
	CHECK(lane == rig.plan.totalSpawns);
	CHECK(rig.plan.totalSpawns == 12 + 12);
	CHECK(rig.kernel.Find(third)->hasLastWorldPos);
}

TEST_CASE("GPU particle frame plan cuts spawns at the frame budget and carries no debt", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.Spawn("steady");
	rig.Spawn("steady");
	rig.Frame(0.1f, false, 20);
	CHECK(rig.plan.totalSpawns == 20);
	REQUIRE(rig.plan.prefix.size() == 2);
	CHECK(rig.plan.prefix[0].spawnCount + rig.plan.prefix[1].spawnCount == 20);
	rig.Frame(0.1f, false, 20);
	CHECK(rig.plan.totalSpawns == 20);
	rig.Frame(0.1f, false, 100000);
	CHECK(rig.plan.totalSpawns == 24);
	rig.Frame(0.1f, false, 0);
	CHECK(rig.plan.prefix.empty());
	CHECK(rig.plan.instances.size() == 2);
}

TEST_CASE("GPU particle frame plan spawns nothing while paused", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("steady");
	rig.Frame(0.1f, true);
	REQUIRE(rig.plan.instances.size() == 1);
	CHECK(rig.plan.instances[0].shapeParams[3] == 0);
	CHECK(rig.plan.chunks.size() == 4);
	CHECK(rig.plan.prefix.empty());
	CHECK(rig.kernel.Find(token)->spawnCarry == 0.0f);
	CHECK_FALSE(rig.kernel.Find(token)->hasLastWorldPos);
}

TEST_CASE("GPU particle frame plan keeps a draining instance's rows and spawns only while active", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("steady", 0.0f, 0.05f);
	rig.Frame(0.1f);
	REQUIRE(rig.kernel.Find(token));
	CHECK(rig.kernel.Find(token)->state == InstanceState::Draining);
	REQUIRE(rig.plan.instances.size() == 1);
	CHECK(rig.plan.instances[0].shapeParams[3] == 1);
	CHECK(rig.plan.totalSpawns == 6);
	CHECK(rig.plan.chunks.size() == 4);

	rig.Frame(0.1f);
	REQUIRE(rig.plan.instances.size() == 1);
	CHECK(rig.plan.instances[0].shapeParams[3] == 0);
	CHECK(rig.plan.prefix.empty());

	for (int frame = 0; frame < 30 && rig.kernel.Find(token); ++frame)
		rig.Frame(0.1f);
	CHECK_FALSE(rig.kernel.Find(token));
	CHECK(rig.plan.instances.empty());
	CHECK(rig.plan.chunks.empty());
}

TEST_CASE("GPU particle frame plan skips a preset index it has no parameters for", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.Spawn("still");
	rig.params.resize(1);
	rig.Frame();
	CHECK(rig.plan.instances.empty());
	CHECK(rig.plan.chunks.empty());
	CHECK(rig.plan.prefix.empty());
}

TEST_CASE("GPU particle effect shorter than a frame still emits for its active part", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.params[0].rate = 1024.0f;
	rig.Spawn("steady", 0.0f, 0.015625f);
	rig.Frame(0.03125f);
	CHECK(rig.plan.totalSpawns == 16);
	rig.Frame(0.03125f);
	CHECK(rig.plan.totalSpawns == 0);
}

TEST_CASE("GPU particle drain counts only the part of a frame after the effect ended", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.kernel.ResetAll(std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{
		{ .name = "blink", .requestedQuota = 64, .lifeMax = 0.0234375f },
	}));
	rig.params = { { .rate = 1024.0f, .maxPerFrame = 1000 } };
	const auto token = rig.Spawn("blink", 0.0f, 0.015625f);
	rig.Frame(0.03125f);
	REQUIRE(rig.kernel.Find(token));
	CHECK(rig.kernel.Find(token)->state == InstanceState::Draining);
	CHECK(rig.plan.totalSpawns == 16);
	rig.Frame(0.03125f);
	CHECK_FALSE(rig.kernel.Find(token));
}
