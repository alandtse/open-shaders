#include "../../package/Shaders/Common/NativeSurfaceVisibility.hlsli"
#include "Features/DX12/DX12FenceRetirementPolicy.h"
#include "Features/DX12/NativeLightPublication.h"
#include "Features/NativeLLF/NativeLightDeliveryPolicy.h"
#include "Features/DX12/NativeWorldClusterPolicy.h"
#include "Features/DX12/SpatialGrid.h"
#include "Features/DX12/TilePreparationPolicy.h"
#include "Features/DX12/DX12TaskScheduler.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <memory>
#include <thread>
#include <vector>

TEST_CASE("Native worker capacity rounds thirty percent upward", "[dx12][runtime-task]")
{
	using DX12::TaskWorkerCount;
	CHECK(TaskWorkerCount(0) == 1);
	CHECK(TaskWorkerCount(1) == 1);
	CHECK(TaskWorkerCount(4) == 2);
	CHECK(TaskWorkerCount(6) == 2);
	CHECK(TaskWorkerCount(8) == 3);
	CHECK(TaskWorkerCount(12) == 4);
	CHECK(TaskWorkerCount(16) == 5);
	CHECK(TaskWorkerCount(24) == 8);
	CHECK(TaskWorkerCount(32) == 10);
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 0));
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 4));
	CHECK_FALSE(DX12::PreparationWorkerAcceptsRequest(5, 5));
}

TEST_CASE("Independent native producers execute concurrently", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2);
	std::mutex mutex;
	std::condition_variable cv;
	unsigned entered = 0;
	bool release = false;
	const auto task = [&] {
		std::unique_lock lock(mutex);
		++entered;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	};
	const bool first = scheduler.TrySubmit(TaskLane::Acceleration, task);
	const bool second = scheduler.TrySubmit(TaskLane::Grouping, task);
	bool concurrent = false;
	{
		std::unique_lock lock(mutex);
		concurrent = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered == 2; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(concurrent);
	CHECK(scheduler.Snapshot().peakActive == 2);
	CHECK_FALSE(scheduler.TrySubmit(TaskLane::Acceleration, [] {}));
}

TEST_CASE("Serial model acquisition cannot occupy other native slots", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2);
	std::mutex mutex;
	std::condition_variable cv;
	bool entered = false, release = false, independent = false;
	std::atomic<unsigned> modelActive{ 0 }, overlap{ 0 }, completed{ 0 };
	const bool first = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		modelActive.fetch_add(1);
		{
			std::unique_lock lock(mutex);
			entered = true;
			cv.notify_all();
			cv.wait(lock, [&] { return release; });
		}
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool second = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		if (modelActive.fetch_add(1) != 0)
			overlap.fetch_add(1);
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool third = scheduler.TrySubmit(TaskLane::Clusters, [&] {
		std::scoped_lock lock(mutex);
		independent = true;
		cv.notify_all();
	});
	bool progressed = false;
	{
		std::unique_lock lock(mutex);
		progressed = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered && independent; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(third);
	CHECK(progressed);
	CHECK(overlap.load() == 0);
	CHECK(completed.load() == 2);
}

TEST_CASE("Native scheduler bounds admission and drains accepted tasks", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1);
	std::mutex mutex;
	std::condition_variable cv;
	bool release = false, entered = false;
	std::atomic<size_t> completed{ 0 };
	const bool first = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] {
		std::unique_lock lock(mutex);
		entered = true;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	});
	bool started = false;
	{
		std::unique_lock lock(mutex);
		started = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered; });
	}
	const auto limit = TaskLaneQueueLimit(TaskLane::Grouping);
	size_t admitted = 0;
	for (size_t i = 0; i < limit; ++i)
		admitted += scheduler.TrySubmit(TaskLane::Grouping, [&] { ++completed; });
	const bool overflow = scheduler.TrySubmit(TaskLane::Grouping, [] {});
	{
		std::scoped_lock lock(mutex);
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(started);
	CHECK(admitted == limit);
	CHECK_FALSE(overflow);
	CHECK(completed.load() == limit);
	CHECK(scheduler.Snapshot().lanes[static_cast<size_t>(TaskLane::Grouping)].rejected == 1);
}

TEST_CASE("A native continuation does not require an additional waiting worker", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1);
	std::mutex mutex;
	std::condition_variable cv;
	bool submitted = false, finished = false;
	const bool first = scheduler.TrySubmit(TaskLane::SceneDecode, [&] {
		const bool accepted = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] {
			std::scoped_lock lock(mutex);
			finished = true;
			cv.notify_all();
		});
		std::scoped_lock lock(mutex);
		submitted = accepted;
	});
	bool progressed = false;
	{
		std::unique_lock lock(mutex);
		progressed = cv.wait_for(lock, std::chrono::seconds(2), [&] { return finished; });
	}
	scheduler.Close();
	CHECK(first);
	CHECK(submitted);
	CHECK(progressed);
}

TEST_CASE("Native task exceptions do not lose worker capacity", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(1);
	std::atomic<bool> completed{ false };
	const bool failedTask = scheduler.TrySubmit(TaskLane::Grouping, [] { throw std::runtime_error("test failure"); });
	const bool nextTask = scheduler.TrySubmit(TaskLane::ScenePrepare, [&] { completed = true; });
	scheduler.Close();
	CHECK(failedTask);
	CHECK(nextTask);
	CHECK(completed.load());
	CHECK(scheduler.Snapshot().lanes[static_cast<size_t>(TaskLane::Grouping)].failed == 1);
}

TEST_CASE("GPU retirement requires a real completion or device removal", "[dx12][fence]")
{
	using DX12Native::FenceValueRetired;
	using DX12Native::kUntrackedFenceValue;

	CHECK(FenceValueRetired(false, 0, 0));
	CHECK_FALSE(FenceValueRetired(false, kUntrackedFenceValue, 1));
	CHECK_FALSE(FenceValueRetired(true, 4, 5));
	CHECK(FenceValueRetired(true, 5, 5));
	CHECK(FenceValueRetired(true, 6, 5));
	CHECK_FALSE(FenceValueRetired(true, kUntrackedFenceValue - 1, kUntrackedFenceValue));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, 5));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, kUntrackedFenceValue));
}

TEST_CASE("DX12 grid sizes and predictive ordering retain their existing contract", "[dx12][grid]")
{
	constexpr std::array<uint32_t, 7> expected{ 4096, 6144, 8192, 10240, 12288, 14336, 16384 };
	CHECK(DX12::kSubcellSizes == expected);
	CHECK(DX12::kGridCapacity == 9);
	CHECK(DX12::kPredictiveCapacity == 16);
	CHECK(DX12::kPredictiveSideCount == 12);

	const auto active = DX12::Neighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	const auto predictive = DX12::PredictiveNeighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	REQUIRE(active);
	REQUIRE(predictive);
	const auto center = active->front();
	CHECK(center.x == -1);
	CHECK(center.y == 0);
	for (size_t i = 0; i < predictive->size(); ++i) {
		const auto& tile = (*predictive)[i];
		const auto dx = std::abs(tile.x - center.x);
		const auto dy = std::abs(tile.y - center.y);
		CHECK(std::max(dx, dy) == 2);
		CHECK((dx == 2 && dy == 2) == (i >= DX12::kPredictiveSideCount));
		CHECK_FALSE(std::ranges::contains(*active, tile));
		CHECK(std::ranges::count(*predictive, tile) == 1);
	}
}

TEST_CASE("DX12 empty tile classification distinguishes failure from completed enumeration", "[dx12][resources]")
{
	using DX12::ClassifyTilePreparation;
	using DX12::TilePreparationOutcome;
	CHECK(ClassifyTilePreparation(true, true, true, false) == TilePreparationOutcome::Empty);
	CHECK(ClassifyTilePreparation(true, true, false, false) == TilePreparationOutcome::EmptyPartial);
	CHECK(ClassifyTilePreparation(true, false, false, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(false, true, true, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(true, true, false, true) == TilePreparationOutcome::Partial);
	CHECK(ClassifyTilePreparation(true, true, true, true) == TilePreparationOutcome::Ready);
}

TEST_CASE("DX12 offloading has one quarter-resolution layout", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(NativeShadowOffloadExtent(1920) == 960);
	CHECK(NativeShadowOffloadExtent(1080) == 540);
	CHECK(NativeShadowOffloadExtent(1921) == 961);
	CHECK(NativeShadowOffloadExtent(1081) == 541);
	CHECK(NativeShadowOffloadExtent(1) == 1);
	CHECK(NativeShadowOffloadRenderCoordinate(0, 1920) == 1);
	CHECK(NativeShadowOffloadRenderCoordinate(959, 1920) == 1919);
	CHECK(NativeShadowOffloadRenderCoordinate(960, 1921) == 1920);
	CHECK(NativeShadowOffloadRenderCoordinate(0, 1) == 0);
	CHECK(kOffloadingBlend == 0.40f);
	CHECK(kOffloadingEmitterMultiplier == 0.30f);
	CHECK(kOffloadingFadeRange == 0.66f);
	CHECK(kOffloadingNearRadius == 16.0f);
}

TEST_CASE("DX12 Shadows uses only full-grid Raw", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(SanitizeRTQuality(0) == kShadowQualityRaw);
	CHECK(SanitizeRTQuality(1) == kShadowQualityRaw);
	CHECK(SanitizeRTQuality(3) == kShadowQualityRaw);
	CHECK(SanitizeRTQuality(4) == kShadowQualityRaw);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1920, kShadowQualityRaw), kShadowQualityRaw) == 1920);
	CHECK(ShadowLogicalExtent(1080, kShadowQualityRaw) == 1080);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1921, kShadowQualityRaw), kShadowQualityRaw) == 1921);
	CHECK(ShadowLogicalExtent(1081, kShadowQualityRaw) == 1081);
	CHECK(ShadowRenderCoordinate(960, 961, kShadowQualityRaw) == 960);
	CHECK(ShadowVariant(kShadowQualityOffloading) == 0);
	CHECK(ShadowVariant(kShadowQualityRaw) == 1);
	CHECK(ShadowTemporalFrames(kShadowQualityRaw) == 1);
}

TEST_CASE("Per-light visibility preserves ordinary trace variants and bounds array capacity", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowTraceVariant(kShadowQualityOffloading, true) == 0u);
	CHECK(ShadowTraceVariant(kShadowQualityRaw, false) == 1u);
	CHECK(ShadowTraceVariant(kShadowQualityRaw, true) == 2u);
	CHECK(ShadowTraceVariant(kShadowQualityRaw, true) < kShadowTracePipelineCount);
	CHECK(ShadowVisibilityCount(4096u, false) == 0u);
	CHECK(ShadowVisibilityCount(0u, true) == 0u);
	CHECK(ShadowVisibilityCount(1u, true) == 1u);
	CHECK(ShadowVisibilityCount(4096u, true) == kMaxLightVisibilitySlots);
	CHECK(kRayTracedFade == 0.5f);
	CHECK(kNativeSurfaceShadowFalloffCurve == 1.0f);
	CHECK(ShadowVisibilityCapacity(0u) == 0u);
	CHECK(ShadowVisibilityCapacity(1u) == 2u);
	CHECK(ShadowVisibilityCapacity(kMaxLightVisibilitySlots) == kMaxLightVisibilitySlots / 32u);
}

namespace
{
	struct ConsolidationLight
	{
		struct Vector
		{
			float x, y, z;
		};
		uint32_t referenceID = 0, flags = 0;
		Vector position{}, color{ 1, 1, 1 };
		float radius = 100, fade = 1, emitterRadius = 0, falloffExponent = 1;
		uint64_t runtimeIdentity = 0;
		uint32_t unifiedCount = 1;
	};
}

TEST_CASE("Full-shadow consolidation preserves prepared authority", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> prepared{ { .referenceID = 10, .position = { 0, 0, 0 }, .fade = 2 } };
	const std::vector<Light> runtime{
		{ .referenceID = 20, .position = { 128, 0, 0 }, .runtimeIdentity = 1 },
		{ .referenceID = 20, .position = { 132, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 20, .position = { 136, 0, 0 }, .runtimeIdentity = 3 }
	};
	auto result = ConsolidateFullShadowLights<Light>(prepared, runtime, 64, 128);
	REQUIRE(result.size() == 2);
	CHECK(SamePreparedShadowLight(result[0], prepared[0]));
	CHECK(result[1].unifiedCount == 2);
	CHECK(result[1].color.x * result[1].fade == 1);
	CHECK(result[1].position.x == 134);
	result = ConsolidateFullShadowLights<Light>(prepared, runtime, 0, 0);
	CHECK(result.size() == 4);
	CHECK(SanitizeFullShadowRadius(63) == 64);
	CHECK(SanitizeFullShadowRadius(513) == 512);
}

TEST_CASE("Full-shadow runtime grouping is owner-aware and deterministic", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	std::vector<Light> runtime{
		{ .referenceID = 7, .position = { -2, 0, 0 }, .color = { 1, 0, 0 }, .radius = 100, .fade = 2, .runtimeIdentity = 1 },
		{ .referenceID = 7, .position = { 2, 0, 0 }, .color = { 0, 1, 0 }, .radius = 200, .fade = 3, .runtimeIdentity = 2 },
		{ .referenceID = 7, .position = { 100, 0, 0 }, .runtimeIdentity = 3 },
		{ .referenceID = 8, .position = { 0, 0, 0 }, .runtimeIdentity = 4 },
		{ .referenceID = 0, .position = { 0, 0, 0 }, .runtimeIdentity = 5 },
		{ .referenceID = 0, .position = { 0, 0, 0 }, .runtimeIdentity = 6 }
	};
	const auto result = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(result.size() == 5);
	CHECK(result[0].unifiedCount == 2);
	CHECK(result[0].color.x == 0);
	CHECK(result[0].color.y == 3);
	CHECK(result[0].color.z == 0);
	CHECK(result[0].fade == 1);
	CHECK(result[0].radius == 200);
	CHECK(result[0].position.x > 0);
	CHECK(result[0].position.x < 2);
	std::ranges::reverse(runtime);
	const auto reordered = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(reordered.size() == result.size());
	for (size_t i = 0; i < result.size(); ++i) {
		CHECK(SamePreparedShadowLight(result[i], reordered[i]));
		CHECK(result[i].runtimeIdentity == reordered[i].runtimeIdentity);
	}
}

TEST_CASE("Four equal brazier emitters preserve single-emitter intensity", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> runtime{
		{ .referenceID = 7, .position = { -12, 0, 0 }, .runtimeIdentity = 1 },
		{ .referenceID = 7, .position = { 12, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 7, .position = { 0, -12, 0 }, .runtimeIdentity = 3 },
		{ .referenceID = 7, .position = { 0, 12, 0 }, .runtimeIdentity = 4 }
	};
	const auto result = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(result.size() == 1);
	CHECK(result.front().unifiedCount == 4);
	CHECK(result.front().color.x * result.front().fade == 1);
	CHECK(result.front().position.x == 0);
	CHECK(result.front().position.y == 0);
	const std::vector<Light> prepared{ { .referenceID = 9, .position = { 0, 0, 0 } } };
	const auto excluded = ConsolidateFullShadowLights<Light>(prepared, runtime, 64, 128);
	REQUIRE(excluded.size() == 1);
	CHECK(SamePreparedShadowLight(excluded.front(), prepared.front()));
	CHECK(excluded.front().unifiedCount == 1);
}

TEST_CASE("Prepared peak emission preserves the strongest constituent and anchor", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> prepared{
		{ .referenceID = 1, .position = { 0, 0, 0 }, .color = { 1, 2, 3 }, .radius = 300, .fade = 2 },
		{ .referenceID = 2, .position = { 100, 0, 0 }, .fade = 3 }
	};
	const std::vector<Light> runtime{
		{ .referenceID = 7, .position = { 10, 0, 0 }, .color = { 10, 1, 0 }, .fade = 2, .runtimeIdentity = 1 },
		{ .referenceID = 8, .position = { 50, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 9, .position = { 99, 0, 0 }, .runtimeIdentity = 3 }
	};
	const auto disabled = ConsolidateFullShadowLights<Light>(prepared, runtime, 128, 256, false);
	REQUIRE(disabled.size() == 2);
	CHECK(SamePreparedShadowLight(disabled[0], prepared[0]));
	CHECK(SamePreparedShadowLight(disabled[1], prepared[1]));
	const auto enabled = ConsolidateFullShadowLights<Light>(prepared, runtime, 128, 256, true);
	REQUIRE(enabled.size() == 2);
	CHECK(enabled[0].color.x * enabled[0].fade == 20);
	CHECK(enabled[0].color.y * enabled[0].fade == 2);
	CHECK(enabled[0].color.z * enabled[0].fade == 0);
	CHECK(enabled[1].color.x * enabled[1].fade == 3);
	CHECK(enabled[0].position.x == prepared[0].position.x);
	CHECK(enabled[0].radius == prepared[0].radius);
	CHECK(enabled[0].referenceID == prepared[0].referenceID);
	CHECK(ConsolidateFullShadowLights<Light>(prepared, runtime, 0, 0, true).size() == 5);
}

TEST_CASE("Full RT restores the established game-unit defaults", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultRuntimeUnificationRadius == 128);
	CHECK(kDefaultPreparedExclusionRadius == 256);
	CHECK(kFullShadowRadiusMax == 512);
	CHECK(kFullShadowRadiusStep == 4);
}

TEST_CASE("Native light observation interval handles frame wrap", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultLightObservationFrames == 30);
	CHECK_FALSE(NativeLightObservationDue(129, 100, kDefaultLightObservationFrames));
	CHECK(NativeLightObservationDue(130, 100, kDefaultLightObservationFrames));
	CHECK_FALSE(NativeLightObservationDue(107, 100, 8));
	CHECK(NativeLightObservationDue(108, 100, 8));
	CHECK(NativeLightObservationDue(3, UINT32_MAX - 4, 8));
	CHECK_FALSE(NativeLightObservationDue(100, 100, 0));
	CHECK(NativeLightObservationDue(220, 100, UINT32_MAX));
}

TEST_CASE("Native light revision equality includes emission and identity", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> original{ { .referenceID = 1, .runtimeIdentity = 7 } };
	auto changed = original;
	CHECK(SameNativeLightInventory<Light>(original, changed));
	changed[0].color.x += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	changed = original;
	changed[0].runtimeIdentity += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	changed = original;
	changed[0].unifiedCount += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	CHECK_FALSE(SameNativeLightInventory<Light>(original, {}));
}

TEST_CASE("Native packed records preserve the consolidated shadow ABI", "[dx12][shadow]")
{
	using namespace DX12Native;
	const ConsolidationLight light{ .referenceID = 0x12345678u, .position = { 1, 2, 3 }, .color = { 4, 4, 4 }, .radius = 200, .fade = 2, .emitterRadius = 5 };
	const auto packed = PackNativeLight(light);
	static_assert(sizeof(PackedNativeLight) == 64);
	CHECK(packed[0][0] == 1);
	CHECK(packed[0][3] == 200);
	CHECK(packed[1][0] == 8);
	CHECK(packed[1][1] == 25);
	CHECK(packed[1][2] == 5);
	CHECK(std::bit_cast<uint32_t>(packed[1][3]) == light.referenceID);
	CHECK(packed[3][0] == 1.0f);
	auto cluster = light;
	cluster.unifiedCount = 10;
	CHECK(PackNativeLight(cluster)[3][0] == 10.0f);
}

TEST_CASE("Loading destination uses the established spatial priority groups", "[dx12][runtime-task]")
{
	using namespace DX12;
	const auto order = LoadingPreparationOrder(42, 4096, -1, 8192);
	REQUIRE(order);
	CHECK(order->size() == 25);
	CHECK((order->front().key == SubcellKey{ 42, -1, 2 }));
	for (size_t i = 0; i < order->size(); ++i) {
		const auto& item = (*order)[i];
		CHECK(item.key.scope == 42);
		CHECK(item.predictive == (i >= kGridCapacity));
		CHECK(item.corner == (i >= kGridCapacity + kPredictiveSideCount));
		for (size_t j = 0; j < i; ++j)
			CHECK(item.key != (*order)[j].key);
	}
	CHECK_FALSE(LoadingPreparationOrder(0, 4096, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 1024, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 4096, std::numeric_limits<double>::infinity(), 0));
}

TEST_CASE("World clusters cover absolute light envelopes and remain camera independent", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const std::array spheres{
		Envelope(Sphere{ { -4097, -1, 128 }, 300 }),
		Envelope(Sphere{ { 8193, 4096, -512 }, 1200 })
	};
	const auto grid = MakeGrid(spheres);
	REQUIRE(grid);
	CHECK(grid->Count() <= kMaxAxisCells * kMaxAxisCells * kMaxAxisCells);
	for (const auto& sphere : spheres)
		for (uint32_t axis = 0; axis < 3; ++axis) {
			CHECK(grid->origin[axis] <= sphere.center[axis] - sphere.radius);
			CHECK(grid->origin[axis] + grid->extent[axis] * grid->size[axis] > sphere.center[axis] + sphere.radius);
			CHECK(std::fmod(grid->origin[axis], grid->extent[axis]) == 0.0f);
		}
	CHECK_FALSE(MakeGrid({}));
}

TEST_CASE("World cluster reuse is conservative for every indexed emitter", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const Sphere observed{ { -1024, 512, 64 }, 256 };
	const auto envelope = Envelope(observed);
	auto moved = observed;
	moved.center[0] += 32;
	CHECK(Contains(envelope, moved));
	moved.radius += 32;
	CHECK(Contains(envelope, moved));
	moved.center[0] += 1;
	CHECK_FALSE(Contains(envelope, moved));
	moved = observed;
	moved.radius = envelope.radius + 1;
	CHECK_FALSE(Contains(envelope, moved));
}

TEST_CASE("World cluster dispatch batches adapt to inventory throughput", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	CHECK(StepSize(32768, 1024) == 8192);
	CHECK(StepSize(32768, 16) == kMaxClustersPerStep);
	CHECK(StepSize(17, 1024) == 17);
	CHECK(StepSize(0, 1024) == 0);
}

TEST_CASE("Native workload control adapts capture admission without reducing worker capacity", "[dx12][runtime-task]")
{
	DX12::TaskScheduler scheduler(5);
	scheduler.RecordEngineCapture(1000);
	CHECK(scheduler.CaptureAllowance(true, 4000) == 4);
	scheduler.SetPressure(0.95, false);
	CHECK(scheduler.CaptureAllowance(true, 4000) == 2);
	CHECK(scheduler.CaptureAllowance(false, 4000) == 1);
	CHECK(scheduler.Capacity() == 5);
}

TEST_CASE("Native light delivery uploads only changed live records against the exact predecessor", "[dx12][native-llf]")
{
	using namespace NativeLLF::DeliveryPolicy;
	const auto equal = [](int a, int b) { return a == b; };
	const std::array old{ 1, 2, 3, 4 };
	const std::array edited{ 1, 8, 3, 4 };
	const std::array grown{ 1, 2, 3, 4, 5 };
	const std::array shrunk{ 1, 2 };
	const auto same = Compare<int>(old, old, equal);
	CHECK(same.identical);
	CHECK(same.first == 4);
	CHECK(same.last == 4);
	const auto delta = Compare<int>(old, edited, equal);
	CHECK_FALSE(delta.identical);
	CHECK(delta.first == 1);
	CHECK(delta.last == 2);
	const auto append = Compare<int>(old, grown, equal);
	CHECK(append.first == 4);
	CHECK(append.last == 5);
	const auto shrink = Compare<int>(old, shrunk, equal);
	CHECK_FALSE(shrink.identical);
	CHECK(shrink.first == 2);
	CHECK(shrink.last == 2);
	const auto exact = UploadRange(12, 12, 4, delta);
	CHECK(exact.first == 1);
	CHECK(exact.last == 2);
	const auto skipped = UploadRange(11, 12, 4, delta);
	CHECK(skipped.first == 0);
	CHECK(skipped.last == 4);
	const auto cold = UploadRange(0, 0, 4, delta);
	CHECK(cold.first == 0);
	CHECK(cold.last == 4);
}

TEST_CASE("Native publication compatibility is independent of render frame number", "[dx12][native-llf]")
{
	using NativeLLF::DeliveryPolicy::Compatible;
	CHECK(Compatible(7, 7, 4, 4));
	CHECK_FALSE(Compatible(7, 8, 4, 4));
	CHECK_FALSE(Compatible(7, 7, 3, 4));
	// Returning to the same cell advances the context epoch, so an old
	// observation cannot become compatible through an ABA cell transition.
	CHECK_FALSE(Compatible(7, 9, 4, 4));
}


TEST_CASE("Scene cluster envelopes preserve unchanged indexed membership", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const std::array observed{ Sphere{ { 0, 0, 0 }, 100 }, Sphere{ { 500, 0, 0 }, 100 } };
	std::vector<Sphere> first, updated;
	REQUIRE(UpdateEnvelopes(observed, {}, first));
	CHECK(EnvelopesCover(first, observed));
	auto moved = observed;
	moved[1].center[0] += 32;
	CHECK(EnvelopesCover(first, moved));
	moved[1].center[0] += 100;
	CHECK_FALSE(EnvelopesCover(first, moved));
	REQUIRE(UpdateEnvelopes(moved, first, updated));
	CHECK(updated[0].center == first[0].center);
	CHECK(updated[0].radius == first[0].radius);
	CHECK(updated[1].center == moved[1].center);
	CHECK(EnvelopesCover(updated, moved));
	CHECK_FALSE(EnvelopesCover(updated, std::span<const Sphere>(moved).first(1)));
	moved[0].radius = 0;
	CHECK_FALSE(UpdateEnvelopes(moved, updated, first));
	CHECK(first.empty());
}


TEST_CASE("Resident clusters localize dynamic membership changes and preserve static masks", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const Grid grid{ { -1024, -1024, -1024 }, { 256, 256, 256 }, { 8, 8, 8 } };
	const std::array old{ Sphere{ { -500, 0, 0 }, 100 }, Sphere{ { 100, 0, 0 }, 80 } };
	REQUIRE(GridCovers(grid, old));
	auto next = old;
	CHECK(FindDirtyMembership(grid, old, 1, next, 1).cells.empty());
	next[1].center[0] += 300;
	const auto dynamic = FindDirtyMembership(grid, old, 1, next, 1);
	CHECK_FALSE(dynamic.rebuildStatic);
	CHECK_FALSE(dynamic.cells.empty());
	CHECK(dynamic.cells.size() < grid.Count());
	CHECK(std::ranges::is_sorted(dynamic.cells));
	CHECK(std::adjacent_find(dynamic.cells.begin(), dynamic.cells.end()) == dynamic.cells.end());
	next[0].center[1] += 300;
	CHECK(FindDirtyMembership(grid, old, 1, next, 1).rebuildStatic);
	CHECK(FindDirtyMembership(grid, old, 1, old, 2).rebuildStatic);
	const auto removed = FindDirtyMembership(grid, old, 1, std::span<const Sphere>(old).first(1), 1);
	CHECK_FALSE(removed.rebuildStatic);
	CHECK_FALSE(removed.cells.empty());
	next[1].center[0] = 1000;
	CHECK_FALSE(GridCovers(grid, next));
	CHECK(SameGrid(grid, grid));
}


TEST_CASE("Fog occlusion generations ignore positive intensity changes but reject changed rays", "[dx12][fog]")
{
	using namespace DX12Native;
	PackedNativeLight first{};
	first[0] = { 1, 2, 3, 500 };
	first[1][0] = 2;
	first[3][0] = 1;
	auto next = first;
	next[1][0] = 9;
	CHECK(SameFogOcclusion(first, next));
	next[1][0] = 0;
	CHECK_FALSE(SameFogOcclusion(first, next));
	next = first;
	next[0][0] += 1;
	CHECK_FALSE(SameFogOcclusion(first, next));
	next = first;
	next[2][3] = 1;
	CHECK_FALSE(SameFogOcclusion(first, next));
	next = first;
	next[3][0] = 2;
	CHECK_FALSE(SameFogOcclusion(first, next));
}

TEST_CASE("Surface attenuation metadata extends the fog light ABI without changing it", "[dx12][shadow]")
{
	using namespace DX12Native;
	PackedNativeLight fog{};
	fog[0] = { 1.0f, 2.0f, 3.0f, 100.0f };
	fog[3] = { 2.0f, std::bit_cast<float>(42u), 0.0f, 0.0f };
	const auto surface = PackNativeSurfaceLight(fog, 0.01f, 16.0f, 1024u, 3.0f);
	CHECK(sizeof(fog) == 64);
	CHECK(sizeof(surface) == 80);
	for (size_t i = 0; i < fog.size(); ++i)
		CHECK(surface[i] == fog[i]);
	CHECK(surface[4][0] == 0.01f);
	CHECK(surface[4][1] == 16.0f);
	CHECK(std::bit_cast<uint32_t>(surface[4][2]) == 1024u);
	CHECK(surface[4][3] == 3.0f);
}

TEST_CASE("Compact visibility atlas capacity is independent of total inventory", "[dx12][shadow]")
{
	using namespace DX12Native;
	constexpr uint64_t pixels = 1920ull * 1080ull;
	const auto rows = SurfaceAtlasRows(pixels, pixels);
	CHECK(uint64_t(rows) * kSurfaceAtlasWidth >= kSurfaceHeaderWords + 2 * pixels);
	CHECK(uint64_t(rows - 1) * kSurfaceAtlasWidth < kSurfaceHeaderWords + 2 * pixels);
	CHECK(SurfaceAtlasRows(pixels, 4 * pixels) > rows);
	CHECK(SurfaceAtlasRows(pixels, 1ull << 32) == kSurfaceMaxAtlasRows);
}

TEST_CASE("Half shadow receiver dimensions preserve odd viewport edges", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowLogicalExtent(1920u, kShadowQualityOffloading) == 960u);
	CHECK(ShadowLogicalExtent(1081u, kShadowQualityOffloading) == 541u);
	CHECK(ShadowRenderCoordinate(540u, 1081u, kShadowQualityOffloading) == 1080u);
}
