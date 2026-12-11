#include "Features/GPUParticles/SlabAllocator.h"

#include <catch2/catch_test_macros.hpp>

#include <vector>

using GPUParticlesRuntime::SlabAllocation;
using GPUParticlesRuntime::SlabAllocator;

namespace
{
	bool Overlaps(const SlabAllocation& a, const SlabAllocation& b)
	{
		return a.slotBase < b.slotBase + b.quota && b.slotBase < a.slotBase + a.quota;
	}
}

TEST_CASE("GPU particle slab quotas round up to their size class", "[gpuparticles][slab]")
{
	CHECK(SlabAllocator::QuantizeQuota(0) == 0);
	CHECK(SlabAllocator::QuantizeQuota(1) == 64);
	CHECK(SlabAllocator::QuantizeQuota(65) == 256);
	CHECK(SlabAllocator::QuantizeQuota(1025) == 4096);
	CHECK(SlabAllocator::QuantizeQuota(5000) == 4096);
	CHECK(SlabAllocator::QuantizeQuota(5000, true) == 8192);
	CHECK(SlabAllocator::QuantizeQuota(UINT32_MAX, true) == 0);
}

TEST_CASE("GPU particle slabs never overlap and stay inside the pool", "[gpuparticles][slab]")
{
	SlabAllocator allocator;
	allocator.Configure(128, 6);
	std::vector<SlabAllocation> taken;
	for (const uint32_t request : { 10u, 300u, 64u, 2000u, 5000u, 64u, 200u }) {
		SlabAllocation allocation;
		REQUIRE(allocator.Allocate(request, allocation, true));
		CHECK(allocation.quota >= request);
		CHECK(allocation.slotBase >= 128);
		CHECK(allocation.slotBase + allocation.quota <= 128 + 6 * SlabAllocator::kSuperblockSlots);
		for (const auto& other : taken)
			CHECK_FALSE(Overlaps(allocation, other));
		taken.push_back(allocation);
	}
	SlabAllocation tooBig;
	CHECK_FALSE(allocator.Allocate(4096, tooBig));
	CHECK_FALSE(tooBig.valid);
}

TEST_CASE("GPU particle slabs survive long allocate and free cycles", "[gpuparticles][slab]")
{
	SlabAllocator allocator;
	allocator.Configure(0, 8);
	for (uint32_t cycle = 0; cycle < 20000; ++cycle) {
		SlabAllocation run, small;
		REQUIRE(allocator.Allocate(3 * SlabAllocator::kSuperblockSlots, run, true));
		REQUIRE(allocator.Allocate(1 + cycle % 4096, small));
		CHECK_FALSE(Overlaps(run, small));
		allocator.Free(small);
		allocator.Free(run);
	}
	CHECK(allocator.FreeSuperblockCount() == 8);
	SlabAllocation everything;
	CHECK(allocator.Allocate(8 * SlabAllocator::kSuperblockSlots, everything, true));
}

TEST_CASE("GPU particle slab frees are idempotent and refuse stale handles", "[gpuparticles][slab]")
{
	SlabAllocator allocator;
	allocator.Configure(0, 2);

	SlabAllocation first, copy;
	REQUIRE(allocator.Allocate(64, first));
	copy = first;
	allocator.Free(first);
	CHECK_FALSE(first.valid);
	allocator.Free(copy);
	CHECK(allocator.FreeSuperblockCount() == 2);

	SlabAllocation single;
	REQUIRE(allocator.Allocate(4096, single));
	const SlabAllocation staleSingle = single;
	allocator.Free(single);
	SlabAllocation run;
	REQUIRE(allocator.Allocate(8192, run, true));
	SlabAllocation stale = staleSingle;
	allocator.Free(stale);
	CHECK(allocator.FreeSuperblockCount() == 0);
	allocator.Free(run);
	CHECK(allocator.FreeSuperblockCount() == 2);
}

TEST_CASE("GPU particle slabs reuse a full superblock once one range is freed", "[gpuparticles][slab]")
{
	SlabAllocator allocator;
	allocator.Configure(0, 1);
	std::vector<SlabAllocation> ranges(SlabAllocator::kSuperblockSlots / 1024);
	for (auto& range : ranges)
		REQUIRE(allocator.Allocate(1024, range));
	SlabAllocation none;
	CHECK_FALSE(allocator.Allocate(1024, none));

	const uint32_t freedBase = ranges[1].slotBase;
	allocator.Free(ranges[1]);
	SlabAllocation again;
	REQUIRE(allocator.Allocate(1000, again));
	CHECK(again.slotBase == freedBase);

	SlabAllocation otherClass;
	CHECK_FALSE(allocator.Allocate(64, otherClass));
	for (auto& range : ranges)
		allocator.Free(range);
	allocator.Free(again);
	CHECK(allocator.FreeSuperblockCount() == 1);
	CHECK(allocator.Allocate(64, otherClass));
}
