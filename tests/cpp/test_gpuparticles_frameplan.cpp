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
			kernel.ConfigurePool(0, 4, kDeadCountBase, {});
			kernel.ResetAll(std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{
				{ .name = "steady", .requestedQuota = 200, .lifeMax = 2.0f },
				{ .name = "burst", .requestedQuota = 64, .lifeMax = 1.0f },
			}));
			params = {
				{ .rate = 120.0f, .maxPerFrame = 1000, .spread = 0.25f, .speedMin = 1.0f, .speedMax = 2.0f, .gravity = { 0.0f, 0.0f, -9.0f }, .lifeMin = 1.0f, .lifeMax = 2.0f, .shapeType = 2, .shapeMode = 3, .radius = 5.0f, .height = 8.0f, .surfaceBias = 0.5f },
				{ .rate = 0.0f, .maxPerFrame = 1000 },
			};
		}

		InstanceToken Spawn(const char* a_preset, HostKind a_host = HostKind::WorldPosition, float a_x = 0.0f)
		{
			return kernel.Spawn({ .presetName = a_preset, .hostKind = a_host, .targetHandle = 99, .worldPos = { a_x, 2.0f, 3.0f } });
		}

		template <class Host>
		void Frame(float a_dt, bool a_paused, uint32_t a_budget, Host&& a_host)
		{
			kernel.ConsumeAndAdvance(a_dt, a_paused, clears);
			BuildFramePlan(kernel, params, kDeadCountBase, a_dt, a_paused, a_budget, a_host, clears, plan);
		}

		void Frame(float a_dt = 0.1f, bool a_paused = false, uint32_t a_budget = 100000)
		{
			Frame(a_dt, a_paused, a_budget, [](const InstanceRecord&, float*) { return true; });
		}
	};
}

TEST_CASE("GPU particle frame plan mirrors the shader structs' rows", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("steady", HostKind::WorldPosition, 10.0f);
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
	const auto first = rig.Spawn("steady");
	const auto second = rig.Spawn("burst");
	const auto third = rig.Spawn("steady");
	rig.Frame(0.0f);
	REQUIRE(rig.kernel.Burst(second, 5));
	rig.Frame();

	REQUIRE(rig.plan.instances.size() == 3);
	REQUIRE(rig.plan.prefix.size() == 3);
	uint32_t lane = 0;
	for (const auto& entry : rig.plan.prefix) {
		CHECK(entry.prefixStart == lane);
		CHECK(entry.prefixEnd == lane + entry.spawnCount);
		CHECK(entry.instanceRow < rig.plan.instances.size());
		lane = entry.prefixEnd;
	}
	CHECK(lane == rig.plan.totalSpawns);
	CHECK(rig.plan.totalSpawns == 12 + 5 + 12);
	CHECK(rig.kernel.Find(first)->pendingBurstCount == 0);
	CHECK(rig.kernel.Find(second)->pendingBurstCount == 0);
	CHECK(rig.kernel.Find(third)->hasLastWorldPos);
}

TEST_CASE("GPU particle frame plan keeps a burst the frame budget cut", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("burst");
	rig.Frame(0.0f);
	REQUIRE(rig.kernel.Burst(token, 40));
	rig.Frame(0.1f, false, 25);
	CHECK(rig.plan.totalSpawns == 25);
	CHECK(rig.kernel.Find(token)->pendingBurstCount == 15);
	rig.Frame(0.1f, false, 25);
	CHECK(rig.plan.totalSpawns == 15);
	CHECK(rig.kernel.Find(token)->pendingBurstCount == 0);
	rig.Frame(0.1f, false, 0);
	CHECK(rig.plan.prefix.empty());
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

TEST_CASE("GPU particle frame plan streaks between the last and the new host position", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.Spawn("steady", HostKind::ObjectRefHandle);
	float hostX = 100.0f;
	const auto host = [&](const InstanceRecord& a_record, float* a_position) {
		CHECK(a_record.targetHandle == 99);
		a_position[0] = hostX;
		return true;
	};
	rig.Frame(0.1f, false, 100000, host);
	REQUIRE(rig.plan.instances.size() == 1);
	CHECK(rig.plan.instances[0].positionAndRadius[0] == 100.0f);
	CHECK(rig.plan.instances[0].prevPositionAndSpread[0] == 100.0f);
	hostX = 140.0f;
	rig.Frame(0.1f, false, 100000, host);
	CHECK(rig.plan.instances[0].positionAndRadius[0] == 140.0f);
	CHECK(rig.plan.instances[0].prevPositionAndSpread[0] == 100.0f);
}

TEST_CASE("GPU particle frame plan drains an instance whose host is gone", "[gpuparticles][frameplan]")
{
	Rig rig;
	const auto token = rig.Spawn("steady", HostKind::ObjectRefHandle);
	rig.Frame(0.1f, false, 100000, [](const InstanceRecord&, float*) { return false; });
	REQUIRE(rig.kernel.Find(token));
	CHECK(rig.kernel.Find(token)->state == InstanceState::Draining);
	REQUIRE(rig.plan.instances.size() == 1);
	CHECK(rig.plan.instances[0].shapeParams[3] == 0);
	CHECK(rig.plan.prefix.empty());
	CHECK(rig.plan.chunks.size() == 4);

	for (int frame = 0; frame < 30 && rig.kernel.Find(token); ++frame)
		rig.Frame(0.1f, false, 100000, [](const InstanceRecord&, float*) { return false; });
	CHECK_FALSE(rig.kernel.Find(token));
	CHECK(rig.plan.instances.empty());
	CHECK(rig.plan.chunks.empty());
}

TEST_CASE("GPU particle frame plan skips a preset index it has no parameters for", "[gpuparticles][frameplan]")
{
	Rig rig;
	rig.Spawn("burst");
	rig.params.resize(1);
	rig.Frame();
	CHECK(rig.plan.instances.empty());
	CHECK(rig.plan.chunks.empty());
	CHECK(rig.plan.prefix.empty());
}
