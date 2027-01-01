#include "../../package/Shaders/Common/NativeGeometryMasks.hlsli"
#include "../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Features/DX12/AccelerationBatchPolicy.h"
#include "Features/DX12/AdaptiveWorkloadBudget.h"
#include "Features/DX12/AlphaBakePolicy.h"
#include "Features/DX12/CharacterCaptureOrder.h"
#include "Features/DX12/CharacterTopologyPolicy.h"
#include "Features/DX12/DX12ControlMode.h"
#include "Features/DX12/DX12FenceRetirementPolicy.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Features/DX12/FullShadowLightConsolidation.h"
#include "Features/DX12/GeometryEquivalencePolicy.h"
#include "Features/DX12/HeapPageCursor.h"
#include "Features/DX12/HeldGeometryPolicy.h"
#include "Features/DX12/IlluminationCapture.h"
#include "Features/DX12/IlluminationFireLighting.h"
#include "Features/DX12/IlluminationFirePolicy.h"
#include "Features/DX12/IlluminationMaterialPolicy.h"
#include "Features/DX12/IlluminationSettings.h"
#include "Features/DX12/IlluminationShorePolicy.h"
#include "Features/DX12/IlluminationTextures.h"
#include "Features/DX12/NativeLightPublication.h"
#include "Features/DX12/NativePipelineStartup.h"
#include "Features/DX12/NativeSession.h"
#include "Features/DX12/NativeWorldClusterPolicy.h"
#include "Features/DX12/ShadowSlotPolicy.h"
#include "Features/DX12/SpatialGrid.h"
#include "Features/DX12/TilePreparationPolicy.h"
#include "Features/NativeLLF/NativeLightDeliveryPolicy.h"
#include "Features/NativeLLF/NativeLightMetadataPolicy.h"
#include "Features/NativeLLF/NativeLightSpatialPolicy.h"
#include "Utils/ParticleLightMath.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

namespace
{
	constexpr int64_t kTestClockFrequency = 1'000'000'000;

	int64_t TestClock()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch())
		    .count();
	}
}

TEST_CASE("Native viewer waits for a game-thread menu or direct load", "[dx12][runtime-task]")
{
	OSNative::ViewerStartup start;
	CHECK_FALSE(start.TryQueue());
	CHECK_FALSE(start.Begin(true, true));
	start.Arm();
	REQUIRE(start.TryQueue());
	CHECK_FALSE(start.TryQueue());
	CHECK_FALSE(start.Begin(false, false));

	REQUIRE(start.TryQueue());
	start.Retry();
	REQUIRE(start.TryQueue());
	SECTION("Normal main menu") { REQUIRE(start.Begin(true, false)); }
	SECTION("Loading a save without the menu") { REQUIRE(start.Begin(false, true)); }
	start.Arm();
	start.Retry();
	CHECK_FALSE(start.TryQueue());
	CHECK_FALSE(start.Begin(true, true));
}

TEST_CASE("Menu preparation publishes a mode-specific program prefix and stops on cancellation", "[dx12][runtime-task]")
{
	using namespace DX12Native::Startup;
	Programs shadows(false);
	REQUIRE(shadows.Count() == uint32_t(Stage::Indirect));
	CHECK_FALSE(shadows.HasStage(Stage::Visibility));
	REQUIRE(shadows.Start());
	CHECK_FALSE(shadows.Start());
	for (uint32_t index = 0; index < shadows.Count(); ++index) {
		CHECK_FALSE(shadows.HasStage(Stage(index)));
		CHECK(shadows.Complete(index) == (index + 1 < shadows.Count()));
		CHECK(shadows.HasStage(Stage(index)));
	}
	shadows.Cancel();
	CHECK(shadows.HasStage(Stage::Guides));
	CHECK_FALSE(shadows.HasStage(Stage::Indirect));
	CHECK_FALSE(shadows.Start());

	Programs interrupted(true);
	REQUIRE(interrupted.Count() == uint32_t(Stage::Count));
	REQUIRE(interrupted.Start());
	REQUIRE(interrupted.Complete(0));
	interrupted.Cancel();
	CHECK_FALSE(interrupted.Complete(1));
	CHECK_FALSE(interrupted.HasStage(Stage::Visibility));
	CHECK_FALSE(interrupted.HasStage(Stage::Clusters));
	CHECK_FALSE(interrupted.Start());

	Programs reloaded(true);
	CHECK_FALSE(reloaded.HasStage(Stage::Visibility));
	REQUIRE(reloaded.Start());
	for (uint32_t index = 0; index < reloaded.Count(); ++index)
		CHECK(reloaded.Complete(index) == (index + 1 < reloaded.Count()));
	CHECK(reloaded.HasStage(Stage::Recurrent));
	CHECK(reloaded.HasStage(Stage::Direct));
	CHECK_FALSE(reloaded.HasStage(Stage::Count));
}

TEST_CASE("Native worker capacity rounds fifty percent upward", "[dx12][runtime-task]")
{
	using DX12::TaskWorkerCount;
	CHECK(TaskWorkerCount(0) == 1);
	CHECK(TaskWorkerCount(1) == 1);
	CHECK(TaskWorkerCount(3) == 2);
	CHECK(TaskWorkerCount(4) == 2);
	CHECK(TaskWorkerCount(5) == 3);
	CHECK(TaskWorkerCount(6) == 3);
	CHECK(TaskWorkerCount(8) == 4);
	CHECK(TaskWorkerCount(12) == 6);
	CHECK(TaskWorkerCount(16) == 8);
	CHECK(TaskWorkerCount(24) == 12);
	CHECK(TaskWorkerCount(32) == 16);
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 0));
	CHECK(DX12::PreparationWorkerAcceptsRequest(5, 4));
	CHECK_FALSE(DX12::PreparationWorkerAcceptsRequest(5, 5));
}

TEST_CASE("Whole interiors use enumeration and memory rather than spatial or light limits", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(CanConsolidateInterior(true, true, false));
	CHECK_FALSE(CanConsolidateInterior(false, true, false));
	CHECK_FALSE(CanConsolidateInterior(true, false, false));
	CHECK_FALSE(CanConsolidateInterior(true, true, true));
	CHECK(ClassifyTilePreparation(true, true, false, true) == TilePreparationOutcome::Partial);
	CHECK_FALSE(ConsolidationHeadroomImproved(109, 100));
	CHECK(ConsolidationHeadroomImproved(110, 100));
	CHECK(ConsolidationHeadroomImproved(1, 0));
	CHECK_FALSE(ConsolidationHeadroomImproved(0, 0));
	ConsolidationHeadroom unblocked, blocked{ true };
	CHECK(unblocked.Allows(0));
	CHECK_FALSE(blocked.Allows(300));
	CHECK_FALSE(blocked.Allows(329));
	CHECK(blocked.Allows(330));
	CHECK(ConsolidationRetryDelayMs(1) == 2000);
	CHECK(ConsolidationRetryDelayMs(3) == 8000);
	CHECK(ConsolidationRetryDelayMs(100) == 64000);
}

TEST_CASE("A reflection capture does not disable subsequent world materials", "[dx12][material]")
{
	struct DrawState
	{
		enum class ExtraShaderDescriptors : uint32_t
		{
			IsReflections = 1u << 1
		};
		struct
		{
			uint32_t ExtraShaderDescriptor = 1;
		} permutationData;
		bool inWorld = true;
		bool isMapMenuOpen = false;
		bool activeReflections = false;
	} state;
	constexpr auto reflection = static_cast<uint32_t>(DrawState::ExtraShaderDescriptors::IsReflections);

	CHECK(DX12::IsIlluminationWorldDraw(state));
	state.activeReflections = true;
	state.permutationData.ExtraShaderDescriptor |= reflection;
	CHECK_FALSE(DX12::IsIlluminationWorldDraw(state));
	state.permutationData.ExtraShaderDescriptor &= ~reflection;
	CHECK(DX12::IsIlluminationWorldDraw(state));
	state.isMapMenuOpen = true;
	CHECK_FALSE(DX12::IsIlluminationWorldDraw(state));
	state.isMapMenuOpen = false;
	state.inWorld = false;
	CHECK_FALSE(DX12::IsIlluminationWorldDraw(state));
}

TEST_CASE("Flame volume stays at the emitter as particles rise, shrink and fade", "[dx12][material]")
{
	const float3 bed(10, -20, 33);
	DX12::FireParticles particles(bed);
	CHECK(particles.Resolve(false).height == 0);
	particles.Sample({ 10, -20, 34 }, 20, 0.9f, 0.5f, 0.2f, 0.7f);
	const auto first = particles.Resolve(false);
	CHECK(first.base == bed);
	CHECK(first.height == 44);
	CHECK(first.opacity == 0.5f);
	particles.Sample({ 14, -15, 54 }, 20, 0.2f, 0.8f, 0.6f, 0.7f);
	const auto full = particles.Resolve(false);
	CHECK(full.base == first.base);
	CHECK(full.height == first.height);
	CHECK(full.opacity == 1);
	DX12::FireParticles candle(bed);
	candle.Sample({ 10, -20, 35 }, 1.25f, 0.9f, 0.75f, 0.2f, 0.33f);
	CHECK(candle.Resolve(true).height == 3.5f);
}

TEST_CASE("Expired, invalid and dispersed particles leave the original draw intact", "[dx12][material]")
{
	using DX12::FireParticles;
	CHECK(FireParticles::ActiveCount(2, 2, 396, 0, 0) == 2);
	CHECK(FireParticles::ActiveCount(16, 16, 18, 2, 14) == 14);
	CHECK(FireParticles::ActiveCount(12, 14, 18, 2, 14) == 12);
	CHECK(FireParticles::ActiveCount(16, 16, 18, 3, 16) == 0);
	CHECK(FireParticles::ActiveCount(32, 16, 18, 0, 0) == 0);
	CHECK(FireParticles::ActiveCount(200, 200, 396, 0, 0) == 0);
	constexpr float invalid = std::numeric_limits<float>::quiet_NaN();
	FireParticles particles({ 0, 0, 0 });
	particles.Sample({}, 10, 1, 1, 1, 1);
	particles.Sample({}, 10, 0, 1, 0, 1);
	particles.Sample({}, 10, 1, invalid, 0, 1);
	particles.Sample({ invalid, 0, 0 }, 10, 1, 1, 0, 1);
	CHECK(particles.Resolve(false).height == 0);
	particles.Sample({}, 10, 1, 1, 0, 1);
	particles.Sample({ 200, 0, 0 }, 10, 1, 0.05f, 0.98f, 1);
	CHECK(particles.Resolve(false).height == 22);
	particles.Sample({ 200, 0, 0 }, 10, 1, 1, 0, 1);
	CHECK(particles.Resolve(false).height == 0);
	CHECK(DX12::StaticFireVolume({}, 112, 1, true).height == 0);
	CHECK(DX12::StaticFireVolume({}, 267, 1.2f, false).height == 0);
	const auto flame = DX12::StaticFireVolume({ 0, 0, 8 }, 10, 2, true);
	CHECK(flame.base.z == 0);
	CHECK(flame.height == 16);
}

TEST_CASE("Fire batch merges hearth layers and preserves adjacent candles even at capacity", "[dx12][material]")
{
	DX12::FireBatch<3> batch;
	const float3 white(1, 1, 1);
	CHECK_FALSE(batch.Add(1, {}, white, false));
	CHECK_FALSE(batch.Add(1, { {}, 10, 0 }, white, false));
	CHECK_FALSE(batch.Add(1, { {}, 10, 1 }, {}, false));
	REQUIRE(batch.Add(1, { { 2, -8, 4 }, 42, 1 }, white, false));
	REQUIRE(batch.Add(2, { {}, 53, 1 }, white, false));
	REQUIRE(batch.Get().size() == 1);
	CHECK(batch.Get()[0].baseHeight.w == 53);
	CHECK(batch.Get()[0].tintCandle.w == 1);
	REQUIRE(batch.Add(3, { {}, 3.5f, 0.5f }, white, true));
	REQUIRE(batch.Add(4, { { 1, 0, 0 }, 3.5f, 1 }, white, true));
	REQUIRE(batch.Get().size() == 3);
	CHECK(batch.Get()[1].tintCandle == float4(1, 1, 1, -0.5f));
	CHECK(batch.Add(4, { { 1, 0, 0 }, 3.5f, 1 }, white, true));
	CHECK(batch.Add(5, { { 1.01f, 0, 0 }, 3.5f, 1 }, white, true));
	CHECK_FALSE(batch.Add(6, { { 2, 0, 0 }, 3.5f, 1 }, white, true));
	batch.Clear();
	CHECK(batch.Get().empty());
	CHECK(batch.Add(4, { { 2, 0, 0 }, 3.5f, 1 }, white, true));
	CHECK(batch.Get().size() == 1);
}

TEST_CASE("A flame and its consolidated lights share one bounded pulse in game time", "[dx12][material]")
{
	const float3 base(15, 23, 8);
	const float phase = FirePulse::Phase(base);
	const float t = 0.17f;
	const float gain = FirePulse::Gain(t, phase, false);
	REQUIRE(std::abs(gain - 1.0f) > 0.01f);
	for (int i = 0; i < 600; ++i) {
		const float time = float(i) / 60.0f;
		CHECK(std::abs(FirePulse::Gain(time, phase, false) - 1.0f) <= 0.281f);
		CHECK(std::abs(FirePulse::Gain(time, phase, true) - 1.0f) <= 0.124f);
	}
	const float3 amber(1.0f, 0.62f, 0.3f);
	const float3 centerOfFire(15, 23, 26);
	DX12::FireLighting fire;
	DX12::FireBatch<3> batch;
	REQUIRE(batch.Add(1, { base, 40, 1 }, amber, false));
	REQUIRE(batch.Add(2, { { 200, 0, 0 }, 4, 0.5f }, amber, true));
	fire.Record(batch.Get(), 10, 4, 12);
	REQUIRE(fire.Begin(11, 4, 12, t));
	CHECK(fire.Gain(centerOfFire, amber, false, false) == gain);
	CHECK(fire.Gain(centerOfFire, amber, false, true) == gain);
	CHECK(fire.Gain(centerOfFire, amber, true, true) == 1.0f);
	CHECK(fire.Gain(centerOfFire, { 0.5f, 0.6f, 1.0f }, false, true) == 1.0f);
	CHECK(fire.Gain(centerOfFire, { 1, 1, 1 }, false, false) == 1.0f);
	CHECK(fire.Gain({ 60, 23, 26 }, amber, false, true) == 1.0f);
	const float candle = FirePulse::Gain(t, FirePulse::Phase({ 200, 0, 0 }), true);
	CHECK(fire.Gain({ 200, 0, 2 }, amber, false, true) == 1.0f + (candle - 1.0f) * 0.5f);
	REQUIRE(fire.Begin(11, 4, 12, t));
	CHECK(fire.Gain(centerOfFire, amber, false, true) == gain);
	CHECK_FALSE(fire.Begin(12, 4, 12, t));
	CHECK(fire.Gain(centerOfFire, amber, false, true) == 1.0f);
	fire.Record(batch.Get(), 12, 4, 12);
	CHECK_FALSE(fire.Begin(13, 4, 13, t));
	fire.Record(batch.Get(), 13, 4, 12);
	CHECK_FALSE(fire.Begin(14, 5, 12, t));
}

TEST_CASE("Firelight persists outside the view only for the same stationary light", "[dx12][material]")
{
	const float3 amber(1.0f, 0.6f, 0.2f);
	const float3 position(0, 0, 18);
	DX12::FireLighting fire;
	DX12::FireBatch<1> batch;
	REQUIRE(batch.Add(1, { { 0, 0, 0 }, 40, 1 }, amber, false));
	fire.Record(batch.Get(), 7, 42, 3);
	REQUIRE(fire.Begin(8, 42, 3, 0.1f));
	CHECK(fire.Gain(position, amber, false, true, 47) == FirePulse::Gain(0.1f, 0, false));
	REQUIRE(fire.Begin(9, 42, 3, 0.2f));
	CHECK(fire.Gain(position, amber, false, true, 48) == 1.0f);
	CHECK(fire.Gain(position, amber, false, true, 47) == FirePulse::Gain(0.2f, 0, false));
	REQUIRE(fire.Begin(10, 42, 3, 0.3f));
	CHECK(fire.Gain({ 10, 0, 18 }, amber, false, true, 47) == 1.0f);
	CHECK_FALSE(fire.Begin(11, 42, 3, 0.4f));
	fire.Record(batch.Get(), 11, 42, 3);
	REQUIRE(fire.Begin(12, 42, 3, 0.5f));
	CHECK(fire.Gain(position, amber, false, true, 47) == FirePulse::Gain(0.5f, 0, false));
	CHECK_FALSE(fire.Begin(13, 43, 3, 0.6f));
}

TEST_CASE("Fire updates only changed light records and restores disappearing emitters", "[dx12][material]")
{
	using namespace NativeLLF::DeliveryPolicy;
	std::array<float, 5> gain{ 1, 1, 1, 1, 1 };
	const auto pulse = [](uint32_t i) { return i == 2 ? 1.15f : 1.0f; };
	constexpr DirtyRange clean{ 5, 5, true };
	const auto first = UpdateGains(clean, gain, pulse);
	CHECK(first.first == 2);
	CHECK(first.last == 3);
	CHECK_FALSE(first.identical);
	CHECK(UpdateGains(clean, gain, pulse).identical);
	const auto next = UpdateGains({ 1, 2, false }, gain, [](uint32_t i) { return i == 3 ? 0.94f : 1.0f; });
	CHECK(next.first == 1);
	CHECK(next.last == 4);
	CHECK(gain[2] == 1.0f);
	const auto clear = UpdateGains(clean, gain, [](uint32_t) { return 1.0f; });
	CHECK(clear.first == 3);
	CHECK(clear.last == 4);
	CHECK(gain[3] == 1.0f);
}

TEST_CASE("Illumination separates physical flames from their companion layers and magic", "[dx12][material]")
{
	using namespace DX12;
	constexpr auto candle = kIlluminationFire | kIlluminationCandle;
	CHECK(IlluminationFlame(R"(textures\EmbersHD\MX_FireAtlas02.dds)", {}, "pFXfireWithEmbers:1", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("mx_fireatlas02sm.dds", {}, "pFXfireWithEmbersSmall:1", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("mx_fireatlas02.dds", "gradients/mx_fire01.dds", "FlamesSmall03", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("textures/torchng/mx_carriedflame.dds", {}, "TorchFire01", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("candleflame01.dds", {}, "CandleFlame01", {}) == candle);
	CHECK(IlluminationFlame("candleflame01.dds", "gradfirecloak01.dds", "flickerDwLighttest_interior46:0", {}) == candle);
	CHECK(IlluminationFlame("fxfireatlas02.dds", "gradfireexplosion.dds", "FlamesSmall03", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("fxfireatlas04.dds", "gradfireexplosion.dds", "Flames:0", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("fxfireatlas04.dds", "GradFlame01.dds", "l2_flames02grant:0", {}) == kIlluminationFire);
	CHECK(IlluminationFlame("vaportile01.dds", "gradflame01.dds", "Flames02grant01:0", {}) == kIlluminationFire);

	CHECK(IlluminationFlame({}, {}, {}, {}) == 0);
	CHECK(IlluminationFlame("mx_fireatlas02blue.dds", {}, "pFXfireWithEmbers:1", {}) == 0);
	CHECK(IlluminationFlame("mx_fireatlas02.dds", "gradpurpleflame01.dds", "pFXfireWithEmbers:1", {}) == 0);
	CHECK(IlluminationFlame("mx_smoke02.dds", {}, "smoke", {}) == 0);
	CHECK(IlluminationFlame("mx_lightglow05.dds", {}, "Glow01:0", {}) == 0);
	CHECK(IlluminationFlame("candleflame01green.dds", {}, "CandleFlame01", {}) == 0);
	CHECK(IlluminationFlame("candleglow01.dds", {}, "CandleGlow01", {}) == 0);
	CHECK(IlluminationFlame("fxglowysparksmoving.dds", "gradflame01.dds", "pFireSparks", {}) == 0);
	CHECK(IlluminationFlame("vaportile01.dds", "gradflame01.dds", "lightRays01:0", {}) == 0);
	CHECK(IlluminationFlame("fxfireanim04loop.dds", "gradflame01.dds", "pFlameSpellBase", {}) == 0);
	CHECK(IlluminationFlame("fxfireatlas02.dds", "gradfireexplosion.dds", "SuperSprayFire", {}) == 0);
}

TEST_CASE("Illumination requires a torch rig for emitters shared with spell projectiles", "[dx12][material]")
{
	using namespace DX12;
	constexpr auto atlas = "fxfireatlas04.dds";
	constexpr auto explosion = "gradfireexplosion.dds";
	constexpr auto flame = "gradflame01.dds";
	CHECK(IlluminationFlame(atlas, explosion, "pFireballCore04", "TorchFire") == kIlluminationFire);
	CHECK(IlluminationFlame(atlas, flame, "pFireballCore04", "BillBoardNode") == kIlluminationFire);
	CHECK(IlluminationFlame(atlas, flame, "pFireballCore05", "MPSTorchFire01") == kIlluminationFire);
	CHECK(IlluminationFlame(atlas, explosion, "pFireballCore04", "Fireball01HandEffects") == 0);
	CHECK(IlluminationFlame(atlas, explosion, "pFireballCore09", {}) == 0);
	CHECK(IlluminationFlame(atlas, flame, "pFireballCore05", {}) == 0);
	CHECK(IlluminationFlame(atlas, "gradbluefirestream04.dds", "pFireballCore04", "TorchFire") == 0);
}

TEST_CASE("Shore motion shares one world transform per rig and keeps the nearest placements", "[dx12][material]")
{
	using namespace DX12;
	ShoreBatch batch;
	constexpr float invalid = std::numeric_limits<float>::quiet_NaN();
	CHECK_FALSE(batch.Add({}, 0, { 1, 0 }, false, {}));
	CHECK_FALSE(batch.Add({}, 1, {}, false, {}));
	CHECK_FALSE(batch.Add({ 0, 0, invalid }, 1, { 1, 0 }, false, {}));
	CHECK_FALSE(batch.Add({}, 1, { invalid, 0 }, false, {}));
	CHECK(batch.controls.x == 0);

	const float3 eye{ 100, 0, 0 };
	REQUIRE(batch.Add({ 90, 0, 0 }, 2, { 0, -2 }, true, eye));
	REQUIRE(batch.Add({ 90, 0, 0 }, 2, { 0, -1 }, true, eye));
	CHECK(batch.controls.x == 1);
	CHECK(batch.sources[0].rotation == float4(0, -1, 1, 0));
	for (uint32_t i = 1; i < kShoreCount; ++i)
		REQUIRE(batch.Add({ 100.f - i, 0, 0 }, 1, { 1, 0 }, false, eye));
	CHECK(batch.controls.x == float(kShoreCount));
	batch.Add({ 10, 0, 0 }, 1, { 1, 0 }, false, eye);
	CHECK(batch.sources[0].baseScale.x == 90);
	batch.Add(eye, 1, { 1, 0 }, false, eye);
	CHECK(batch.controls.x == float(kShoreCount));
	CHECK(batch.sources[0].baseScale.x == 100);
}

TEST_CASE("Illumination replaces only paired ocean wave draws", "[dx12][material]")
{
	using namespace DX12;
	constexpr auto idle = "OceanWavesShaderIdle";
	constexpr auto straight = "OceanWavesStraight";
	constexpr auto curved = "OceanWaveCurveOuter";
	constexpr auto curvedFlags = kIlluminationShoreWave | kIlluminationCurvedShore;

	CHECK(IlluminationShoreWave("WATER", idle, straight, false) == kIlluminationShoreWave);
	CHECK(IlluminationShoreWave("WaterFoam", idle, straight, true) == kIlluminationShoreWave);
	CHECK(IlluminationShoreWave("water", "oceanwavesshaderidle", "oceanwavecurveouter", false) == curvedFlags);
	CHECK(IlluminationShoreWave("WaterFoam", idle, curved, true) == curvedFlags);
	CHECK(IlluminationShoreWave("WaterFoam", idle, curved, false) == 0);
	CHECK(IlluminationShoreWave("WATER", idle, straight, true) == 0);
	CHECK(IlluminationShoreWave("WATER", "River", straight, false) == 0);
	CHECK(IlluminationShoreWave("WaterFoam", idle, "Waterfall", true) == 0);
	CHECK(IlluminationShoreWave("Spray", idle, curved, true) == 0);
	CHECK(IlluminationShoreWave({}, {}, {}, false) == 0);
}

TEST_CASE("Shore waves suppress their original spray without hiding standalone churn", "[dx12][material]")
{
	struct Node
	{
		std::string_view name;
		const Node* parent = nullptr;
	};
	using DX12::IlluminationShoreSplash;
	Node rig{ "OceanWavesStraight" };
	const Node base{ "OceanWavesBaseAnim", &rig };
	const Node splash{ "WaveSplashAnim", &base };
	Node churn{ "FXSplashLargeChurnNoRapids", &splash };
	const Node ordered{ "OrderedRenderingNode", &churn };
	const Node emitter{ "pWaterSPlashMid-Emitter", &ordered };

	CHECK(IlluminationShoreSplash("pWaterSPlashMid", &emitter) == &rig);
	CHECK(IlluminationShoreSplash("pWaterSPlashFront", &emitter));
	CHECK(IlluminationShoreSplash("pWaterSmall03", &emitter));
	CHECK(IlluminationShoreSplash("PCloudSmoke07", &emitter));
	CHECK(IlluminationShoreSplash("boundPush", &churn));
	CHECK_FALSE(IlluminationShoreSplash("WATER", &churn));
	rig.name = "OceanWaveCurveOuter";
	CHECK(IlluminationShoreSplash("pWaterSmall03", &emitter));
	rig.name = "Waterfall";
	CHECK_FALSE(IlluminationShoreSplash("PCloudSmoke07", &emitter));
	churn.parent = nullptr;
	CHECK_FALSE(IlluminationShoreSplash("pWaterSPlashMid", &emitter));
	CHECK_FALSE(IlluminationShoreSplash("boundPush", &churn));
}

TEST_CASE("Illumination borrows idle shader workers only under unthrottled demand", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(IlluminationHelperLimit(0) == 0);
	CHECK(IlluminationHelperLimit(4) == 0);
	CHECK(IlluminationHelperLimit(6) == 1);
	CHECK(IlluminationHelperLimit(16) == 4);
	BS::thread_pool<> compiler(1);
	auto scheduler = std::make_shared<TaskScheduler>(1, TestClock, kTestClockFrequency);
	std::atomic<unsigned> offered = 0;
	scheduler->EnableWorkerSharing(1, [&](TaskScheduler::Task task) {
		++offered;
		compiler.detach_task(std::move(task));
		return true;
	});

	std::mutex mutex;
	std::condition_variable cv;
	unsigned started = 0;
	bool release = false;
	const auto block = [&] {
		std::unique_lock lock(mutex);
		++started;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	};
	CHECK(scheduler->TrySubmit(TaskLane::CharacterPrepare, block));
	{
		std::unique_lock lock(mutex);
		CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return started == 1; }));
	}
	CHECK(scheduler->TrySubmit(TaskLane::CharacterPrepare, [] {}));
	scheduler->SetPressure(0, true);
	CHECK(scheduler->TrySubmit(TaskLane::Grouping, block));
	scheduler->SetPressure(1, false);
	CHECK(scheduler->TrySubmit(TaskLane::Grouping, block));
	scheduler->SetPressure(0, false, false, kFirstThrottleStage);
	CHECK(scheduler->TrySubmit(TaskLane::Grouping, block));
	CHECK(offered.load() == 0);
	scheduler->SetPressure(0, false);
	CHECK(scheduler->TrySubmit(TaskLane::Grouping, block));
	{
		std::unique_lock lock(mutex);
		CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return started == 2; }));
		CHECK(scheduler->Snapshot().helpers == 1);
		release = true;
	}
	cv.notify_all();
	scheduler->Close();
	compiler.wait();
	CHECK(started == 5);
	CHECK(scheduler->Snapshot().peakActive == 2);
	CHECK(scheduler->Snapshot().assistedTasks >= 1);
}

TEST_CASE("A delayed shader worker never holds a native task during shutdown", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler::Task held;
	auto scheduler = std::make_shared<TaskScheduler>(1, TestClock, kTestClockFrequency);
	scheduler->EnableWorkerSharing(1, [&](TaskScheduler::Task task) {
		held = std::move(task);
		return true;
	});
	std::atomic<bool> running = false, release = false;
	std::atomic<unsigned> completed = 0;
	REQUIRE(scheduler->TrySubmit(TaskLane::Acceleration, [&] {
		running.store(true);
		running.notify_all();
		release.wait(false);
	}));
	running.wait(false);
	CHECK(scheduler->TrySubmit(TaskLane::Acceleration, [&] { ++completed; }));
	release.store(true);
	release.notify_all();
	scheduler->Close();
	CHECK(completed.load() == 1);
	REQUIRE(held);
	held();
	scheduler.reset();
	held();
	CHECK(completed.load() == 1);
}

TEST_CASE("Moving illumination metadata follows material ranges and UV contents", "[dx12][runtime-task]")
{
	DX12::IlluminationCapture actor;
	actor.parts.emplace_back().path = "armor.dds";
	actor.packedUVs = { 1, 2, 3 };
	auto next = actor;
	CHECK(actor.SameMovingSurface(next));
	SECTION("tint") { next.parts.front().tint.x = 0.1f; }
	SECTION("texture") { next.parts.front().path = "skin.dds"; }
	SECTION("topology") { ++next.parts.front().firstTriangle; }
	SECTION("UV") { ++next.packedUVs.front(); }
	SECTION("emission") { next.parts.front().emission.x = 1; }
	SECTION("material flags") { ++next.parts.front().flags; }
	CHECK_FALSE(actor.SameMovingSurface(next));
}

TEST_CASE("Raytraced illumination starts with independent sampling and reconstruction defaults", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	const IlluminationSettings settings;
	CHECK(nlohmann::json::object().get<IlluminationSettings>() == settings);
	CHECK(nlohmann::json(settings).get<IlluminationSettings>() == settings);
	CHECK(settings.direct.samples == 1.f);
	CHECK(settings.direct.lampSize == 2.f);
	CHECK(settings.direct.mode == ReconstructionMode::Native);
	CHECK(settings.giMode == ReconstructionMode::Native);
	CHECK(settings.aoMode == ReconstructionMode::Performance);
	CHECK(settings.reflectionMode == ReconstructionMode::Performance);
	CHECK((settings.direct.filter == NativeFilterSettings{ 1.f, 0.75f, 0.5f, 0.02f, 16, 1.f }));
	CHECK((settings.giNative == NativeFilterSettings{ 0.75f, 1.f, 0.8f, 0.01f, 8, 1.f }));
	CHECK((settings.aoNative == NativeFilterSettings{ 2.f, 0.8f, 0.5f, 0.05f, 32, 1.f }));
	CHECK((settings.reflectionNative == NativeFilterSettings{ 2.f, 0.9f, 0.69f, 0.035f, 2, 1.f }));
	CHECK(settings.giStrength == 1.5f);
	CHECK(settings.aoRadius == 64.f);
	CHECK(settings.reflectionStrength == 1.5f);
	CHECK(settings.reflectionGlossiness == 0.7f);
	CHECK(settings.maxRoughness == 0.5f);
	CHECK(settings.reflectionEdgeGlow);
	CHECK(settings.waterReflectionStrength == 0.6f);
	const IlluminationPlan plan(settings);
	CHECK(plan.active == kHitSignals);
	CHECK(plan.quarter == (kHitGI | kHitAO));
	CHECK(plan.checker == (kHitReflection | kHitAO));
}

TEST_CASE("Illumination presets retain sampling, modes and recurrent controls", "[dx12][runtime-task]")
{
	using namespace DX12;
	IlluminationSettings settings;
	settings.direct.stochastic = false;
	settings.direct.dominantLight = false;
	settings.direct.lampSize = 13;
	settings.direct.sunSoftness = 1.25f;
	settings.direct.mode = ReconstructionMode::Performance;
	settings.direct.filter = { 1.75f, 0.125f, 0.5f, 0.01f, 0, 0.25f };
	settings.reflectionGlossiness = 0.8f;
	settings.glossyReflectionsOnly = false;
	settings.reflectionEdgeGlow = false;
	settings.giMode = ReconstructionMode::Off;
	settings.aoMode = ReconstructionMode::Native;
	settings.reflectionMode = ReconstructionMode::Native;
	settings.giTrace = { .quarter = false };
	settings.aoTrace = { .checkerboard = true, .quarter = false };
	settings.reflectionTrace = { .checkerboard = true };
	settings.giNative = { 1.25f, 0.625f, 0.85f, 0.03f, 28, 0.5f };
	settings.aoNative = { 0.5f, 0.25f, 0.8f, 0.02f, 2, 0.75f };
	settings.reflectionNative = { 1.5f, 0.75f, 0.95f, 0.05f, 14, 0.9f };
	const nlohmann::json saved = settings;
	CHECK(nlohmann::json::parse(saved.dump()).get<IlluminationSettings>() == settings);
}

TEST_CASE("Native reconstruction changes reset only the affected indirect signals", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	IlluminationSettings original;
	auto edited = original;
	edited.giNative.historyFrames = 0;
	CHECK(edited.HistoryResetMask(original) == kHitGI);
	edited = original;
	edited.aoNative.edgeStrength = 0.25f;
	CHECK(edited.HistoryResetMask(original) == kHitAO);
	edited.reflectionNative.historyFrames = 5;
	CHECK(edited.HistoryResetMask(original) == (kHitAO | kHitReflection));
	edited = original;
	edited.reflectionEdgeGlow = false;
	CHECK(edited.HistoryResetMask(original) == kHitReflection);
	edited = original;
	edited.aoMode = ReconstructionMode::Off;
	CHECK(edited.HistoryResetMask(original) == kHitAO);
	edited = original;
	edited.direct.mode = ReconstructionMode::Off;
	CHECK(edited.TraceSecondaryShadows());
	CHECK(edited.HistoryResetMask(original) == 0u);
	edited = original;
	edited.direct.filter.historyFrames = 0;
	CHECK(edited.HistoryResetMask(original) == 0u);
	edited = original;
	edited.direct.samples = 2.0f;
	CHECK(edited.HistoryResetMask(original) == 0u);
	edited = original;
	edited.direct.shadows = false;
	CHECK(edited.direct.enabled);
	CHECK_FALSE(edited.TraceSecondaryShadows());
	CHECK(edited.HistoryResetMask(original) == (kHitGI | kHitReflection));
}

TEST_CASE("Budget pressure trims weak reflections without changing the trace grid", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	IlluminationSettings settings;
	const IlluminationPlan originalPlan(settings);
	const auto base = settings.MinimumReflectionGloss(0);
	const auto mid = settings.MinimumReflectionGloss(kMaximumWorkloadStage / 2.0);
	const auto peak = settings.MinimumReflectionGloss(kMaximumWorkloadStage);
	CHECK(base > 0);
	CHECK(mid > base);
	CHECK(peak > mid);
	CHECK(settings.MinimumReflectionGloss(kMaximumWorkloadStage + 1) == peak);
	const auto original = settings;
	settings.glossyReflectionsOnly = false;
	CHECK(settings.MinimumReflectionGloss(kMaximumWorkloadStage) == 0);
	CHECK(settings.HistoryResetMask(original) == kHitReflection);
	CHECK(IlluminationPlan(settings).checker == originalPlan.checker);
	CHECK(IlluminationPlan(settings).quarter == originalPlan.quarter);
	settings.reflectionStrength = 0;
	CHECK(settings.MinimumReflectionGloss(0) < 0);
	CHECK(settings.TraceWater());
}

TEST_CASE("Old illumination presets migrate sampling and custom controls", "[dx12][runtime-task]")
{
	using namespace DX12;
	const auto legacy = nlohmann::json::parse(R"({
		"giTrace": {"checkerboard":true, "rayRegeneration":true, "fsr":{"normalStrength":33}},
		"giNative": {"historyFrames":3,"normalAgreement":0.9,"depthTolerance":0.015},
		"aoNative": {"historyWeight":0.25},
		"reflectionNative": {"historyFrames":8,"historyWeight":0.8,"normalAgreement":0.9,"depthTolerance":0.015},
		"direct": {"denoise":false, "lampSize":5},
		"shadowNative": {"historyFrames":5, "edgeStrength":0.75},
		"stochasticShadows":false, "emitterRadius":7, "angularRadius":1.5
	})");
	const auto settings = legacy.get<IlluminationSettings>();
	CHECK(settings.giTrace.quarter);
	CHECK(settings.giTrace.checkerboard);
	CHECK(settings.giNative == IlluminationSettings::kDiffuseNative);
	CHECK(settings.aoNative.historyWeight == 0.25f);
	CHECK(settings.reflectionNative == IlluminationSettings::kReflectionNative);
	CHECK(settings.giMode == ReconstructionMode::Native);
	CHECK(settings.aoMode == ReconstructionMode::Performance);
	CHECK(settings.reflectionMode == ReconstructionMode::Performance);
	CHECK(settings.direct.mode == ReconstructionMode::Off);
	CHECK_FALSE(settings.direct.stochastic);
	CHECK(settings.direct.filter.historyFrames == 5);
	CHECK(settings.direct.filter.edgeStrength == 0.75f);
	CHECK(settings.direct.lampSize == 5.f);
	CHECK(settings.direct.sunSoftness == 1.5f);
	const nlohmann::json saved = settings;
	CHECK_FALSE(saved.at("giTrace").contains("rayRegeneration"));
	CHECK_FALSE(saved.at("giTrace").contains("fsr"));
	CHECK(saved.get<IlluminationSettings>() == settings);
}

TEST_CASE("Malformed illumination settings cannot override other signals", "[dx12][runtime-task]")
{
	using namespace DX12;
	const nlohmann::json input = {
		{ "reflectionTrace", nullptr },
		{ "aoTrace", { { "quarter", 0 }, { "checkerboard", "true" } } },
		{ "aoNative", { { "historyFrames", -1 }, { "edgeStrength", 1.5 } } },
		{ "giNative", { { "historyFrames", 2.5 }, { "edgeStrength", "medium" } } },
		{ "reflectionNative", { { "historyFrames", std::numeric_limits<uint64_t>::max() }, { "edgeStrength", std::numeric_limits<float>::infinity() } } },
		{ "direct", { { "mode", -1 }, { "filter", { { "historyFrames", 50 }, { "edgeStrength", -0.5 } } } } },
		{ "giMode", 9 }, { "aoMode", true }, { "reflectionMode", "fast" },
		{ "reflectionGlossiness", 1.2 }, { "occlusion", 999 }
	};
	const auto settings = input.get<IlluminationSettings>();
	CHECK(settings.reflectionTrace == IlluminationSettings{}.reflectionTrace);
	CHECK(settings.aoTrace == IlluminationSettings{}.aoTrace);
	CHECK(settings.aoNative.historyFrames == 0);
	CHECK(settings.aoNative.edgeStrength == NativeFilterSettings::kEdge.maximum);
	CHECK(settings.direct.filter.historyFrames == NativeFilterSettings::kFrames.maximum);
	CHECK(settings.direct.filter.edgeStrength == NativeFilterSettings::kEdge.minimum);
	CHECK(settings.giNative == IlluminationSettings::kDiffuseNative);
	auto capped = IlluminationSettings::kReflectionNative;
	capped.historyFrames = NativeFilterSettings::kReflectionFrames;
	CHECK(settings.reflectionNative == capped);
	CHECK(settings.occlusion == AmbientOcclusion::RayTraced);
	CHECK(settings.reflectionGlossiness == 1.f);
	CHECK(settings.direct.mode == ReconstructionMode::Native);
	CHECK(settings.giMode == ReconstructionMode::Native);
	CHECK(settings.aoMode == ReconstructionMode::Performance);
	CHECK(settings.reflectionMode == ReconstructionMode::Performance);
}

TEST_CASE("Water strength spans one hundred steps independently of opaque reflection strength", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	for (int step = -1; step <= 101; ++step) {
		const nlohmann::json input = { { "waterReflectionStrength", step / 100.0 + 0.004 }, { "reflectionStrength", 0 },
			{ "enableGI", false }, { "occlusion", AmbientOcclusion::Off }, { "reflectionGlossiness", 0.75 } };
		const auto settings = input.get<IlluminationSettings>();
		const auto expected = std::clamp(step, 0, 100) / 100.f;
		CHECK(Util::ApproxEqual(settings.waterReflectionStrength, expected, Util::kNormalizedRangeEpsilon));
		CHECK(settings.TraceWater() == (expected > 0));
		const IlluminationPlan water(settings);
		CHECK(water.active == (expected > 0 ? kHitReflection : 0u));
		CHECK(water.reconstruct == water.active);
		CHECK(water.FallbackOutputs(kHitSignals) == 0);
		CHECK(settings.reflectionGlossiness == 0.75f);
	}
	IlluminationSettings settings;
	settings.enableGI = false;
	settings.occlusion = AmbientOcclusion::Off;
	settings.waterReflectionStrength = 0;
	CHECK_FALSE(settings.TraceWater());
	CHECK(IlluminationPlan(settings).active == kHitReflection);
	settings.waterReflectionStrength = 1;
	settings.waterReflections = false;
	CHECK_FALSE(settings.TraceWater());
	settings.waterReflections = true;
	settings.enableReflections = false;
	CHECK_FALSE(settings.TraceWater());
	CHECK(IlluminationPlan(settings).active == 0);
}

TEST_CASE("Each reconstruction mode is independent of ray density and other signals", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	IlluminationSettings settings;
	CHECK(IlluminationPlan(settings).reconstruct == kHitSignals);
	CHECK(ReceiverExtent(1921) == 961);
	CHECK(ReceiverExtent(1081) == 541);
	settings.giTrace = { .checkerboard = true, .quarter = false };
	settings.aoTrace = { .checkerboard = false, .quarter = true };
	settings.reflectionTrace = { .checkerboard = true, .quarter = true };
	constexpr ReconstructionMode modes[]{ ReconstructionMode::Off, ReconstructionMode::Performance, ReconstructionMode::Native };
	for (auto gi : modes) {
		for (auto ao : modes) {
			for (auto reflection : modes) {
				settings.giMode = gi;
				settings.aoMode = ao;
				settings.reflectionMode = reflection;
				const IlluminationPlan plan(settings);
				CHECK(plan.active == kHitSignals);
				CHECK(plan.quarter == (kHitAO | kHitReflection));
				CHECK(plan.checker == (kHitGI | kHitReflection));
				const auto diffuse = gi != ReconstructionMode::Off ? kHitGI : 0u;
				const auto visibility = ao != ReconstructionMode::Off ? kHitAO : 0u;
				const auto specular = reflection != ReconstructionMode::Off ? kHitReflection : 0u;
				CHECK(plan.reconstruct == (diffuse | visibility | specular));
				CHECK(plan.FallbackOutputs(plan.reconstruct) == 0);
				CHECK(plan.FallbackOutputs(kHitGI) == (specular | (visibility ? kHitGI : 0u)));
				CHECK(plan.FallbackOutputs(kHitAO) == (specular | diffuse));
				CHECK(plan.FallbackOutputs(kHitReflection) == ((diffuse | visibility) ? kHitGI : 0u));
			}
		}
	}
}

TEST_CASE("Ray AO schedules independently and screen AO requires no indirect traversal", "[dx12][runtime-task]")
{
	using namespace DX12;
	using namespace DX12Native;
	IlluminationSettings settings;
	settings.giStrength = settings.reflectionStrength = settings.waterReflectionStrength = 0;
	settings.aoTrace = { .checkerboard = true, .quarter = false };
	settings.occlusion = AmbientOcclusion::RayTraced;
	const IlluminationPlan ao(settings);
	CHECK(ao.active == kHitAO);
	CHECK(ao.reconstruct == kHitAO);
	CHECK(ao.checker == kHitAO);
	CHECK(ao.quarter == 0);
	CHECK(ao.FallbackOutputs(0) == kHitGI);
	CHECK(ao.FallbackOutputs(kHitAO) == 0);
	CHECK((settings.OcclusionFlags() & (kHitScreenAO | kHitRayAO)) == kHitRayAO);
	settings.occlusion = AmbientOcclusion::ScreenSpace;
	CHECK((settings.OcclusionFlags() & (kHitScreenAO | kHitRayAO)) == kHitScreenAO);
	CHECK(IlluminationPlan(settings).active == 0);
	settings.occlusion = AmbientOcclusion::RayTraced;
	settings.aoStrength = 0;
	CHECK(settings.OcclusionFlags() == 0);
	const IlluminationPlan off(settings);
	CHECK((off.active | off.reconstruct | off.quarter | off.checker) == 0);
	CHECK(off.FallbackOutputs(0) == 0);
}

TEST_CASE("Runtime geometry uses the pool while queue backpressure scales with capacity", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(TaskLaneLimit(TaskLane::RuntimeGeometry, 8) == 8);
	CHECK(TaskLaneLimit(TaskLane::SceneModel, 8) == 1);
	CHECK(TaskLaneLimit(TaskLane::CharacterPrepare, 8) == 1);
	CHECK(TaskLaneQueueLimit(TaskLane::CharacterPrepare, 8) == 2);
	CHECK(TaskLaneQueueLimit(TaskLane::RuntimeGeometry, 2) == 8);
	CHECK(TaskLaneQueueLimit(TaskLane::RuntimeGeometry, 16) == 64);
}

TEST_CASE("Both execution modes reserve critical worker headroom and obey pressure", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(BackgroundTaskLimit(1, false, 1.0, true, false) == 1);
	CHECK(BackgroundTaskLimit(4, false, 0.0, false, false) == 2);
	CHECK(BackgroundTaskLimit(4, true, 0.0, false, false) == 4);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false) == 7);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, true) == 7);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false, 4) == 4);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, true, 4) == 6);
	CHECK(BackgroundTaskLimit(8, false, 0.0, false, false, 8) == 2);
	CHECK(BackgroundTaskLimit(8, false, 0.95, false, false) == 4);
	CHECK(BackgroundTaskLimit(8, true, 0.0, true, false) == 2);
	CHECK(BackgroundTaskLimit(8, false, 0.95, true, true) == 2);
	CHECK(IsBackgroundTask(TaskLane::RuntimeGeometry));
	CHECK(IsBackgroundTask(TaskLane::ScenePrepare));
	CHECK(IsBackgroundTask(TaskLane::StaticGuide));
	CHECK_FALSE(IsBackgroundTask(TaskLane::Acceleration));
	CHECK_FALSE(IsBackgroundTask(TaskLane::SurfaceVisibility));
	CHECK_FALSE(IsBackgroundTask(TaskLane::CharacterPrepare));
}

TEST_CASE("Independent native producers execute concurrently", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2, TestClock, kTestClockFrequency);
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
	TaskScheduler scheduler(2, TestClock, kTestClockFrequency);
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
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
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
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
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
	TaskScheduler scheduler(1, TestClock, kTestClockFrequency);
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

	using DX12::KeepsPreviousContents;
	CHECK(KeepsPreviousContents(TilePreparationOutcome::Retry, false, true));
	CHECK(KeepsPreviousContents(TilePreparationOutcome::Retry, false, false));
	CHECK(KeepsPreviousContents(TilePreparationOutcome::Retry, true, true));
	CHECK_FALSE(KeepsPreviousContents(TilePreparationOutcome::Retry, true, false));
	CHECK_FALSE(KeepsPreviousContents(TilePreparationOutcome::Ready, false, true));
	CHECK_FALSE(KeepsPreviousContents(TilePreparationOutcome::Empty, false, true));
}

TEST_CASE("DXR shadow planes visit each camera pixel once and trace only the requested parity", "[dx12][shadow]")
{
	using namespace DX12Native;
	constexpr uint32_t width = 17, height = 11;
	for (const bool quarter : { false, true }) {
		for (const bool checker : { false, true }) {
			const ShadowTraceLayout grid(width, height, quarter, checker);
			const uint32_t flags = (quarter ? kQuarterShadow : 0u) | (checker ? kCheckerShadow : 0u);
			for (uint32_t frame = 0; frame < kQuarterPhases * kCheckerPhases; ++frame) {
				std::array<uint32_t, width * height> visits{};
				for (uint32_t plane = 0; plane < grid.planes; ++plane) {
					for (uint32_t y = 0; y < grid.rows; ++y) {
						for (uint32_t x = 0; x < grid.columns; ++x) {
							const auto px = ShadowPixelX(x, y, plane, frame, flags, width);
							const auto py = ShadowPixelY(y, plane, frame, flags, height);
							if (px >= width || py >= height)
								continue;
							CHECK(TraceSample(px, py, width, height, frame, quarter, checker, kShadowLane) == (plane == 0));
							CHECK(++visits[py * width + px] == 1u);
						}
					}
				}
				CHECK(std::ranges::count(visits, 1u) == width * height);
			}
		}
	}
}

TEST_CASE("DXR checker reflections and quarter GI and shadows partition every complete block", "[dx12][illumination]")
{
	using namespace DX12Native;
	constexpr unsigned width = 8, height = 6;
	for (unsigned frame = 0; frame < kQuarterPhases; ++frame) {
		for (unsigned y = 0; y < height; ++y) {
			for (unsigned x = 0; x < width; ++x) {
				const bool shadow = TraceSample(x, y, width, height, frame, true, false, kShadowLane);
				const bool gi = TraceSample(x, y, width, height, frame, true, false, kDiffuseLane);
				const bool reflection = TraceSample(x, y, width, height, frame, false, true, kReflectionLane);
				CHECK(unsigned(shadow) + unsigned(gi) + unsigned(reflection) == 1u);
			}
		}
	}
}

TEST_CASE("DXR sampling visits each pixel at the selected density over a full rotation", "[dx12][illumination]")
{
	using namespace DX12Native;
	constexpr unsigned side = 4;
	for (const auto lane : { kShadowLane, kDiffuseLane, kReflectionLane }) {
		for (const bool quarter : { false, true }) {
			for (const bool checker : { false, true }) {
				const auto period = (quarter ? kQuarterPhases : 1u) * (checker ? kCheckerPhases : 1u);
				std::array<unsigned, side * side> visits{};
				for (unsigned frame = 0; frame < period; ++frame) {
					unsigned count = 0;
					for (unsigned y = 0; y < side; ++y) {
						for (unsigned x = 0; x < side; ++x) {
							if (!TraceSample(x, y, side, side, frame, quarter, checker, lane))
								continue;
							++visits[y * side + x];
							++count;
						}
					}
					CHECK(count == visits.size() / period);
				}
				CHECK(std::ranges::count(visits, 1u) == visits.size());
			}
		}
	}
}

TEST_CASE("Packed native visibility bounds array capacity", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowVisibilityCount(0u) == 0u);
	CHECK(ShadowVisibilityCount(1u) == 1u);
	CHECK(ShadowVisibilityCount(4096u) == kMaxLightVisibilitySlots);
	CHECK(kRayTracedFade == 0.5f);
	CHECK(kNativeNearExclusionRadius == 16.0f);
	CHECK(ShadowVisibilityCapacity(0u) == 0u);
	CHECK(ShadowVisibilityCapacity(1u) == 2u);
	CHECK(kSurfaceVisibilityBits == 2u);
	CHECK(kSurfaceLightsPerWord == 16u);
	CHECK(ShadowVisibilityCapacity(16u) == 2u);
	CHECK(ShadowVisibilityCapacity(17u) == 2u);
	CHECK(ShadowVisibilityCapacity(32u) == 2u);
	CHECK(ShadowVisibilityCapacity(33u) == 3u);
	CHECK(ShadowVisibilityCapacity(kMaxLightVisibilitySlots) == kMaxLightVisibilitySlots / kSurfaceLightsPerWord);

	CHECK(ShadowVisibilityTarget(0u) == 0u);
	CHECK(ShadowVisibilityFits(0u, 0u));
	CHECK_FALSE(ShadowVisibilityFits(0u, 1u));
	CHECK_FALSE(ShadowVisibilityFits(2u, 0u));
	CHECK(ShadowVisibilityTarget(40u) == 3u);
	CHECK(ShadowVisibilityTarget(41u) == 4u);
	CHECK_FALSE(ShadowVisibilitySuits(3u, 41u));
	CHECK(ShadowVisibilitySuits(4u, 41u));
	CHECK(ShadowVisibilitySuits(5u, 10u));
	CHECK_FALSE(ShadowVisibilitySuits(6u, 10u));
	CHECK(ShadowVisibilitySuits(6u, 10u, true));
	CHECK_FALSE(ShadowVisibilitySuits(1u, 33u, true));
	CHECK_FALSE(ShadowVisibilityOversized(5u, 10u));
	CHECK(ShadowVisibilityOversized(6u, 10u));
	CHECK_FALSE(ShadowVisibilityOversized(2u, 33u));
	for (uint32_t count = 1; count <= kMaxLightVisibilitySlots; ++count) {
		INFO("lights " << count);
		CHECK(ShadowVisibilitySuits(ShadowVisibilityTarget(count), count));
		CHECK(ShadowVisibilityTarget(count) >= ShadowVisibilityCapacity(count));
		CHECK_FALSE(ShadowVisibilityOversized(ShadowVisibilityTarget(count), count));
	}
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

namespace
{
	DX12Native::FullShadowGrouping BuildTestGrouping(uint32_t unify, uint32_t exclude,
		std::vector<NativeLLF::SpatialPolicy::Source> prepared, std::vector<NativeLLF::SpatialPolicy::Source> runtime)
	{
		NativeLLF::SpatialPolicy::Signature signature;
		signature.settings = { unify, exclude };
		signature.prepared = std::move(prepared);
		signature.runtime = std::move(runtime);
		DX12Native::FullShadowGrouping grouping;
		bool groupingSet = false;
		for (const size_t shards : { 1u, 2u, 8u }) {
			NativeLLF::SpatialPolicy::ParallelGrouping parallel(signature, shards);
			parallel.BuildIndex(0);
			parallel.BuildIndex(1);
			parallel.FindAnchors(0, signature.runtime.size());
			for (size_t shard = 0; shard < shards; ++shard)
				parallel.Discover(shard);
			parallel.Finish();
			if (!groupingSet) {
				grouping = parallel.publication->grouping;
				groupingSet = true;
			} else {
				CHECK(parallel.publication->grouping.preparedRuntime == grouping.preparedRuntime);
				CHECK(parallel.publication->grouping.runtimeGroups == grouping.runtimeGroups);
			}
		}
		return grouping;
	}
}

TEST_CASE("Native grouping gives a runtime light to its nearest prepared anchor", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 128,
		{ { .position = { 0, 0, 0 }, .referenceID = 1 }, { .position = { 100, 0, 0 }, .referenceID = 2 },
			{ .position = { 10, 0, 0 }, .referenceID = 3, .spot = true } },
		{ { .position = { 40, 0, 0 }, .runtimeIdentity = 1 }, { .position = { 90, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 5, 0, 0 }, .runtimeIdentity = 3, .spot = true }, { .position = { 1000, 0, 0 }, .runtimeIdentity = 4 },
			{ .position = { 50, 0, 0 }, .runtimeIdentity = 5 } });
	CHECK(grouping.preparedRuntime == Groups{ { 0, 4 }, { 1 }, {} });
	CHECK(grouping.runtimeGroups == Groups{ { 2 }, { 3 } });
	const auto unmerged = BuildTestGrouping(0, 0, { { .position = { 0, 0, 0 } } },
		{ { .position = { 1, 0, 0 }, .runtimeIdentity = 1 }, { .position = { 2, 0, 0 }, .runtimeIdentity = 2 } });
	CHECK(unmerged.preparedRuntime == Groups{ {} });
	CHECK(unmerged.runtimeGroups == Groups{ { 0 }, { 1 } });
	CHECK(DX12Native::SanitizeFullShadowRadius(63) == 64);
	CHECK(DX12Native::SanitizeFullShadowRadius(513) == 512);
}

TEST_CASE("Native grouping joins nearby runtime lights whatever their owner, in any order", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	std::vector<NativeLLF::SpatialPolicy::Source> runtime{ { .position = { 0, 0, 0 }, .referenceID = 7, .runtimeIdentity = 1 },
		{ .position = { 30, 0, 0 }, .referenceID = 8, .runtimeIdentity = 2 },
		{ .position = { 500, 0, 0 }, .referenceID = 7, .runtimeIdentity = 3 },
		{ .position = { 10, 0, 0 }, .referenceID = 7, .runtimeIdentity = 4, .spot = true } };
	const auto grouping = BuildTestGrouping(64, 0, {}, runtime);
	CHECK(grouping.runtimeGroups == Groups{ { 0, 1 }, { 2 }, { 3 } });
	std::ranges::reverse(runtime);
	auto reversed = BuildTestGrouping(64, 0, {}, runtime).runtimeGroups;
	for (auto& group : reversed) {
		for (auto& member : group) member = runtime.size() - 1 - member;
		std::ranges::sort(group);
	}
	std::ranges::sort(reversed);
	auto expected = grouping.runtimeGroups;
	std::ranges::sort(expected);
	CHECK(reversed == expected);
}

TEST_CASE("Native grouping keeps a carried light out of every group", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 128, { { .position = { 0, 0, 0 }, .referenceID = 1 } },
		{ { .position = { 10, 0, 0 }, .runtimeIdentity = 1, .carried = true }, { .position = { 300, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 310, 0, 0 }, .runtimeIdentity = 3, .carried = true }, { .position = { 320, 0, 0 }, .runtimeIdentity = 4 } });
	CHECK(grouping.preparedRuntime == Groups{ {} });
	CHECK(grouping.runtimeGroups == Groups{ { 0 }, { 1, 3 }, { 2 } });
}

TEST_CASE("Native lights retain their portal membership across consolidation and room attachment", "[dx12][native-llf]")
{
	using Groups = std::vector<std::vector<size_t>>;
	using namespace NativeLLF::SpatialPolicy;
	Signature ready;
	ready.runtime = { { .runtimeIdentity = 1, .rooms = { 1 } }, { .runtimeIdentity = 2, .rooms = { 0, 0, 0, 1 } },
		{ .runtimeIdentity = 3, .rooms = { 1 } }, { .runtimeIdentity = 4 } };
	const auto grouped = BuildTestGrouping(64, 128, { { .referenceID = 5 } }, ready.runtime);
	CHECK(grouped.preparedRuntime == Groups{ { 3 } });
	CHECK(grouped.runtimeGroups == Groups{ { 0, 2 }, { 1 } });

	auto attached = ready;
	attached.frame = ready.frame + 1;
	attached.runtime.back().rooms[0] = 1;
	CHECK_FALSE(CanReuseGrouping(ready, attached, DX12Native::kDefaultLightObservationFrames));
}

TEST_CASE("Native room admission is retried when the engine attaches a room", "[dx12][native-llf]")
{
	using NativeLLF::Policy::AwaitingRoom;
	CHECK(AwaitingRoom(true, false, true, false, false));
	CHECK(AwaitingRoom(true, false, false, true, false));
	CHECK_FALSE(AwaitingRoom(true, false, true, true, true));
	CHECK_FALSE(AwaitingRoom(true, true, false, true, false));
	CHECK_FALSE(AwaitingRoom(false, false, false, false, false));
	CHECK_FALSE(AwaitingRoom(false, false, true, false, false));
	CHECK_FALSE(AwaitingRoom(false, false, false, true, false));
}

TEST_CASE("A placed light the engine leaves dark stays dark", "[dx12][native-llf]")
{
	using NativeLLF::Policy::PlacedLightShines;
	CHECK(PlacedLightShines(false, false));
	CHECK_FALSE(PlacedLightShines(true, false));
	CHECK_FALSE(PlacedLightShines(false, true));
	CHECK_FALSE(PlacedLightShines(true, true));
}

TEST_CASE("The equipped torch selects one valid emitter after a load", "[dx12][native-llf]")
{
	using NativeLLF::Policy::EquippedLights;
	const EquippedLights active{ 1, 2 }, loading{ 1, 2, true }, shared{ 1, 1 };
	CHECK_FALSE(active.Contains(0));
	CHECK_FALSE(active.Contains(3));
	CHECK(active.Contains(1));
	CHECK(active.Contains(2));
	CHECK(active.Select(true, true) == 1);
	CHECK(active.Select(false, true) == 2);
	CHECK(active.Select(true, false) == 1);
	CHECK(loading.Select(true, true) == 2);
	CHECK(loading.Select(true, false) == 1);
	CHECK(loading.Select(false, false) == 0);
	CHECK(shared.Select(true, true) == 1);
	CHECK(EquippedLights{}.Select(false, false) == 0);
}

TEST_CASE("Parallel grouping preserves transitive membership and prepared anchor boundaries", "[dx12][shadow]")
{
	using Groups = std::vector<std::vector<size_t>>;
	const auto grouping = BuildTestGrouping(64, 32, { { .position = { 0, 0, 0 }, .referenceID = 1 } },
		{ { .position = { 20, 0, 0 }, .runtimeIdentity = 1 },
			{ .position = { 70, 0, 0 }, .runtimeIdentity = 2 },
			{ .position = { 120, 0, 0 }, .runtimeIdentity = 3 },
			{ .position = { 170, 0, 0 }, .runtimeIdentity = 4 },
			{ .position = { 400, 0, 0 }, .runtimeIdentity = 5 } });
	CHECK(grouping.preparedRuntime == Groups{ { 0 } });
	CHECK(grouping.runtimeGroups == Groups{ { 1, 2, 3 }, { 4 } });
}

TEST_CASE("Equal merged emitters keep one emitter's intensity at their weighted centre", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	const std::array<Light, 4> braziers{ Light{ .position = { -12, 0, 0 } }, Light{ .position = { 12, 0, 0 } },
		Light{ .position = { 0, -12, 0 } }, Light{ .position = { 0, 12, 0 } } };
	PeakEmission peak;
	WeightedCentre centre;
	for (size_t i = 0; i < braziers.size(); ++i)
		centre.Add(braziers[i].position, peak.Consider(braziers[i].color, braziers[i].fade, i));
	Light merged{ .position = { 99, 99, 99 } };
	peak.Apply(merged);
	REQUIRE(centre.Apply(merged.position));
	CHECK(peak.source == 0);
	CHECK(merged.color.x * merged.fade == 1);
	CHECK(merged.position.x == 0);
	CHECK(merged.position.y == 0);
	CHECK(merged.position.z == 0);
}

TEST_CASE("A merged centre leans toward the brighter emitter", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Position = ConsolidationLight::Vector;
	WeightedCentre centre;
	centre.Add(Position{ 0, 0, 0 }, 1.0);
	centre.Add(Position{ 4, 8, 0 }, 3.0);
	Position position{};
	REQUIRE(centre.Apply(position));
	CHECK(position.x == 3);
	CHECK(position.y == 6);
	WeightedCentre dark;
	dark.Add(Position{ 5, 5, 5 }, 0.0);
	Position kept{ 1, 2, 3 };
	CHECK_FALSE(dark.Apply(kept));
	CHECK(kept.x == 1);
}

TEST_CASE("Peak emission names the first strongest constituent", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Color = ConsolidationLight::Vector;
	PeakEmission peak;
	peak.Consider(Color{ 1, 1, 1 }, 3.0f, 4);
	peak.Consider(Color{ 10, 10, 10 }, 2.0f, 7);
	peak.Consider(Color{ 20, 20, 20 }, 1.0f, 9);
	CHECK(peak.source == 7);
	CHECK(peak.rgb[0] == 10);
	CHECK(peak.fade == 2);
}

TEST_CASE("A merged light keeps its winner's authored colour and fade apart", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	PeakEmission peak;
	peak.Consider(Light::Vector{ 0.827f, 0.557f, 0.263f }, 1.0f, 0);
	peak.Consider(Light::Vector{ 0.62f, 0.314f, 0.106f }, 22.78f, 1);
	Light merged{ .color = { 0.827f, 0.557f, 0.263f } };
	peak.Apply(merged);
	CHECK(peak.source == 1);
	CHECK(merged.color.x == 0.62f);
	CHECK(merged.color.z == 0.106f);
	CHECK(merged.fade == 22.78f);
}

TEST_CASE("A prepared group is drawn at its winner's place and reach", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Light = ConsolidationLight;
	struct Member
	{
		Light light;
		bool flickers = false, prepared = false;
		Light::Vector restPosition{};
	};
	const Member anchor{ .light = { .position = { 0, 0, 0 }, .radius = 128, .emitterRadius = 2 }, .prepared = true, .restPosition = { 1, 2, 3 } };
	Light group = anchor.light;

	const Member live{ .light = { .position = { 40, 50, 60 }, .radius = 300, .emitterRadius = 7 } };
	PlaceAtWinner(live, group);
	CHECK(group.position.x == 40);
	CHECK(group.position.z == 60);
	CHECK(group.radius == 300);
	CHECK(group.emitterRadius == 7);

	const Member flicker{ .light = { .position = { 9, 9, 9 }, .radius = 90, .emitterRadius = 1 }, .flickers = true, .restPosition = { 10, 20, 30 } };
	PlaceAtWinner(flicker, group);
	CHECK(group.position.x == 10);
	CHECK(group.position.y == 20);
	CHECK(group.radius == 90);

	PlaceAtWinner(anchor, group);
	CHECK(group.position.x == 1);
	CHECK(group.radius == 128);
	CHECK(group.emitterRadius == 2);
}

TEST_CASE("A held peak re-reads only its emitter", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	using Color = ConsolidationLight::Vector;
	const std::array colors{ Color{ 2.8f, 2.4f, 1.9f }, Color{ 0.95f, 0.78f, 0.45f } };
	const std::array fades{ 1.0f, 3.3f };
	const std::array<uint64_t, 2> identities{ 0x5703b, 0x5502fd11 };
	const std::array<size_t, 2> members{ 0, 1 };
	const auto read = [&](size_t i) { return std::tuple{ identities[i], colors[i], fades[i] }; };
	PeakEmission peak;
	for (size_t i : members)
		peak.Consider(colors[i], fades[i], i);
	REQUIRE(peak.source == 1);
	CHECK(HoldPeak(peak, identities[0], members, read));
	CHECK(peak.source == 0);
	CHECK(peak.rgb[0] == double(colors[0].x));
	CHECK_FALSE(HoldPeak(peak, 7, members, read));
	CHECK(peak.source == 0);
}

TEST_CASE("Full RT restores the established game-unit defaults", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultRuntimeUnificationRadius == 128);
	CHECK(kDefaultPreparedExclusionRadius == 128);
	CHECK(kFullShadowRadiusMax == 512);
	CHECK(kFullShadowRadiusStep == 4);
}

TEST_CASE("Native light observation interval handles frame wrap", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultLightObservationFrames == 30);
	CHECK(AdaptiveLightObservationInterval(30, 0.0) == 30);
	CHECK(AdaptiveLightObservationInterval(30, 2.0) == 53);
	CHECK(AdaptiveLightObservationInterval(30, 4.0) == 75);
	CHECK(AdaptiveLightObservationInterval(30, 8.0) == 120);
	CHECK(AdaptiveLightObservationInterval(100, 8.0) == 120);
	CHECK(AdaptiveLightObservationInterval(0, 0.0) == 1);
	CHECK_FALSE(NativeLightObservationDue(129, 100, kDefaultLightObservationFrames));
	CHECK(NativeLightObservationDue(130, 100, kDefaultLightObservationFrames));
	CHECK_FALSE(NativeLightObservationDue(107, 100, 8));
	CHECK(NativeLightObservationDue(108, 100, 8));
	CHECK(NativeLightObservationDue(3, UINT32_MAX - 4, 8));
	CHECK_FALSE(NativeLightObservationDue(100, 100, 0));
	CHECK(NativeLightObservationDue(220, 100, UINT32_MAX));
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
	DX12::TaskScheduler scheduler(5, TestClock, kTestClockFrequency);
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

TEST_CASE("A light grid shrinks once a far light has left", "[dx12][clusters]")
{
	using namespace DX12Native::WorldClusters;
	const std::vector<Sphere> room{ { { 0, 0, 0 }, 500 }, { { 3000, 2000, 300 }, 500 } };
	auto withFarLight = room;
	withFarLight.push_back({ { 30000, 0, 0 }, 300 });
	const auto fresh = MakeGrid(room), wide = MakeGrid(withFarLight);
	REQUIRE((fresh && wide));
	CHECK(KeepsGrid(*wide, *wide, withFarLight));
	CHECK(GridCovers(*wide, room));
	CHECK_FALSE(KeepsGrid(*wide, *fresh, room));

	auto slightlyLarger = *fresh;
	slightlyLarger.extent[0] *= 2;
	CHECK(KeepsGrid(slightlyLarger, *fresh, room));
	CHECK_FALSE(KeepsGrid(*fresh, *wide, withFarLight));
}

TEST_CASE("Static bottom levels batch at aligned offsets until the video budget is spent", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kPage = 64ull * 1024ull;
	const auto committed = [](uint64_t bytes, bool) { return (bytes + kPage - 1) / kPage * kPage; };
	const std::vector<BottomRequest> requests{ { 100, 300, kPage }, { 40, 20, kPage }, { 8, 8, kPage } };
	const auto plan = [&](uint64_t a_allowance) {
		BottomBatch batch;
		for (const auto& request : requests)
			if (!batch.Add(request, 256, a_allowance, committed))
				break;
		return batch;
	};

	const auto all = plan(1ull << 30);
	REQUIRE(all.slices.size() == 3);
	CHECK_FALSE(all.overBudget);
	CHECK(all.slices[0].source == 0);
	CHECK(all.slices[1].source == 256);
	CHECK(all.slices[2].source == 512);
	CHECK(all.slices[1].scratch == 512);
	CHECK(all.slices[2].scratch == 768);
	CHECK(all.sourceBytes == 520);
	CHECK(all.scratchBytes == 776);
	CHECK(all.slices[1].result == kPage);
	CHECK(all.slices[2].result == 2 * kPage);
	CHECK(all.resultBytes == 3 * kPage);

	BottomBatch packed;
	for (const auto& request : { BottomRequest{ 100, 300, 1000 }, BottomRequest{ 40, 20, 500 }, BottomRequest{ 8, 8, 64 } })
		CHECK(packed.Add(request, 256, 3 * kPage, committed));
	REQUIRE(packed.slices.size() == 3);
	CHECK(packed.slices[1].result == 1024);
	CHECK(packed.slices[2].result == 1536);
	CHECK(packed.resultBytes == 1600);

	const auto two = plan(4 * kPage);
	CHECK(two.slices.size() == 2);
	CHECK(two.overBudget);
	CHECK(two.sourceBytes == 296);

	const auto none = plan(2 * kPage);
	CHECK(none.slices.empty());
	CHECK(none.overBudget);
}

TEST_CASE("Static bottom-level batches stop at the transient cap but always take their first build", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kMiB = 1ull << 20;
	const auto exact = [](uint64_t bytes, bool) { return bytes; };

	BottomBatch large;
	CHECK(large.Add({ kBottomBatchTransientBytes, 256, 256 }, 256, 1ull << 40, exact));
	CHECK_FALSE(large.Add({ 256, 256, 256 }, 256, 1ull << 40, exact));
	CHECK(large.slices.size() == 1);
	CHECK_FALSE(large.overBudget);

	BottomBatch filled;
	while (filled.Add({ kMiB, kMiB, kMiB }, 256, 1ull << 40, exact)) {}
	CHECK(filled.slices.size() == kBottomBatchTransientBytes / (2 * kMiB));
	CHECK(filled.sourceBytes + filled.scratchBytes == kBottomBatchTransientBytes);
	CHECK_FALSE(filled.overBudget);
}

TEST_CASE("Compacted bottom levels pack at aligned offsets only when they commit fewer pages", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kPage = 64ull * 1024ull;

	const auto packed = PlanCompaction({ 1000, 500, 64 }, 256, 3 * kPage, kPage);
	REQUIRE(packed.offsets.size() == 3);
	CHECK(packed.offsets[1] == 1024);
	CHECK(packed.offsets[2] == 1536);
	CHECK(packed.bytes == 1600);

	CHECK(PlanCompaction({ 1000 }, 256, kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, kPage }, 256, 2 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, 0 }, 256, 8 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({}, 256, kPage, kPage).offsets.empty());
}

TEST_CASE("A drawn shape held at its exact pose is answered by its key", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const auto key = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	CHECK(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20));

	auto moved = pose;
	moved[2] += 0.001f;
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, moved, 12, 20));
	auto negativeZero = pose;
	negativeZero[5] = -0.0f;
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, negativeZero, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1008, 0x2000, pose, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2008, pose, 12, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 13, 20));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 21));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20, 1));
	CHECK_FALSE(key == MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20, 2));
}

TEST_CASE("A held shape is answered only under the scope it was remembered in", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const auto key = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	const HeldGeometryScope scope{ 5, 7, 3, -4, 4096 };

	HeldGeometryCache cache;
	CHECK_FALSE(cache.Holds(key, scope));
	cache.Remember(key, scope);
	CHECK(cache.Holds(key, scope));
	auto moved = pose;
	moved[2] += 0.001f;
	CHECK_FALSE(cache.Holds(MakeHeldGeometryKey(0x1000, 0x2000, moved, 12, 20), scope));

	auto newerEpoch = scope;
	++newerEpoch.epoch;
	CHECK_FALSE(cache.Holds(key, newerEpoch));
	CHECK_FALSE(cache.Holds(key, scope));

	cache.Remember(key, scope);
	for (auto changed : { HeldGeometryScope{ 5, 8, 3, -4, 4096 }, HeldGeometryScope{ 5, 7, 4, -4, 4096 },
			 HeldGeometryScope{ 5, 7, 3, -5, 4096 }, HeldGeometryScope{ 5, 7, 3, -4, 8192 },
			 HeldGeometryScope{ 5, 7, 3, -4, 4096, true } }) {
		CHECK_FALSE(cache.Holds(key, changed));
		cache.Remember(key, scope);
	}
	CHECK(cache.Holds(key, scope));
}

TEST_CASE("A key the held shape cache never saw is never answered as held", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 10.0f, 20.0f, 30.0f, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	HeldGeometryCache cache;
	cache.Remember(MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20), scope);
	for (uint64_t object = 0x2000; object < 0x2000 + 4096 * 16; object += 16)
		REQUIRE_FALSE(cache.Holds(MakeHeldGeometryKey(object, 0x2000, pose, 12, 20), scope));
	CHECK(cache.Holds(MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20), scope));
	cache.Remember(MakeHeldGeometryKey(0, 0x2000, pose, 12, 20), scope);
	CHECK_FALSE(cache.Holds(MakeHeldGeometryKey(0, 0x2000, pose, 12, 20), scope));
}

TEST_CASE("A full set of the held shape cache gives up one slot at a time", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::array<float, 13> pose{ 1.0f, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	std::vector<HeldGeometryKey> sameSet;
	const auto first = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	sameSet.push_back(first);
	for (uint64_t object = 0x1010; sameSet.size() < HeldGeometryCache::kWays + 2; object += 16) {
		const auto key = MakeHeldGeometryKey(object, 0x2000, pose, 12, 20);
		if (HeldGeometryCache::SetOf(key) == HeldGeometryCache::SetOf(first))
			sameSet.push_back(key);
	}

	HeldGeometryCache cache;
	for (size_t n = 0; n < HeldGeometryCache::kWays; ++n)
		cache.Remember(sameSet[n], scope);
	for (size_t n = 0; n < HeldGeometryCache::kWays; ++n)
		CHECK(cache.Holds(sameSet[n], scope));

	cache.Remember(sameSet[HeldGeometryCache::kWays], scope);
	size_t held = 0;
	for (const auto& key : sameSet)
		held += cache.Holds(key, scope) ? 1 : 0;
	CHECK(held == HeldGeometryCache::kWays);
	CHECK(cache.Holds(sameSet[HeldGeometryCache::kWays], scope));
	CHECK_FALSE(cache.Holds(sameSet[HeldGeometryCache::kWays + 1], scope));
	cache.Remember(sameSet[HeldGeometryCache::kWays], scope);
	CHECK(cache.Holds(sameSet[HeldGeometryCache::kWays], scope));
}

TEST_CASE("Alpha baking keeps uniform coverage and isolates mixed coverage", "[dx12][alpha-bake]")
{
	using namespace DX12;
	CHECK(AlphaRangeClass(0.7f, 1.0f, 0.5f, 6u) == 1);
	CHECK(AlphaRangeClass(0.0f, 0.4f, 0.5f, 6u) == -1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 6u) == 0);
	CHECK(AlphaRangeClass(0.5f, 0.5f, 0.5f, 6u) == 1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 0u) == 1);
	CHECK(AlphaRangeClass(0.0f, 1.0f, 0.5f, 7u) == -1);
	CHECK(TaskLaneLimit(TaskLane::AlphaBake, 16u) == 1u);
	CHECK(TaskLaneLimit(TaskLane::SceneDecode, 16u) == 16u);
}

TEST_CASE("A refreshed tile keeps its baked shapes until they are baked again", "[dx12][alpha]")
{
	struct Input
	{
		uint64_t identity;
		int source, transform;
	};
	struct Baked
	{
		uint64_t identity;
		int source, transform;
		bool alphaBaked;
	};
	using Shapes = std::vector<std::shared_ptr<const Baked>>;
	const auto make = [](uint64_t id, int source, int transform, bool baked) {
		return std::make_shared<const Baked>(Baked{ id, source, transform, baked });
	};
	const auto same = make(1, 10, 20, true), moved = make(2, 10, 20, true), gone = make(3, 10, 20, true);
	const auto opaque = make(4, 10, 20, false), switched = make(5, 10, 20, true), fresh = make(6, 10, 20, false);
	const std::vector<Input> inputs{ { 1, 10, 20 }, { 2, 10, 21 }, { 4, 10, 20 }, { 5, 11, 20 }, { 7, 10, 20 } };
	Shapes shapes{ fresh };
	CHECK(DX12::CarryBakedShapes(shapes, Shapes{ nullptr, same, moved, gone, opaque, switched }, inputs) == 1);
	CHECK(shapes == Shapes{ fresh, same });

	const auto rebaked = make(7, 10, 20, true);
	CHECK(DX12::ReplaceBakedShapes(shapes, Shapes{ rebaked }, std::span{ inputs }.last(1)) == 0);
	CHECK(shapes == Shapes{ fresh, same, rebaked });
	const auto again = make(1, 10, 20, true);
	CHECK(DX12::ReplaceBakedShapes(shapes, Shapes{ again }, std::span{ inputs }.first(4)) == 1);
	CHECK(shapes == Shapes{ fresh, rebaked, again });
	CHECK(DX12::ReplaceBakedShapes(shapes, {}, std::span{ inputs }.first(1)) == 1);
	CHECK(shapes == Shapes{ fresh, rebaked });
}

TEST_CASE("Alpha baking decodes no more texture than it resolves", "[dx12][resources]")
{
	using DX12::AlphaBakeMip;
	CHECK(AlphaBakeMip(1024, 1024, 11) == 0);
	CHECK(AlphaBakeMip(512, 256, 10) == 0);
	CHECK(AlphaBakeMip(4096, 4096, 13) == 2);
	CHECK(AlphaBakeMip(256, 4096, 13) == 2);
	CHECK(AlphaBakeMip(4096, 4096, 1) == 0);
	CHECK(AlphaBakeMip(4096, 4096, 2) == 1);
}

TEST_CASE("Illumination shares moving receivers and casters without admitting rejected parts", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	constexpr uint32_t solid = kDynamicReceiver | kDynamicCaster;
	CHECK(DynamicGeometryMask({ true, false }, true) == solid);
	CHECK(DynamicGeometryMask({ false, true }, true) == solid);
	CHECK(DynamicGeometryMask({ false, false, GeometryRejection::None, true }, true) == solid);
	CHECK(DynamicGeometryMask({ false, false, GeometryRejection::Blended }, true) == 0u);
	// Moving glass as a solid would replace its tint with a black shadow.
	CHECK(DynamicGeometryMask({ false, false, GeometryRejection::None, true, true }, true) == kTranslucentCaster);
	CHECK(DynamicGeometryMask({ true, false }, false) == kDynamicReceiver);
	CHECK(DynamicGeometryMask({ false, true }, false) == kDynamicCaster);
	CHECK(DynamicGeometryMask({ false, false, GeometryRejection::None, true }, false) == 0u);
}

TEST_CASE("Character placement and ray roles survive single and combined actor publication", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	CHECK_FALSE(NeedsCombinedActors(false, true, kMovingGeometry, false));
	CHECK(NeedsCombinedActors(false, true, kMovingGeometry, true));
	CHECK(NeedsCombinedActors(true, true, kMovingGeometry, false));
	CHECK_FALSE(NeedsCombinedActors(true, false, kMovingGeometry, false));
	CHECK(NeedsCombinedActors(false, true, kDynamicReceiver, false));
	CHECK(NeedsCombinedActors(true, false, kDynamicCaster, false));
	CHECK_FALSE(NeedsCombinedActors(false, false, kDynamicReceiver, false));
	CHECK_FALSE(NeedsCombinedActors(true, true, 0u, true));
}

TEST_CASE("Only rejected illumination captures preserve the previous character pose", "[dx12][runtime-task]")
{
	using DX12Native::ClearActorPose;
	CHECK_FALSE(ClearActorPose(true, true, 1u));
	CHECK(ClearActorPose(true, true, 0u));
	CHECK(ClearActorPose(false, true, 1u));
	CHECK_FALSE(ClearActorPose(true, false, 0u));
}

TEST_CASE("Placed mover discovery resumes after staging limits and tile replacement", "[dx12][runtime-task]")
{
	struct Tile
	{
		const std::vector<int>* placedMovers;
	};
	const std::vector<int> a{ 1, 2 }, b{ 3, 4, 5 };
	const Tile first{ &a }, empty{}, second{ &b };
	std::array<const Tile*, 4> tiles{ &first, nullptr, &empty, &second };
	std::vector<int> seen;
	size_t cursor = 0;
	auto collect = [&](int id) {
		seen.push_back(id);
		return id != 3;
	};
	DX12Native::VisitPlacedMovers(tiles, cursor, 2, collect);
	CHECK(seen == std::vector{ 1, 2 });
	DX12Native::VisitPlacedMovers(tiles, cursor, 4, collect);
	CHECK(seen == std::vector{ 1, 2, 3 });
	DX12Native::VisitPlacedMovers(tiles, cursor, 4, collect);
	CHECK(seen == std::vector{ 1, 2, 3, 4, 5 });
	CHECK(cursor == 0);
	DX12Native::VisitPlacedMovers(tiles, cursor, 4, collect);
	tiles.back() = nullptr;
	DX12Native::VisitPlacedMovers(tiles, cursor, 4, collect);
	CHECK(cursor == 0);
}

TEST_CASE("Character vertices move in place unless their validity could change", "[dx12][runtime-task]")
{
	using Positions = std::vector<std::array<float, 3>>;
	struct Vertex
	{
		std::array<float, 3> position;
		uint32_t bone;
	};
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const Positions rest{ { 1, 2, 3 }, { 4, 5, 6 } }, moved{ { 1, 2, 4 }, { 7, 5, 6 } };
	const std::vector<Vertex> decoded{ { rest[0], 8 }, { rest[1], 9 } };
	auto current = rest, next = moved;
	auto vertices = decoded;
	CHECK(DX12Native::MoveCharacterVertices(current, next, vertices));
	CHECK(current == moved);
	CHECK(vertices[0].position == moved[0]);
	CHECK(vertices[1].position == moved[1]);
	CHECK(vertices[1].bone == 9);

	const auto refuses = [&](Positions before, Positions after) {
		auto kept = decoded;
		const bool accepted = DX12Native::MoveCharacterVertices(before, after, kept);
		return !accepted && kept[0].position == decoded[0].position && kept[1].position == decoded[1].position;
	};
	CHECK(refuses(rest, { { 1, 2, 4 }, { nan, 5, 6 } }));
	CHECK(refuses({ { nan, 2, 3 }, { 4, 5, 6 } }, moved));
	CHECK(refuses(rest, { { 1, 2, 4 } }));
}

TEST_CASE("Small buffers share heap pages and large ones get their own", "[dx12][runtime-task]")
{
	using Cursor = DX12Native::HeapPageCursor;
	Cursor cursor;
	const auto first = cursor.Place(1);
	CHECK(first.offset == 0);
	CHECK(first.bytes == Cursor::kAlignment);
	CHECK(first.newPageBytes == Cursor::kPageBytes);
	CHECK(cursor.Commit(first));

	const auto second = cursor.Place(Cursor::kAlignment + 1);
	CHECK(second.offset == Cursor::kAlignment);
	CHECK(second.bytes == 2 * Cursor::kAlignment);
	CHECK(second.newPageBytes == 0);
	CHECK(cursor.Place(1).offset == second.offset);
	CHECK_FALSE(cursor.Commit(second));

	const auto large = cursor.Place(Cursor::kPageBytes + 1);
	CHECK(large.offset == 0);
	CHECK(large.newPageBytes == Cursor::kPageBytes + Cursor::kAlignment);
	CHECK_FALSE(cursor.Commit(large));
	CHECK(cursor.Place(1).offset == 3 * Cursor::kAlignment);

	const auto rest = cursor.Place(Cursor::kPageBytes - 3 * Cursor::kAlignment);
	CHECK(rest.newPageBytes == 0);
	CHECK_FALSE(cursor.Commit(rest));
	const auto next = cursor.Place(1);
	CHECK(next.offset == 0);
	CHECK(next.newPageBytes == Cursor::kPageBytes);
	CHECK(cursor.Commit(next));
	CHECK(cursor.Place(1).offset == Cursor::kAlignment);
	CHECK(cursor.Place(std::numeric_limits<uint64_t>::max()).newPageBytes > Cursor::kPageBytes);
}

TEST_CASE("Characters are captured from the nearest one on", "[dx12][runtime-task]")
{
	struct Entry
	{
		int id;
		float distance;
	};
	const auto ids = [](const std::vector<Entry>& entries) {
		std::vector<int> result;
		for (const auto& entry : entries)
			result.push_back(entry.id);
		return result;
	};
	std::vector<Entry> entries{ { 1, 900.0f }, { 2, std::numeric_limits<float>::quiet_NaN() }, { 3, 4.0f }, { 4, 25.0f }, { 5, 4.0f } };
	auto all = entries;
	DX12Native::KeepNearest(all, 24);
	CHECK(ids(all) == std::vector{ 3, 5, 4, 1, 2 });
	DX12Native::KeepNearest(entries, 3);
	CHECK(ids(entries) == std::vector{ 3, 5, 4 });
	std::vector<Entry> none;
	DX12Native::KeepNearest(none, 3);
	CHECK(none.empty());
}

TEST_CASE("Illumination alpha tiles preserve the four cutoff bytes per word", "[dx12][runtime-task]")
{
	DX12::IlluminationTexture tile;
	tile.pixels = { 0x00ffffffu, 0x7fffffffu, 0x80abcdefu, 0xffabcdefu, 0xf0000012u };
	tile.pixels.back() = 0x12345678u;
	CHECK(tile.AlphaWord(0) == 0xff807f00u);
	CHECK(tile.AlphaWord(1) == 0x000000f0u);
	CHECK(tile.AlphaWord(tile.pixels.size() / sizeof(uint32_t) - 1) == 0x12000000u);
}

TEST_CASE("Native geometry source and ray purpose masks are disjoint", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	CHECK((kStaticReceivers & kAllCasters) == 0u);
	CHECK(kIlluminationGeometry == (kStaticReceivers | kStaticCasters | kIlluminationReceiver));
	CHECK(kMovingGeometry == (kDynamicReceiver | kDynamicCaster));
	CHECK((kIlluminationGeometry & kMovingGeometry) == 0u);
	CHECK((kIlluminationReceiver & kAllCasters) == 0u);
	CHECK((kPreparedReceiver & kRuntimeReceiver) == 0u);
	CHECK((kPreparedCaster & kRuntimeCaster) == 0u);
	CHECK((kDynamicReceiver & (kStaticReceivers | kAllCasters)) == 0u);
	CHECK((kDynamicCaster & kStaticCasters) == 0u);
	CHECK(((kPreparedReceiver | kPreparedCaster) & kRuntimeReceiver) == 0u);
	CHECK(((kRuntimeReceiver | kRuntimeCaster) & kPreparedCaster) == 0u);
	CHECK((kRuntimeReceiver & kStaticCasters) == 0u);
	CHECK((kRuntimeCaster & kStaticReceivers) == 0u);
}

TEST_CASE("Native shadow profiles share admission and exact proximity", "[dx12][shadow]")
{
	using namespace DX12Native;
	const auto normal = ExecutionPolicy(false), overdrive = ExecutionPolicy(true);
	CHECK(normal.reach == 1.0f);
	CHECK(overdrive.reach == 1.2f);
	CHECK(StaticShadowReach(false) == normal.reach);
	CHECK(StaticShadowReach(true) == overdrive.reach);
	CHECK(normal.Admit(true, true, false));
	CHECK(normal.Admit(true, false, true));
	CHECK_FALSE(normal.Admit(false, true, true));
	CHECK_FALSE(normal.Admit(true, false, false));
	CHECK(overdrive.Admit(false, true, false));
	CHECK(overdrive.Admit(false, false, true));
	CHECK_FALSE(overdrive.Admit(true, false, false));
	for (const auto policy : { normal, overdrive }) {
		CHECK(ProximityShadowEligible(99.0 * 99.0, 100.0, policy));
		CHECK(ProximityShadowEligible(100.0 * 100.0, 100.0, policy));
		CHECK_FALSE(ProximityShadowEligible(101.0 * 101.0, 100.0, policy));
		CHECK_FALSE(ProximityShadowEligible(0.0, 0.0, policy));
	}
	CHECK(ShadowInfluenceIntersectsTile(-50.0, 100.0, 50.0, 0.0, 0.0, 4096.0));
	CHECK_FALSE(ShadowInfluenceIntersectsTile(-51.0, 100.0, 50.0, 0.0, 0.0, 4096.0));
	CHECK(ShadowInfluenceIntersectsTile(-100.0, -100.0, 1.0, -1.0, -1.0, 4096.0));
}

TEST_CASE("Engine phase requests coalesce and stay with their owning phase", "[dx12][runtime-task]")
{
	using namespace DX12;
	EngineRequestQueue<2> queue;
	EngineRequest first{ { .owner = 1, .revision = 7, .scope = 42 }, 1, 200 };
	EngineRequest other{ { .owner = 2, .phase = EnginePhase::Render }, 2, 100 };
	REQUIRE(queue.Request(first));
	first.priority = 4;
	first.deadline = 50;
	REQUIRE(queue.Request(first));
	REQUIRE(queue.Request(other));
	CHECK_FALSE(queue.Request({ { .owner = 3 } }));
	CHECK_FALSE(queue.Take(1, EnginePhase::Render));
	auto taken = queue.Take(1, EnginePhase::Game);
	REQUIRE(taken);
	CHECK(taken->key.revision == 7);
	CHECK(taken->priority == 4);
	CHECK(taken->deadline == 50);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game));
	REQUIRE(queue.Take(2, EnginePhase::Render));
	const auto stats = queue.Snapshot();
	CHECK(stats.pending == 0);
	CHECK(stats.submitted == 2);
	CHECK(stats.coalesced == 1);
	CHECK(stats.rejected == 1);
	CHECK(stats.consumed == 2);
}

TEST_CASE("Character topology reuse requires identical partition bytes", "[dx12][runtime-task]")
{
	using namespace DX12Native;
	const std::vector<bool> valid{ true, true, true, false };
	const std::array<uint16_t, 12> source{ 0, 1, 2, 0, 0, 2, 0, 1, 3, 0, 1, 5 };
	const auto validated = ValidateCharacterTriangles(source, valid);
	CHECK(validated == std::vector<uint16_t>{ 0, 1, 2 });
	CharacterPartitionCache cache{ std::vector<uint16_t>(source.begin(), source.end()), validated };
	CHECK(cache.Matches(source));
	auto changed = source;
	changed[0] = 2;
	CHECK_FALSE(cache.Matches(changed));
	CHECK_FALSE(cache.Matches(std::span<const uint16_t>(source).first(3)));
	CHECK(ValidateCharacterTriangles(source, std::vector<bool>{ true, true, false, false }).empty());
}

TEST_CASE("Interior capture watches only relevant lifecycle events after enumeration", "[dx12][runtime-task]")
{
	using namespace DX12;
	const std::array<uint32_t, 3> references{ 12, 14, 17 };
	CHECK(CaptureAffected({}, 14));
	CHECK_FALSE(CaptureAffected({}, 0));
	CHECK(CaptureAffected(references, 14));
	CHECK_FALSE(CaptureAffected(references, 15));
	CHECK(EngineCaptureBudget(4000.0, 0.5, false) == 4000.0);
	CHECK(EngineCaptureBudget(4000.0, 0.95, false) == 2000.0);
	CHECK(EngineCaptureBudget(2000.0, 0.5, true) == 1000.0);
}

TEST_CASE("Engine phase consumers cannot steal another operation", "[dx12][runtime-task]")
{
	using namespace DX12;
	EngineRequestQueue<4> queue;
	REQUIRE(queue.Request({ { .owner = 1, .operation = EngineOperation::RetireSceneModels }, 8 }));
	REQUIRE(queue.Request({ { .owner = 1, .operation = EngineOperation::PublishPreparedScene }, 1 }));
	REQUIRE(queue.Request({ { .owner = 2, .operation = EngineOperation::PublishPreparedScene }, 10 }));
	CHECK_FALSE(queue.Take(1, EnginePhase::Render, EngineOperation::PublishPreparedScene));
	auto publication = queue.Take(1, EnginePhase::Game, EngineOperation::PublishPreparedScene);
	REQUIRE(publication);
	CHECK(publication->key.operation == EngineOperation::PublishPreparedScene);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game, EngineOperation::PublishPreparedScene));
	queue.CancelOwner(1);
	CHECK_FALSE(queue.Take(1, EnginePhase::Game));
	REQUIRE(queue.Take(2, EnginePhase::Game, EngineOperation::PublishPreparedScene));
	CHECK(queue.Snapshot().pending == 0);
	CHECK(queue.Snapshot().canceled == 1);
}

TEST_CASE("Lights over the capacity keep the nearest", "[dx12][runtime-task]")
{
	using DX12::LightsBeyondCapacity;
	const std::vector<std::pair<double, size_t>> lights{ { 900.0, 0 }, { 0.0, 1 }, { 50.0, 2 }, { 50.0, 3 }, { -1.0, 4 }, { 4000.0, 5 } };
	CHECK(LightsBeyondCapacity(lights, 6).empty());
	CHECK(LightsBeyondCapacity(lights, 5) == std::vector<size_t>{ 5 });
	auto beyond = LightsBeyondCapacity(lights, 3);
	std::ranges::sort(beyond);
	CHECK(beyond == std::vector<size_t>{ 0, 3, 5 });
	CHECK(LightsBeyondCapacity(lights, 0).size() == 6);
}

TEST_CASE("Pre-FG governor degrades light work before non-character rigid updates", "[dx12][runtime-task]")
{
	using namespace DX12;
	FrameRateController controller;
	for (unsigned i = 0; i < 2; ++i)
		controller.Sample(25.0, 60);
	CHECK(controller.requestedStage == 0);
	controller.Sample(25.0, 60);
	CHECK(controller.requestedStage == 1);
	CHECK(controller.applied > 0.0);
	CHECK(controller.applied < 1.0);
	for (unsigned i = 0; i < 100; ++i)
		controller.Sample(25.0, 60);
	CHECK(controller.stage == kMaximumWorkloadStage);
	CHECK(controller.applied == double(kMaximumWorkloadStage));
	CHECK(AppliedLightExclusionCount(1.5, 100) == 13);
	CHECK(AppliedLightExclusionCount(0, 100) == 0);
	CHECK(AppliedLightExclusionCount(1, 100) == 0);
	CHECK(AppliedLightExclusionCount(2, 100) == 25);
	CHECK(AppliedLightExclusionCount(3, 100) == 50);
	CHECK(AppliedLightExclusionCount(4, 100) == 75);
	CHECK(AppliedLightExclusionCount(5, 100) == 100);
	CHECK(AppliedLightExclusionCount(8, 100) == 100);
	CHECK(AppliedLightExclusionCount(2, 1) == 1);
	CHECK(AppliedLightExclusionCount(5, 0) == 0);
	CHECK(kCharacterUpdateInterval == 1u);
	STATIC_REQUIRE(kMaximumCharacterPoseAge > kCharacterUpdateInterval);
	CHECK(MoverUpdateInterval(5, 4096.0f * 4096.0f) == 1);
	CHECK(MoverUpdateInterval(6, 4096.0f * 4096.0f) == 2);
	CHECK(MoverUpdateInterval(8, 4096.0f * 4096.0f) == 8);
	CHECK(MoverUpdateInterval(8, 100.0f) == 1);
	CHECK(LightInfluenceDistance(5000, 0, 0, 4000) == 1000);
	CHECK(LightInfluenceDistance(5000, 0, 0, 1000) == 4000);
	CHECK(LightInfluenceDistance(5000, 0, 0, 6000) == 0);
	CHECK(LightInfluenceDistance(5000, 0, 0, -1) == 0);
	for (unsigned i = 0; i < 80; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.stage == 8);
	for (unsigned i = 0; i < 400; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.stage < 8);
	CHECK(controller.stage > 0);
}

TEST_CASE("Pre-FG governor rejects repeated frame markers and preserves pressure across discontinuities", "[dx12][runtime-task]")
{
	DX12::AdaptiveWorkloadBudget budget;
	for (uint32_t frame = 0; frame < 24; ++frame) {
		budget.ObserveFrame(frame, int64_t(frame) * 25, 1000);
		budget.ObserveFrame(frame, int64_t(frame) * 25 + 10, 1000);
	}
	CHECK(budget.Snapshot().fps == 40.0);
	const auto stage = budget.Stage();
	const auto pressure = budget.AppliedPressure();
	CHECK(stage > 0);
	budget.ObserveFrame(50, 1250, 1000);
	CHECK(budget.Stage() == stage);
	CHECK(budget.AppliedPressure() == pressure);
	budget.ObserveFrame(51, 2000, 1000);
	CHECK(budget.Stage() == stage);
	budget.PauseTiming();
	CHECK(budget.AppliedPressure() == pressure);
	budget.Configure({ false, 60 });
	CHECK(budget.Stage() == 0);
	CHECK(DX12::UpdateDue(9, 0, 8, 1));
	CHECK_FALSE(DX12::UpdateDue(3, 0, 8, 2));
	CHECK(DX12::UpdateDue(8, 0, 8, 7));
}

TEST_CASE("Engine work admission shares the pre-FG hierarchy without delaying required work", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 0, 5000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 1, 5000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 3, 5000.0, false) == 4);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 6, 5000.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 4, 3000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 7, 3000.0, false) == 4);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 5, 5000.0, true) == 8);
	CHECK(EngineWorkInterval(EngineWork::LiveLight, 8, 1000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::PreparedLight, 3, 3000.0, true) == 4);
	CHECK(EngineWorkInterval(EngineWork::RigidRefresh, 5, 5000.0, true) == 1);
	CHECK(EngineWorkInterval(EngineWork::RigidRefresh, 6, 5000.0, false) == 2);
	CHECK(EngineWorkInterval(EngineWork::RenderObservation, 8, 5000.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PredictiveCapture, 5, 0.0, false) == 8);
	CHECK(EngineWorkInterval(EngineWork::PredictiveCapture, 1, 0.0, false) == 1);
	AdaptiveWorkloadBudget budget;
	for (uint32_t frame = 0; frame < 100; ++frame)
		budget.ObserveFrame(frame, int64_t(frame) * 25, 1000);
	REQUIRE(budget.Stage() == 8);
	CHECK_FALSE(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 3, 2, 5000.0, true, false));
	CHECK(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 3, 2, 5000.0, true, true));
	CHECK(budget.AdmitEngineWork(EngineWork::LiveLight, 0, 10, 2, 5000.0, true, false));
	const auto counters = budget.Snapshot().engineWork[static_cast<size_t>(EngineWork::LiveLight)];
	CHECK(counters.admitted == 2);
	CHECK(counters.skipped == 1);
	const auto epoch = budget.ObservationEpoch();
	budget.InvalidateObservations();
	CHECK(budget.ObservationEpoch() != epoch);
}

TEST_CASE("Time-based workload governor ignores isolated hitches and paces recovery", "[dx12][runtime-task]")
{
	using namespace DX12;
	FrameRateController controller;
	for (unsigned i = 0; i < 120; ++i)
		controller.Sample(1000.0 / 60.0, 60);
	controller.Sample(200.0, 60);
	for (unsigned i = 0; i < 30; ++i)
		controller.Sample(1000.0 / 60.0, 60);
	CHECK(controller.requestedStage == 0);
	for (unsigned i = 0; i < 100; ++i)
		controller.Sample(25.0, 60);
	const auto pressure = controller.applied;
	controller.ResetTiming();
	CHECK(controller.applied == pressure);
	for (unsigned i = 0; i < 149; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.requestedStage == kMaximumWorkloadStage);
	controller.Sample(10.0, 60);
	CHECK(controller.requestedStage == kMaximumWorkloadStage - 1);
	CHECK(controller.applied > double(controller.requestedStage));
}

TEST_CASE("Workload governor retries less often when restoring lights overloads the frame again", "[dx12][runtime-task]")
{
	using namespace DX12;
	constexpr size_t kLights = 200;
	FrameRateController controller;
	const auto switches = [&](double milliseconds) {
		unsigned count = 0;
		int direction = 0;
		for (double elapsed = 0; elapsed < milliseconds;) {
			const auto before = AppliedLightExclusionCount(controller.applied, kLights);
			const double frame = 15.0 + 6.0 * double(kLights - before) / double(kLights);
			controller.Sample(frame, 60);
			elapsed += frame;
			const auto after = AppliedLightExclusionCount(controller.applied, kLights);
			const int change = int(after > before) - int(after < before);
			count += change && change != direction;
			direction = change ? change : direction;
		}
		return count;
	};
	(void)switches(60000.0);
	CHECK(switches(60000.0) <= 5);
	CHECK(controller.stage > 0);
	for (unsigned i = 0; i < 4000; ++i)
		controller.Sample(10.0, 60);
	CHECK(controller.stage == 0);
	CHECK(controller.recoveryWaitMs == FrameRateController::kRecoveryMs);
}

TEST_CASE("Workload governor recovers on displays just below the target rate", "[dx12][runtime-task]")
{
	using namespace DX12;
	const auto stageAfterPacing = [](double pacedMs, double jitterMs) {
		FrameRateController controller;
		for (unsigned i = 0; i < 100; ++i)
			controller.Sample(25.0, 60);
		REQUIRE(controller.stage == kMaximumWorkloadStage);
		for (unsigned i = 0; i < 1200; ++i)
			controller.Sample(pacedMs + (i % 2 ? jitterMs : -jitterMs), 60);
		return controller.stage;
	};
	CHECK(stageAfterPacing(1000.0 / 59.94, 0.0) == 0);
	CHECK(stageAfterPacing(1000.0 / 59.94, 0.5) == 0);
	CHECK(stageAfterPacing(1000.0 / 58.0, 0.0) == kMaximumWorkloadStage);
}

TEST_CASE("Background concurrency restores one worker at a time", "[dx12][runtime-task]")
{
	using namespace DX12;
	BackgroundConcurrency budget{ 7 };
	budget.Update(2, 100, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(7, 200, 1000, false);
	budget.Update(7, 699, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(7, 700, 1000, false);
	CHECK(budget.limit == 3);
	budget.Update(7, 1200, 1000, false);
	CHECK(budget.limit == 4);
	budget.Update(2, 1300, 1000, false);
	CHECK(budget.limit == 2);
	budget.Update(8, 1400, 1000, true);
	CHECK(budget.limit == 8);
}

TEST_CASE("Shared particle math preserves LOD and grouping boundaries", "[dx12][lighting]")
{
	using namespace ParticleLighting;
	CHECK(ParticleLod(10.0f, 20.0f, 40.0f) == 1.0f);
	CHECK(ParticleLod(30.0f, 20.0f, 40.0f) == 0.5f);
	CHECK(ParticleLod(40.0f, 20.0f, 40.0f) == 0.0f);
	CHECK(ParticleLod(100.0f, 20.0f, 20.0f) == 1.0f);
	CHECK(ParticleLod(100.0f, 20.0f, 0.0f) == 1.0f);
	CHECK_FALSE(SplitParticleGroup(2.0f, 3.0f, 5.0f, true));
	CHECK(SplitParticleGroup(2.0f, 4.0f, 5.0f, true));
	CHECK(SplitParticleGroup(0.0f, 0.0f, 5.0f, false));
	CHECK(WithinParticleDistance(100.0f, 10.0f));
	CHECK_FALSE(WithinParticleDistance(101.0f, 10.0f));
	CHECK(WithinParticleDistance(10000.0f, 0.0f));
}

TEST_CASE("Prepared ownership ignores noncanonical duplicate identities", "[dx12][geometry]")
{
	struct Shape
	{
		uint64_t identity;
		int value;
	};
	struct Tile
	{
		std::vector<std::shared_ptr<const Shape>> shapes;
		int metadata = 0;
	};
	const auto first = std::make_shared<const Shape>(Shape{ 1, 10 });
	const auto duplicate = std::make_shared<const Shape>(Shape{ 1, 20 });
	const auto anonymous = std::make_shared<const Shape>(Shape{ 0, 30 });
	const auto a = std::make_shared<Tile>(Tile{ { first } });
	const auto b = std::make_shared<Tile>(Tile{ { duplicate, anonymous } });
	const std::array tiles{ a, b };
	const auto equivalent = [](const Shape& x, const Shape& y) { return x.value == y.value; };
	CHECK(DX12::CanonicalPreparedMatch(tiles, *first, equivalent));
	CHECK_FALSE(DX12::CanonicalPreparedMatch(tiles, *duplicate, equivalent));
	CHECK(DX12::CanonicalPreparedMatch(tiles, *anonymous, equivalent));
	auto metadataOnly = tiles;
	metadataOnly[0] = std::make_shared<Tile>(*a);
	metadataOnly[0]->metadata = 1;
	CHECK(DX12::SamePreparedShapes(tiles, metadataOnly));
	metadataOnly[0]->shapes = { duplicate };
	CHECK_FALSE(DX12::SamePreparedShapes(tiles, metadataOnly));
}

TEST_CASE("The prepared index finds the covering shape and tells when it is gone", "[dx12][geometry]")
{
	struct Shape
	{
		uint64_t identity;
		int topology;
		float value;
	};
	struct Tile
	{
		std::vector<std::shared_ptr<const Shape>> shapes;
	};
	struct TopologyKey
	{
		using Hash = std::hash<int>;
		int operator()(const Shape& shape) const { return shape.topology; }
	};
	struct Equivalent
	{
		bool operator()(const Shape& a, const Shape& b) const { return DX12::EquivalentGeometryComponent(a.value, b.value); }
	};
	using Tiles = std::array<std::shared_ptr<const Tile>, 3>;
	using Index = DX12::PreparedShapeIndex<Tiles, TopologyKey, Equivalent>;
	const auto kept = std::make_shared<const Shape>(Shape{ 1, 7, 10.0f });
	const auto duplicate = std::make_shared<const Shape>(Shape{ 1, 7, 20.0f });
	const auto anonymous = std::make_shared<const Shape>(Shape{ 0, 7, 30.0f });
	const auto otherTopology = std::make_shared<const Shape>(Shape{ 2, 8, 40.0f });
	const Tiles tiles{ std::make_shared<const Tile>(Tile{ { kept, nullptr } }), nullptr,
		std::make_shared<const Tile>(Tile{ { duplicate, anonymous, otherTopology } }) };
	const Index index(tiles);

	// Same topology and values within the tolerance: the prepared shape itself comes back.
	CHECK(index.Find({ 9, 7, 10.005f }) == std::optional(kept));
	CHECK(index.Find({ 9, 7, 30.0f }) == std::optional(anonymous));
	// Another value, another topology, or a later copy of an identity already indexed covers nothing.
	CHECK(index.Find({ 9, 7, 11.0f }) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK(index.Find({ 9, 8, 10.0f }) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK(index.Find(*duplicate) == std::optional(std::shared_ptr<const Shape>{}));

	// The next revision: a cover still resident holds, one whose tile went does not, and neither does a null or a fresh equal copy.
	const Tiles next{ tiles[0], nullptr, nullptr };
	const Index later(next);
	CHECK(later.Holds(kept.get()));
	CHECK_FALSE(later.Holds(anonymous.get()));
	CHECK_FALSE(later.Holds(nullptr));
	const Shape copy = *kept;
	CHECK_FALSE(later.Holds(&copy));
	// No tiles: nothing is found and nothing holds.
	const Index empty(Tiles{});
	CHECK(empty.Find(*kept) == std::optional(std::shared_ptr<const Shape>{}));
	CHECK_FALSE(empty.Holds(kept.get()));
}

TEST_CASE("Geometry equivalence rejects nonfinite components", "[dx12][geometry]")
{
	using DX12::EquivalentGeometryComponent;
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	CHECK(EquivalentGeometryComponent(0.0f, 0.01f));
	CHECK_FALSE(EquivalentGeometryComponent(0.0f, 0.011f));
	CHECK_FALSE(EquivalentGeometryComponent(nan, 0.0f));
	CHECK_FALSE(EquivalentGeometryComponent(0.0f, nan));
	CHECK_FALSE(EquivalentGeometryComponent(inf, inf));
}

TEST_CASE("Particle publication rejects invalid emission and geometry", "[dx12][lighting]")
{
	using ParticleLighting::FinalizeParticleFade;
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	float fade = 1.0f;
	CHECK(FinalizeParticleFade(31.0f, 1.0f, 0.0f, 20.0f, 40.0f, 1.0f, 1.0f, 1.0f, fade));
	CHECK(fade == 0.5f);
	CHECK_FALSE(FinalizeParticleFade(1.0f, 1.0f, 0.0f, 0.0f, 0.0f, nan, 1.0f, 1.0f, fade));
	CHECK_FALSE(FinalizeParticleFade(inf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, fade));
	fade = nan;
	CHECK_FALSE(FinalizeParticleFade(1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, fade));
}

TEST_CASE("Prepared coverage holds expire without dropping runtime geometry holds", "[dx12][geometry]")
{
	using namespace DX12Native;
	const HeldGeometryScope scope{ 1, 1, 0, 0, 4096 };
	const std::array<float, 13> pose{};
	const auto runtime = MakeHeldGeometryKey(0x1000, 0x2000, pose, 12, 20);
	const auto prepared = MakeHeldGeometryKey(0x3000, 0x2000, pose, 12, 20);
	HeldGeometryCache cache;
	cache.Remember(runtime, scope);
	cache.Remember(prepared, scope, 5);
	CHECK(cache.Holds(prepared, scope, 5));
	CHECK_FALSE(cache.Holds(prepared, scope, 6));
	CHECK(cache.Holds(runtime, scope, 6));
	cache.Remember(prepared, scope, 6);
	CHECK(cache.Holds(prepared, scope, 6));
	auto changed = scope;
	++changed.epoch;
	CHECK_FALSE(cache.Holds(runtime, changed, 6));
	CHECK_FALSE(cache.Holds(prepared, changed, 6));
}

TEST_CASE("Native scheduling metadata preserves critical lane policy", "[dx12][runtime-task]")
{
	using namespace DX12;
	CHECK(kTaskLanePolicies[static_cast<size_t>(TaskLane::SurfaceVisibility)].deadlineUs == 500);
	CHECK(kTaskLanePolicies[static_cast<size_t>(TaskLane::CharacterPrepare)].priority == WorkerPriority::Deadline);
	CHECK_FALSE(IsBackgroundTask(TaskLane::CharacterPrepare));
	CHECK(TaskLaneLimit(TaskLane::CharacterPrepare, 8) == 1);
	CHECK(IsBackgroundTask(TaskLane::RuntimeGeometry));
	CHECK(TaskLaneLimit(TaskLane::RuntimeGeometry, 8) == 8);
}

TEST_CASE("LitLodDimmer lights a zeroed shadow light and keeps every fade", "[dx12]")
{
	const auto shadow = [] { return true; };
	const auto plain = [] { return false; };
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, false, shadow) == 1.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(1.0f, false, shadow) == 1.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, false, shadow) == 0.25f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, false, plain) == 0.0f);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, false, plain) == 0.25f);

	int asked = 0;
	const auto counted = [&asked] { return ++asked > 0; };
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.25f, false, counted) == 0.25f);
	REQUIRE(asked == 0);
	REQUIRE(NativeLLF::Policy::LitLodDimmer(0.0f, false, counted) == 1.0f);
	REQUIRE(asked == 1);
}

TEST_CASE("Traced lamps shine before their first time in view and keep every distance fade", "[dx12]")
{
	const auto plain = [] { return false; };
	CHECK(NativeLLF::Policy::LitLodDimmer(0.0f, true, plain) == 1.0f);
	CHECK(NativeLLF::Policy::LitLodDimmer(0.25f, true, plain) == 0.25f);
	CHECK(NativeLLF::Policy::LitLodDimmer(1.0f, true, plain) == 1.0f);
}

TEST_CASE("Static flicker holds emission and reach but leaves the current position and eligibility alone", "[dx12][shadow]")
{
	struct Light
	{
		struct Vec
		{
			float x, y, z;
		};
		Vec color, position;
		float fade, radius, emitterRadius;
		bool eligible;
	};
	const Light held{ { 1, 0.5f, 0.25f }, { 1, 2, 3 }, 0.8f, 100, 4, true };
	Light live{ { 0.5f, 0.25f, 0.1f }, { 5, 6, 7 }, 0.4f, 50, 2, false };
	DX12Native::FullShadowDetail::HoldFlickerEmission(live, held, 0.5f);
	CHECK(live.color.x == held.color.x);
	CHECK(live.color.y == held.color.y);
	CHECK(live.color.z == held.color.z);
	CHECK(live.fade == held.fade * 0.5f);
	CHECK(live.radius == held.radius);
	CHECK(live.emitterRadius == held.emitterRadius);
	CHECK(live.position.x == 5);
	CHECK_FALSE(live.eligible);
}

TEST_CASE("A fire first seen far away reaches its full brightness and then stops flickering", "[dx12][shadow]")
{
	using namespace DX12Native::FullShadowDetail;
	struct Light
	{
		struct Vec
		{
			float x, y, z;
		};
		Vec color, position;
		float fade, radius, emitterRadius;
	};
	const auto observe = [](float flicker, float dimmer) { return Light{ { 1, 0.6f, 0.3f }, {}, 2.0f * flicker * dimmer, 300, 4 }; };
	const auto strength = [](const Light& light) { return PeakEmission{}.Consider(light); };
	float dimmer = 0.02f;
	auto steady = observe(0.8f, 1.0f);
	uint32_t changes = 0;
	for (uint32_t frame = 0; frame < 400; ++frame) {
		dimmer = std::min(1.0f, dimmer + 0.01f);
		const float flicker = 0.8f + 0.2f * std::abs(std::sin(float(frame) * 0.37f));
		auto light = observe(flicker, dimmer);
		const double seen = strength(light);
		if (CoversFlicker(steady, dimmer, seen)) {
			HoldFlickerEmission(light, steady, dimmer);
		} else {
			steady = light;
			steady.fade /= dimmer;
			++changes;
		}
		CHECK(strength(light) * kFlickerRise >= seen);
	}
	CHECK(steady.fade > 1.95f);
	CHECK(steady.fade < 2.01f);
	CHECK(changes < 12);
	CHECK(CoversFlicker(steady, 0.1f, strength(observe(1.0f, 0.1f))));
	CHECK_FALSE(CoversFlicker(steady, 0.1f, strength(observe(1.0f, 0.2f))));
}

TEST_CASE("An open menu does not age out the objects it hides", "[dx12][geometry]")
{
	using DX12Native::ResumeObservation;
	constexpr uint32_t captured = 10846, resumed = 12111;
	CHECK(resumed - ResumeObservation(captured, captured, resumed) == 1);
	CHECK(resumed - ResumeObservation(captured - 40, captured, resumed) == 41);
	CHECK(ResumeObservation(captured, captured, captured + 1) == captured);
	CHECK(ResumeObservation(captured, captured, captured) == captured);
	CHECK(ResumeObservation(UINT32_MAX, captured, resumed) == UINT32_MAX);
	CHECK(ResumeObservation(0, UINT32_MAX, resumed) == 0);
}
