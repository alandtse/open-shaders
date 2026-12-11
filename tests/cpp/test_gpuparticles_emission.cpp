#include "Features/GPUParticles/EmissionMath.h"
#include "Features/GPUParticles/RuntimeKernel.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <memory>
#include <vector>

using namespace GPUParticlesRuntime;

TEST_CASE("GPU particle spawn rate carries its fraction across frames", "[gpuparticles][emission]")
{
	float carry = 0.0f;
	uint32_t spawned = 0;
	for (int frame = 0; frame < 60; ++frame) {
		const auto step = NextSpawn(10.0f, 1.0f, 1.0f / 60.0f, carry, 100, 0, 256);
		spawned += step.count;
		carry = step.carry;
		CHECK(carry >= 0.0f);
		CHECK(carry < 1.0f);
	}
	CHECK(spawned >= 9);
	CHECK(spawned <= 10);
}

TEST_CASE("GPU particle spawn caps at the frame limit and the quota", "[gpuparticles][emission]")
{
	CHECK(NextSpawn(1000.0f, 1.0f, 1.0f, 0.0f, 32, 0, 256).count == 32);
	CHECK(NextSpawn(1000.0f, 1.0f, 1.0f, 0.0f, 1000, 0, 256).count == 256);
	CHECK(NextSpawn(0.0f, 1.0f, 1.0f, 0.0f, 32, 300, 256).count == 256);
	CHECK(NextSpawn(10.0f, 1.0f, 1.0f, 0.0f, 32, 5, 256).count == 15);
	CHECK(NextSpawn(10.0f, 1.0f, 1.0f, 0.0f, 32, UINT32_MAX, 256).count == 256);
	CHECK(NextSpawn(10.0f, 1.0f, 1.0f, 0.0f, 32, UINT32_MAX, UINT32_MAX).count == UINT32_MAX);
	CHECK(NextSpawn(10.0f, 1.0f, 1.0f, 0.0f, 32, 5, 0).count == 0);
}

TEST_CASE("GPU particle spawn survives hostile rates", "[gpuparticles][emission]")
{
	const float inf = std::numeric_limits<float>::infinity();
	const float nan = std::numeric_limits<float>::quiet_NaN();
	for (const float rate : { -5.0f, nan, inf, -inf, 3.0e38f }) {
		for (const float scale : { 1.0f, inf, nan, 1000.0f }) {
			const auto step = NextSpawn(rate, scale, 0.016f, 0.5f, 64, 0, 4096);
			CHECK(step.count <= 64);
			CHECK(std::isfinite(step.carry));
			CHECK(step.carry >= 0.0f);
			CHECK(step.carry < 1.0f);
		}
	}
	CHECK(NextSpawn(5.0f, 1.0f, 1.0f, nan, 64, 0, 4096).count == 5);
	CHECK(NextSpawn(5.0f, 1.0f, -1.0f, 0.0f, 64, 0, 4096).count == 0);
}

TEST_CASE("GPU particle position override pins an attached instance", "[gpuparticles][emission]")
{
	RuntimeKernel kernel{ 4 };
	kernel.ConfigurePool(0, 2, 0, {});
	kernel.ResetAll(std::make_shared<const ArchetypeRegistry>(std::vector<ArchetypeSummary>{ { .name = "Glow", .requestedQuota = 64 } }));
	std::vector<PendingSlabClear> clears;
	kernel.ConsumeAndAdvance(0.0f, false, clears);

	const auto token = kernel.Spawn({ .presetName = "Glow", .hostKind = HostKind::ObjectRefNode, .targetHandle = 5, .nodeName = "NPC Head" });
	kernel.ConsumeAndAdvance(0.016f, false, clears);
	const auto* record = kernel.Find(token);
	REQUIRE(record);
	CHECK_FALSE(record->UsesOwnPosition());
	CHECK(record->nodeNameHash == HashTag("NPC Head"));

	REQUIRE(kernel.SetOverrides(token, { .fields = DynamicOverrides::kTint }));
	kernel.ConsumeAndAdvance(0.016f, false, clears);
	CHECK_FALSE(record->UsesOwnPosition());

	REQUIRE(kernel.SetOverrides(token, { .fields = DynamicOverrides::kPosition, .worldPos = { 1.0f, 2.0f, 3.0f } }));
	kernel.ConsumeAndAdvance(0.016f, false, clears);
	CHECK(record->UsesOwnPosition());
	CHECK(record->worldPos[2] == 3.0f);

	REQUIRE(kernel.SetOverrides(token, { .fields = DynamicOverrides::kTint | DynamicOverrides::kPosition, .worldPos = { NAN, 0.0f, 0.0f } }));
	kernel.ConsumeAndAdvance(0.016f, false, clears);
	CHECK(record->worldPos[0] == 1.0f);
}
