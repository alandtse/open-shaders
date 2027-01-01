// Unit tests for ShadowCasterManager pure helpers
// (src/Features/LightLimitFix/ShadowCasterMath.h): the shadow-light pointer
// plausibility check and the frame-time 90th-percentile.

#include "Features/LightLimitFix/ShadowCasterMath.h"

#include <ankerl/unordered_dense.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;
using ShadowCasterManager::AnyPointMovedPast;
using ShadowCasterManager::CasterChangedSinceBake;
using ShadowCasterManager::CompositeSkipsCaster;
using ShadowCasterManager::CountsTowardPoseLatch;
using ShadowCasterManager::DemandStreakBucket;
using ShadowCasterManager::EdgeKeepsLight;
using ShadowCasterManager::EngineShadowSliceCount;
using ShadowCasterManager::FacingRotation;
using ShadowCasterManager::FlickerRadiusBand;
using ShadowCasterManager::FlickerRadiusTolerance;
using ShadowCasterManager::FrameTimePercentile;
using ShadowCasterManager::HashCombine;
using ShadowCasterManager::HashCombineFloat;
using ShadowCasterManager::HeadingTurnedPast;
using ShadowCasterManager::HeldFlickerRadius;
using ShadowCasterManager::HeldLightYields;
using ShadowCasterManager::HemisphereSeamMargin;
using ShadowCasterManager::HoldsFlame;
using ShadowCasterManager::IsPlausibleShadowLightPtr;
using ShadowCasterManager::KeepsLastValidOnAcquire;
using ShadowCasterManager::kMaxFlickerRadiusTolerance;
using ShadowCasterManager::kNotMoving;
using ShadowCasterManager::kShadowSizeToTexels;
using ShadowCasterManager::kSlotHoldMargin;
using ShadowCasterManager::kTileScaleFloor;
using ShadowCasterManager::kVanillaShadowSliceCount;
using ShadowCasterManager::MovingUntil;
using ShadowCasterManager::NoteObjectMove;
using ShadowCasterManager::NoteOwnerMove;
using ShadowCasterManager::ObjectMotion;
using ShadowCasterManager::ObjectMovingUntil;
using ShadowCasterManager::OwnerMotionKey;
using ShadowCasterManager::OwnerMotionUntil;
using ShadowCasterManager::ProjectedLightExtent;
using ShadowCasterManager::QuantizeFloat;
using ShadowCasterManager::RefilesRefusedLight;
using ShadowCasterManager::ResumedFadeStart;
using ShadowCasterManager::RimPastReach;
using ShadowCasterManager::ShadowFadeAlpha;
using ShadowCasterManager::SharedRimHash;
using ShadowCasterManager::SliceCappedLightCount;
using ShadowCasterManager::SlotHeldScore;
using ShadowCasterManager::SphereWhollyBehindPlane;
using ShadowCasterManager::SplitBakeWithin;
using ShadowCasterManager::StallBucket;
using ShadowCasterManager::SteadyBakeReach;
using ShadowCasterManager::SteadyScoreFade;
using ShadowCasterManager::TileScaleForCoverage;
using ShadowCasterManager::TileScaleTarget;
using ShadowCasterManager::WarpEdgeShiftPx;
using ShadowCasterManager::WithinFlickerReach;

namespace
{
	// sizeProxy that asks for exactly `texels` at the classifier's scale.
	float SizeForTexels(float texels)
	{
		return texels / kShadowSizeToTexels;
	}
}

TEST_CASE("Point shadow atlas resizes preserve authored bias and small-tile protection", "[scm][atlas]")
{
	using namespace ShadowCasterManager;
	for (const float scale : { kTileScaleFull, kTileScaleHalf, kTileScaleQuarter, kTileScaleEighth, kTileScaleSixteenth }) {
		CAPTURE(scale);
		const float authoredBias = 25.0f * kShadowDepthBiasUnit;
		REQUIRE(PointShadowBiasForUpload(authoredBias, scale) / scale == Approx(authoredBias));
		REQUIRE(PointShadowBiasForUpload(kShadowDepthBiasUnit, scale) == kShadowDepthBiasUnit);
		REQUIRE(PointShadowBiasForUpload(0.5f * kShadowDepthBiasUnit, scale) == 0.5f * kShadowDepthBiasUnit);
		REQUIRE(PointShadowBiasForUpload(0.0f, scale) == 0.0f);
	}
	REQUIRE(PointShadowBiasForUpload(2.0f * kShadowDepthBiasUnit, kTileScaleQuarter) == kShadowDepthBiasUnit);
}

TEST_CASE("TileScaleTarget picks the smallest class meeting the target", "[scm]")
{
	// 2048 base: targets above half-class resolution stay full.
	REQUIRE(TileScaleTarget(SizeForTexels(2000.0f), 2048.0f) == 1.0f);
	REQUIRE(TileScaleTarget(SizeForTexels(1025.0f), 2048.0f) == 1.0f);
	// Exactly satisfiable by a smaller class steps down.
	REQUIRE(TileScaleTarget(SizeForTexels(1024.0f), 2048.0f) == 0.5f);
	REQUIRE(TileScaleTarget(SizeForTexels(512.0f), 2048.0f) == 0.25f);
	// Tiny lights clamp at the ladder floor, never zero.
	REQUIRE(TileScaleTarget(0.0f, 2048.0f) == kTileScaleFloor);
	// The base resolution scales the whole ladder.
	REQUIRE(TileScaleTarget(SizeForTexels(1024.0f), 4096.0f) == 0.25f);
}

TEST_CASE("TileScaleForCoverage promotes immediately", "[scm]")
{
	REQUIRE(TileScaleForCoverage(SizeForTexels(2000.0f), 2048.0f, 0.25f) == 1.0f);
	REQUIRE(TileScaleForCoverage(SizeForTexels(700.0f), 2048.0f, 0.25f) == 0.5f);
}

TEST_CASE("TileScaleForCoverage demotes lazily (hysteresis)", "[scm]")
{
	// Just below the class boundary: the headroom-inflated size still asks
	// for the current class, so it holds (a flip would force a redraw).
	REQUIRE(TileScaleForCoverage(SizeForTexels(900.0f), 2048.0f, 1.0f) == 1.0f);
	// Clearly below even with headroom: demotes to the target class.
	REQUIRE(TileScaleForCoverage(SizeForTexels(600.0f), 2048.0f, 1.0f) == 0.5f);
	REQUIRE(TileScaleForCoverage(SizeForTexels(300.0f), 2048.0f, 0.5f) == 0.25f);
	// The extended ladder reaches the sixteenth class for tiny lights.
	REQUIRE(TileScaleForCoverage(SizeForTexels(100.0f), 2048.0f, 0.5f) == kTileScaleFloor);
}

TEST_CASE("IsPlausibleShadowLightPtr rejects null, near-null, misaligned, and non-canonical", "[scm]")
{
	REQUIRE_FALSE(IsPlausibleShadowLightPtr(0));                      // null
	REQUIRE_FALSE(IsPlausibleShadowLightPtr(0x8));                    // near-null: below the 64 KiB floor
	REQUIRE_FALSE(IsPlausibleShadowLightPtr(0xFFF8ull));              // aligned but still below the floor
	REQUIRE(IsPlausibleShadowLightPtr(0x10000ull));                   // at the floor, aligned -> plausible
	REQUIRE(IsPlausibleShadowLightPtr(0x00007FFFFFFFFFF8ull));        // top of user-mode range
	REQUIRE_FALSE(IsPlausibleShadowLightPtr(0x0000800000000000ull));  // first non-canonical
	REQUIRE_FALSE(IsPlausibleShadowLightPtr(0xFFFFF80000000000ull));  // kernel-space garbage

	// Any non-8-byte alignment is rejected (use a base above the floor so the
	// alignment check is what fails, not the minimum-address check).
	for (std::uintptr_t off = 1; off < 8; ++off)
		REQUIRE_FALSE(IsPlausibleShadowLightPtr(0x10000 + off));
}

TEST_CASE("HemisphereSeamMargin floors a small light radius", "[scm]")
{
	// 0.5% of 1024 = 5.12, above the floor.
	REQUIRE(HemisphereSeamMargin(1024.0f) == Approx(5.12f));
	// Degenerate and small radii clamp to the floor instead of collapsing to 0.
	REQUIRE(HemisphereSeamMargin(0.0f) == Approx(1.0f));
	REQUIRE(HemisphereSeamMargin(100.0f) == Approx(1.0f));
}

TEST_CASE("FacingRotation aims its X column and stays a rotation", "[scm]")
{
	float r[3][3]{};
	REQUIRE(FacingRotation(30.0f, -40.0f, 0.0f, r));
	REQUIRE(r[0][0] == Approx(0.6f));
	REQUIRE(r[1][0] == Approx(-0.8f));
	REQUIRE(r[2][0] == Approx(0.0f).margin(1e-6));
	REQUIRE(r[2][1] == Approx(1.0f));
	const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
	                  r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
	REQUIRE(det == Approx(1.0f));
	// Straight up has no upright: it still makes a rotation.
	REQUIRE(FacingRotation(0.0f, 0.0f, 10.0f, r));
	REQUIRE(r[2][0] == Approx(1.0f));
	REQUIRE(FacingRotation(0.0f, 0.0f, -10.0f, r));
	REQUIRE(r[2][0] == Approx(-1.0f));
	REQUIRE_FALSE(FacingRotation(0.1f, 0.0f, 0.0f, r));
}

TEST_CASE("SphereWhollyBehindPlane splits straddling from wholly behind", "[scm]")
{
	const float margin = HemisphereSeamMargin(1024.0f);  // 5.12

	// In front of the plane, or straddling it by any amount: the front map can
	// still see part of the sphere, so the engine's hemisphere choice stands.
	REQUIRE_FALSE(SphereWhollyBehindPlane(100.0f, 10.0f, margin));
	REQUIRE_FALSE(SphereWhollyBehindPlane(0.0f, 10.0f, margin));
	REQUIRE_FALSE(SphereWhollyBehindPlane(-10.0f, 10.0f, margin));
	// Entirely behind, but within the seam margin: also left alone.
	REQUIRE_FALSE(SphereWhollyBehindPlane(-15.0f, 10.0f, margin));
	REQUIRE_FALSE(SphereWhollyBehindPlane(-10.0f - margin + 0.01f, 10.0f, margin));
	// Behind by more than the margin: nothing of it reaches the front map.
	REQUIRE(SphereWhollyBehindPlane(-10.0f - margin - 0.01f, 10.0f, margin));
	REQUIRE(SphereWhollyBehindPlane(-500.0f, 10.0f, margin));
}

TEST_CASE("ObjectMovingUntil holds every part as long as its longest-moving part", "[scm]")
{
	int until = ObjectMovingUntil(kNotMoving, 100, 8);
	REQUIRE(until == 108);
	until = ObjectMovingUntil(until, 101, 64);
	REQUIRE(until == 165);
	REQUIRE(ObjectMovingUntil(until, 102, 8) == 165);
}

TEST_CASE("An object's motion reads the same to every part in an epoch", "[scm]")
{
	ObjectMotion motion;
	NoteObjectMove(motion, 100, 8);
	REQUIRE(MovingUntil(motion, 100) == kNotMoving);
	REQUIRE(MovingUntil(motion, 101) == 108);

	// A part visited before a sibling's move and one visited after read the same value in that epoch.
	NoteObjectMove(motion, 108, 8);
	const int before = MovingUntil(motion, 108);
	NoteObjectMove(motion, 108, 64);
	REQUIRE(MovingUntil(motion, 108) == before);
	REQUIRE(MovingUntil(motion, 109) == 172);

	// With no further move the hold ends at the last window.
	REQUIRE_FALSE(172 < MovingUntil(motion, 109));
	REQUIRE(171 < MovingUntil(motion, 109));
}

TEST_CASE("OwnerMotionKey keeps a reused address or form ID apart", "[scm]")
{
	ankerl::unordered_dense::map<OwnerMotionKey, ObjectMotion> motions;
	int first = 0, second = 0;
	NoteOwnerMove(motions, &first, 0xFF000801u, 100, 64);

	REQUIRE(OwnerMotionUntil(motions, &first, 0xFF000801u, 101) == 164);
	REQUIRE(OwnerMotionUntil(motions, &first, 0xFF000802u, 101) == kNotMoving);
	REQUIRE(OwnerMotionUntil(motions, &second, 0xFF000801u, 101) == kNotMoving);
	REQUIRE(OwnerMotionUntil(motions, nullptr, 0u, 101) == kNotMoving);
	REQUIRE(motions.size() == 1);
}

TEST_CASE("WithinFlickerReach covers every flicker and pulse offset", "[scm]")
{
	constexpr float amplitude = 6.0f;
	for (int i = 0; i < 64; ++i) {
		const float a = static_cast<float>(i) * 0.1f;
		// Pulse: a circle of the amplitude, their product on z.
		REQUIRE(WithinFlickerReach(amplitude * std::cos(a), amplitude * std::sin(a), amplitude * std::sin(a) * std::cos(a), amplitude));
		for (int j = 0; j < 64; ++j) {
			const float b = static_cast<float>(j) * 0.1f;
			// Flicker: two sines scale half the amplitude, which then moves along them and a third sine.
			const float scaled = amplitude * std::sin(a) * std::sin(b) * 0.5f;
			REQUIRE(WithinFlickerReach(scaled * std::sin(a), scaled * std::sin(b), scaled, amplitude));
		}
	}
	REQUIRE(WithinFlickerReach(0.0f, 0.0f, 0.0f, amplitude));
	// No movement amplitude, or a translate the movement cannot reach.
	REQUIRE_FALSE(WithinFlickerReach(0.0f, 0.0f, 0.0f, 0.0f));
	REQUIRE_FALSE(WithinFlickerReach(0.0f, 0.0f, 8.0f, amplitude));
	REQUIRE_FALSE(WithinFlickerReach(40.0f, 0.0f, 0.0f, amplitude));
}

namespace
{
	struct TestPoint
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
		float GetSquaredDistance(const TestPoint& o) const { return (x - o.x) * (x - o.x) + (y - o.y) * (y - o.y) + (z - o.z) * (z - o.z); }
		float GetDistance(const TestPoint& o) const { return std::sqrt(GetSquaredDistance(o)); }
	};
}

TEST_CASE("SplitBakeWithin judges a rest bake by its rest spot alone", "[scm]")
{
	constexpr float toleranceSq = 16.0f;
	const TestPoint rest{ 100.0f, 0.0f, 50.0f };
	const TestPoint bakedAt{ 106.0f, 0.0f, 50.0f };  // drawn at one flicker extreme
	const TestPoint swung{ 94.0f, 0.0f, 50.0f };     // the other extreme, 12 units from the bake
	REQUIRE(SplitBakeWithin(true, swung, rest, bakedAt, rest, toleranceSq));
	REQUIRE_FALSE(SplitBakeWithin(false, swung, rest, bakedAt, rest, toleranceSq));
	// The fixture itself moved: the rest spot left the bake's.
	const TestPoint moved{ 105.0f, 0.0f, 50.0f };
	REQUIRE_FALSE(SplitBakeWithin(true, bakedAt, moved, bakedAt, rest, toleranceSq));
	REQUIRE(SplitBakeWithin(false, bakedAt, moved, bakedAt, rest, toleranceSq));
}

TEST_CASE("WarpEdgeShiftPx scales a flame's drift by its nearest occluder's leverage", "[scm]")
{
	// A holder 16 units from a radius-400 flame throws its edge 24 times the drift onto the far wall.
	REQUIRE(WarpEdgeShiftPx(1.0f, 400.0f, 16.0f, 1000.0f, 100.0f) == Catch::Approx(240.0f));
	// A light smaller than twice the occluder distance never shrinks the drift.
	REQUIRE(WarpEdgeShiftPx(1.0f, 20.0f, 16.0f, 1000.0f, 100.0f) == Catch::Approx(10.0f));
	REQUIRE(WarpEdgeShiftPx(0.0f, 400.0f, 16.0f, 1000.0f, 100.0f) == 0.0f);
}

TEST_CASE("SteadyBakeReach is the smallest reach a flickering light's bake serves", "[scm]")
{
	constexpr float unlimited = std::numeric_limits<float>::max();
	REQUIRE(SteadyBakeReach(1000.0f, 0.0f, 0.0f, 0.1f) == unlimited);
	// A swing alone takes one swing off the bake's radius, a flicker the share its bake may differ by.
	REQUIRE(SteadyBakeReach(1000.0f, 0.0f, 8.0f, 0.1f) == Catch::Approx(991.0f));
	REQUIRE(SteadyBakeReach(1000.0f, 0.05f, 0.0f, 0.1f) == Catch::Approx(900.0f));
	REQUIRE(SteadyBakeReach(1000.0f, 0.05f, 8.0f, 0.1f) == Catch::Approx(891.0f));
	REQUIRE(SteadyBakeReach(1000.0f, 0.5f, 0.0f, 0.1f) == Catch::Approx(750.0f));
}

namespace
{
	using TestSphere = ShadowCasterManager::Sphere<TestPoint>;
	using TestRim = std::vector<ShadowCasterManager::RimCaster<TestPoint>>;

	/// A caster of radius 10 whose nearest side is a_edge along x from the light's rest spot at the origin.
	ShadowCasterManager::RimCaster<TestPoint> RimAt(float a_edge, uint64_t a_hash)
	{
		return { { { a_edge + 10.0f, 0.0f, 0.0f }, 10.0f }, a_hash };
	}
}

TEST_CASE("SharedRimHash tells a removed rim caster from one the dimmer flame does not reach", "[scm]")
{
	const TestRim baked{ RimAt(1010.0f, 3), RimAt(1040.0f, 5) };
	const TestRim dim{ RimAt(1010.0f, 3) };
	const TestSphere bake{ {}, 1050.0f };
	REQUIRE(SharedRimHash(dim, bake, { {}, 1020.0f }) == SharedRimHash(baked, bake, { {}, 1020.0f }));
	REQUIRE(SharedRimHash(baked, bake, bake) == 8u);
	// Gone at the same radius: the rims differ.
	REQUIRE(SharedRimHash(dim, bake, bake) != SharedRimHash(baked, bake, bake));
	// A brighter flame meets casters the bake could not; they are no change.
	const TestRim bright{ RimAt(1010.0f, 3), RimAt(1040.0f, 5), RimAt(1090.0f, 7) };
	REQUIRE(SharedRimHash(bright, bake, { {}, 1100.0f }) == SharedRimHash(baked, bake, { {}, 1100.0f }));
}

TEST_CASE("SharedRimHash sees a caster removed past the reach a swinging flame always holds", "[scm]")
{
	// Baked with the flame swung 9 units toward a caster at 996 that the rest spot's reach of 1000 barely meets.
	const TestRim baked{ RimAt(996.0f, 3), RimAt(1005.0f, 5) };
	const TestSphere bake{ { 9.0f, 0.0f, 0.0f }, 1000.0f };
	const TestSphere toward{ { 8.0f, 0.0f, 0.0f }, 1000.0f };
	const TestSphere away{ { -9.0f, 0.0f, 0.0f }, 1000.0f };
	const TestRim gone{ RimAt(1005.0f, 5) };
	REQUIRE(SharedRimHash(gone, bake, toward) != SharedRimHash(baked, bake, toward));
	// Swung away neither is met, so nothing reads as gone.
	REQUIRE(SharedRimHash({}, bake, away) == SharedRimHash(baked, bake, away));
	REQUIRE(RimPastReach(baked, away));
	REQUIRE_FALSE(RimPastReach(baked, toward));
	// Baked swung away, a caster met only once the flame swings back is no change.
	REQUIRE(SharedRimHash(baked, away, toward) == SharedRimHash({}, away, toward));
}

TEST_CASE("RimPastReach names a baked rim caster the current flame cannot test", "[scm]")
{
	const TestRim baked{ RimAt(1010.0f, 3), RimAt(1040.0f, 5) };
	// Dimmed to 1020: the caster at 1040 is out of reach, so a removal there cannot be seen now.
	REQUIRE(RimPastReach(baked, TestSphere{ {}, 1020.0f }));
	// Back at the bake radius every baked rim caster is tested.
	REQUIRE_FALSE(RimPastReach(baked, TestSphere{ {}, 1050.0f }));
	REQUIRE_FALSE(RimPastReach(TestRim{}, TestSphere{ {}, 900.0f }));
}

TEST_CASE("HeldFlickerRadius holds through every flickered radius and follows a real change", "[scm]")
{
	constexpr float brightest = 520.0f;
	constexpr float amplitude = 0.3f;
	const float band = FlickerRadiusBand(amplitude);
	// The fade scales between 1 - amplitude and 1; the radius follows its square root.
	for (int start = 0; start <= 10; ++start) {
		const float held = brightest * std::sqrt(1.0f - amplitude * static_cast<float>(start) / 10.0f);
		for (int i = 0; i <= 100; ++i)
			REQUIRE(HeldFlickerRadius(held, brightest * std::sqrt(1.0f - amplitude * static_cast<float>(i) / 100.0f), band) == held);
	}
	REQUIRE(HeldFlickerRadius(brightest, brightest * 1.5f, band) == brightest * 1.5f);
	REQUIRE(HeldFlickerRadius(brightest, brightest * 0.5f, band) == brightest * 0.5f);
	// No flicker: only a sub-unit change is held.
	REQUIRE(FlickerRadiusBand(0.0f) == 0.0f);
	REQUIRE(HeldFlickerRadius(brightest, brightest + 0.5f, 0.0f) == brightest);
	REQUIRE(HeldFlickerRadius(brightest, brightest + 2.0f, 0.0f) == brightest + 2.0f);
}

TEST_CASE("FlickerRadiusTolerance covers a bake and a live radius anywhere in the band", "[scm]")
{
	constexpr float brightest = 520.0f;
	constexpr float amplitude = 0.3f;
	const float tolerance = FlickerRadiusTolerance(FlickerRadiusBand(amplitude), 0.1f);
	for (int b = 0; b <= 20; ++b) {
		const float bake = brightest * std::sqrt(1.0f - amplitude * static_cast<float>(b) / 20.0f);
		for (int i = 0; i <= 20; ++i) {
			const float live = brightest * std::sqrt(1.0f - amplitude * static_cast<float>(i) / 20.0f);
			REQUIRE(std::abs(live - bake) <= tolerance * bake + 1e-3f);
		}
	}
	REQUIRE(FlickerRadiusTolerance(0.0f, 0.1f) == 0.1f);
	REQUIRE(FlickerRadiusTolerance(FlickerRadiusBand(0.9f), 0.1f) == kMaxFlickerRadiusTolerance);
}

TEST_CASE("AnyPointMovedPast notes a bone that left its reference spot", "[scm]")
{
	struct BonePoint
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
		float GetSquaredDistance(const BonePoint& o) const { return (x - o.x) * (x - o.x) + (y - o.y) * (y - o.y) + (z - o.z) * (z - o.z); }
	};
	constexpr float units = 2.0f;
	const std::vector<BonePoint> reference{ { 0.0f, 0.0f, 100.0f }, { 20.0f, 0.0f, 60.0f } };
	// Breathing-sized drift on every bone: the pose holds.
	REQUIRE_FALSE(AnyPointMovedPast(std::vector<BonePoint>{ { 0.5f, 0.0f, 101.0f }, { 20.0f, 1.0f, 60.0f } }, reference, units));
	// Crouching drops the head: one bone past the limit is enough.
	REQUIRE(AnyPointMovedPast(std::vector<BonePoint>{ { 0.0f, 0.0f, 70.0f }, { 20.0f, 0.0f, 60.0f } }, reference, units));
	// A bone list of another length cannot be compared.
	REQUIRE(AnyPointMovedPast(std::vector<BonePoint>{ { 0.0f, 0.0f, 100.0f } }, reference, units));
	// At the quarter-unit cutoff a 0.375 move counts: its square (0.14) passes 0.0625 but not 0.25.
	REQUIRE(AnyPointMovedPast(std::vector<BonePoint>{ { 0.375f, 0.0f, 100.0f }, { 20.0f, 0.0f, 60.0f } }, reference, 0.25f));
	REQUIRE_FALSE(AnyPointMovedPast(std::vector<BonePoint>{ { 0.2f, 0.0f, 100.0f }, { 20.0f, 0.0f, 60.0f } }, reference, 0.25f));
}

TEST_CASE("FrameTimePercentile returns the 60fps fallback with no samples", "[scm]")
{
	float ring[8]{};
	REQUIRE(FrameTimePercentile(ring, 0) == Approx(16.67f));
	// A negative count (corruption / future refactor) must not drive a negative
	// n into std::copy / std::nth_element -- it takes the fallback too.
	REQUIRE(FrameTimePercentile(ring, -1) == Approx(16.67f));
}

TEST_CASE("FrameTimePercentile picks the P90 element by default", "[scm]")
{
	// 10 samples 1..10: idx = int(10*0.9) = 9 -> the largest sorted element.
	float ring[10] = { 5, 2, 9, 1, 7, 3, 10, 4, 8, 6 };
	REQUIRE(FrameTimePercentile(ring, 10) == Approx(10.0f));
}

TEST_CASE("FrameTimePercentile honors count below the window size", "[scm]")
{
	// Only the first 5 entries are valid; trailing slots must not be sampled.
	float ring[10] = { 10, 20, 30, 40, 50, 999, 999, 999, 999, 999 };
	// n = 5, idx = int(5*0.9) = 4 -> the largest of {10..50} = 50.
	REQUIRE(FrameTimePercentile(ring, 5) == Approx(50.0f));
}

TEST_CASE("FrameTimePercentile clamps count above the window size", "[scm]")
{
	// count > Window: std::min clamps n to Window (10) so the copy stays in
	// bounds; all slots are sampled. Pins the clamp against a regression.
	float ring[10] = { 5, 2, 9, 1, 7, 3, 10, 4, 8, 6 };
	REQUIRE(FrameTimePercentile(ring, 99) == Approx(10.0f));
}

TEST_CASE("FrameTimePercentile honors an explicit percentile", "[scm]")
{
	float ring[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
	REQUIRE(FrameTimePercentile(ring, 10, 0.5f) == Approx(6.0f));
	REQUIRE(FrameTimePercentile(ring, 10, 0.1f) == Approx(2.0f));
}

TEST_CASE("HashCombine is order-sensitive and deterministic", "[scm]")
{
	const uint64_t seed = 0x9e3779b97f4a7c15ull;
	REQUIRE(HashCombine(seed, 1u) == HashCombine(seed, 1u));
	REQUIRE(HashCombine(seed, 1u) != HashCombine(seed, 2u));
	// Folding the same two values in a different order must not collide --
	// this is what lets ComputeShadowGeomHash distinguish caster sets.
	const uint64_t ab = HashCombine(HashCombine(seed, 1u), 2u);
	const uint64_t ba = HashCombine(HashCombine(seed, 2u), 1u);
	REQUIRE(ab != ba);
}

TEST_CASE("HashCombineFloat distinguishes bit-distinct floats", "[scm]")
{
	const uint64_t seed = 0x9e3779b97f4a7c15ull;
	REQUIRE(HashCombineFloat(seed, 1.0f) == HashCombineFloat(seed, 1.0f));
	REQUIRE(HashCombineFloat(seed, 1.0f) != HashCombineFloat(seed, 1.0001f));
	REQUIRE(HashCombineFloat(seed, 0.0f) != HashCombineFloat(seed, -0.0f));
}

TEST_CASE("QuantizeFloat snaps to the nearest step multiple", "[scm]")
{
	REQUIRE(QuantizeFloat(0.4f, 1.0f) == Approx(0.0f));
	REQUIRE(QuantizeFloat(0.6f, 1.0f) == Approx(1.0f));
	REQUIRE(QuantizeFloat(12.3f, 4.0f) == Approx(12.0f));
	// Sub-step motion collapses to the same bucket -- the whole point of
	// quantizing before hashing (flicker/jitter shouldn't bust the cache).
	REQUIRE(QuantizeFloat(10.01f, 1.0f) == QuantizeFloat(10.04f, 1.0f));
}

TEST_CASE("StallBucket boundaries match the histogram ladder", "[scm]")
{
	REQUIRE(StallBucket(0) == 0);
	REQUIRE(StallBucket(1) == 1);
	REQUIRE(StallBucket(2) == 1);
	REQUIRE(StallBucket(3) == 2);
	REQUIRE(StallBucket(7) == 2);
	REQUIRE(StallBucket(8) == 3);
	REQUIRE(StallBucket(15) == 3);
	REQUIRE(StallBucket(16) == 4);
	REQUIRE(StallBucket(44) == 4);
	REQUIRE(StallBucket(45) == 5);
	REQUIRE(StallBucket(1000) == 5);
}

TEST_CASE("DemandStreakBucket boundaries match the histogram ladder", "[scm]")
{
	REQUIRE(DemandStreakBucket(0) == 0);
	REQUIRE(DemandStreakBucket(2) == 1);
	REQUIRE(DemandStreakBucket(3) == 2);
	REQUIRE(DemandStreakBucket(7) == 2);
	REQUIRE(DemandStreakBucket(8) == 3);
	REQUIRE(DemandStreakBucket(15) == 3);
	REQUIRE(DemandStreakBucket(16) == 4);
	REQUIRE(DemandStreakBucket(31) == 4);
	REQUIRE(DemandStreakBucket(32) == 5);
	REQUIRE(DemandStreakBucket(63) == 5);
	REQUIRE(DemandStreakBucket(64) == 6);
	REQUIRE(DemandStreakBucket(127) == 6);
	REQUIRE(DemandStreakBucket(128) == 7);
	REQUIRE(DemandStreakBucket(255) == 7);
	REQUIRE(DemandStreakBucket(256) == 8);
	REQUIRE(DemandStreakBucket(100000) == 8);
}

TEST_CASE("EngineShadowSliceCount leaves a slice for the sun's pool index", "[scm]")
{
	REQUIRE(EngineShadowSliceCount(0) == kVanillaShadowSliceCount);
	REQUIRE(EngineShadowSliceCount(4) == kVanillaShadowSliceCount);
	REQUIRE(EngineShadowSliceCount(7) == kVanillaShadowSliceCount);
	REQUIRE(EngineShadowSliceCount(8) == 9);
	REQUIRE(EngineShadowSliceCount(16) == 17);
	REQUIRE(EngineShadowSliceCount(127) == 128);
}

TEST_CASE("SliceCappedLightCount keeps the highest point index inside the array", "[scm]")
{
	REQUIRE(SliceCappedLightCount(8, kVanillaShadowSliceCount) == 7);
	REQUIRE(SliceCappedLightCount(16, kVanillaShadowSliceCount) == 7);
	REQUIRE(SliceCappedLightCount(5, kVanillaShadowSliceCount) == 5);
	REQUIRE(SliceCappedLightCount(8, 0) == 0);
	// Point lights index slices 1..count beside the sun, so count must stay below slices.
	for (int32_t slices = 1; slices <= 129; ++slices)
		for (int32_t count = 0; count <= 127; ++count)
			REQUIRE(SliceCappedLightCount(count, slices) < slices);
}

TEST_CASE("EdgeKeepsLight keeps only a recently valid omni light that is neither hidden nor faded", "[scm]")
{
	REQUIRE(EdgeKeepsLight(true, false, false, false));
	// Not recently valid, hidden, faded out by its level of detail, or a spot light: dropped as before.
	REQUIRE_FALSE(EdgeKeepsLight(false, false, false, false));
	REQUIRE_FALSE(EdgeKeepsLight(true, true, false, false));
	REQUIRE_FALSE(EdgeKeepsLight(true, false, true, false));
	REQUIRE_FALSE(EdgeKeepsLight(true, false, false, true));
}

TEST_CASE("KeepsLastValidOnAcquire keeps only this frame's stamp", "[scm]")
{
	REQUIRE(KeepsLastValidOnAcquire(120, 120));
	REQUIRE_FALSE(KeepsLastValidOnAcquire(119, 120));
	REQUIRE_FALSE(KeepsLastValidOnAcquire(-1, 120));
}

TEST_CASE("Shadow ranking clips lights crossing the camera plane", "[scm]")
{
	REQUIRE(ProjectedLightExtent(0.0f, 1.0f, -3.0f, -1.0f) == 0.0f);
	REQUIRE(ProjectedLightExtent(1.7f, 0.3f, -0.2f, 0.7f) == 0.0f);
	REQUIRE(ProjectedLightExtent(0.9f, 0.3f, -0.1f, 1.0f) == Approx(0.2f));
	REQUIRE(ProjectedLightExtent(-0.9f, 0.3f, -0.1f, 1.0f) == Approx(0.2f));
	REQUIRE(ProjectedLightExtent(0.0f, 0.5f, -0.1f, 1.0f) == 1.0f);
}

TEST_CASE("HeldLightYields seats only lights out of view after the lights in view", "[scm]")
{
	REQUIRE(HeldLightYields(false, false, false));
	// Still in view (an engine cull flap at the edge), reaching the player, or hidden: keeps its place.
	REQUIRE_FALSE(HeldLightYields(true, false, false));
	REQUIRE_FALSE(HeldLightYields(false, true, false));
	REQUIRE_FALSE(HeldLightYields(false, false, true));
}

TEST_CASE("SlotHeldScore keeps a holder against a near-equal challenger", "[scm]")
{
	REQUIRE(SlotHeldScore(0.5, false) == 0.5);
	REQUIRE(SlotHeldScore(0.5, true) == Approx(0.5 * kSlotHoldMargin));
	// A challenger inside the margin stays below the holder; one past it wins at once.
	REQUIRE(SlotHeldScore(0.5, true) > SlotHeldScore(0.5 * (kSlotHoldMargin - 0.01), false));
	REQUIRE(SlotHeldScore(0.5, true) < SlotHeldScore(0.5 * (kSlotHoldMargin + 0.01), false));
	// A user formula can score at or below zero, where scaling would demote the holder.
	REQUIRE(SlotHeldScore(0.0, true) == 0.0);
	REQUIRE(SlotHeldScore(-2.0, true) == -2.0);
}

TEST_CASE("Every light count fits the slices allocated for it", "[scm]")
{
	for (int32_t count = 0; count <= 127; ++count)
		REQUIRE(SliceCappedLightCount(count, EngineShadowSliceCount(count)) == count);
}

TEST_CASE("PerFrameCache works a key out once per frame and drops it on the next", "[scm]")
{
	ShadowCasterManager::PerFrameCache<int, int> cache;
	int made = 0;
	const auto make = [&made] { return ++made; };
	REQUIRE(cache.Get(10, 1, make) == 1);
	REQUIRE(cache.Get(10, 1, make) == 1);
	REQUIRE(cache.Get(10, 2, make) == 2);
	REQUIRE(made == 2);
	REQUIRE(cache.Get(11, 1, make) == 3);
	REQUIRE(cache.entries.size() == 1);
}

TEST_CASE("ShadowFadeAlpha caps the fade-in by the fade-out", "[scm]")
{
	constexpr float fadeIn = 0.25f;
	constexpr float fadeOut = 0.5f;
	REQUIRE(ShadowFadeAlpha(10.0, -1.0, -1.0, fadeIn, fadeOut) == 1.0f);
	REQUIRE(ShadowFadeAlpha(10.0, 10.0, -1.0, fadeIn, fadeOut) == 0.0f);
	REQUIRE(ShadowFadeAlpha(10.125, 10.0, -1.0, fadeIn, fadeOut) == Approx(0.5f));
	REQUIRE(ShadowFadeAlpha(11.0, 10.0, -1.0, fadeIn, fadeOut) == 1.0f);
	REQUIRE(ShadowFadeAlpha(10.0, -1.0, 10.0, fadeIn, fadeOut) == 1.0f);
	REQUIRE(ShadowFadeAlpha(10.25, -1.0, 10.0, fadeIn, fadeOut) == Approx(0.5f));
	REQUIRE(ShadowFadeAlpha(10.5, -1.0, 10.0, fadeIn, fadeOut) == 0.0f);
	REQUIRE(ShadowFadeAlpha(10.1, 10.05, 10.0, fadeIn, fadeOut) == Approx(0.2f));
	REQUIRE(ShadowFadeAlpha(10.2, 10.0, 10.1, fadeIn, fadeOut) == Approx(0.8f));
}

TEST_CASE("Only depth published to the sampled tile advances the player pose", "[scm]")
{
	using ShadowCasterManager::SampledCasterFrameAfterDraw;
	REQUIRE(SampledCasterFrameAfterDraw(14, 15, true, true) == 14);
	REQUIRE(SampledCasterFrameAfterDraw(14, -1, false, true) == 14);
	REQUIRE(SampledCasterFrameAfterDraw(14, -1, false, false) == -1);
	REQUIRE(SampledCasterFrameAfterDraw(14, 17, false, true) == 17);
	REQUIRE(SampledCasterFrameAfterDraw(-1, 18, false, false) == 18);
}

TEST_CASE("ResumedFadeStart continues from the strength shown", "[scm]")
{
	constexpr float duration = 0.25f;
	for (const float shown : { 0.0f, 0.2f, 0.5f, 1.0f }) {
		const double start = ResumedFadeStart(20.0, shown, duration);
		REQUIRE(ShadowFadeAlpha(20.0, start, -1.0, duration, duration) == Approx(shown).margin(1e-5));
		REQUIRE(ShadowFadeAlpha(20.0 + duration, start, -1.0, duration, duration) == 1.0f);
	}
	REQUIRE(ResumedFadeStart(20.0, 2.0f, duration) == Approx(20.0 - duration));
	REQUIRE(ResumedFadeStart(20.0, -1.0f, duration) == Approx(20.0));
}

TEST_CASE("A caster that changed class after the bake marks the bake stale", "[scm]")
{
	REQUIRE_FALSE(CasterChangedSinceBake(5, 5));
	REQUIRE_FALSE(CasterChangedSinceBake(4, 5));
	REQUIRE(CasterChangedSinceBake(6, 5));
	REQUIRE(CasterChangedSinceBake(0, -1));
	REQUIRE(CompositeSkipsCaster(false, false));
	REQUIRE_FALSE(CompositeSkipsCaster(true, false));
	REQUIRE_FALSE(CompositeSkipsCaster(false, true));
	REQUIRE(CompositeSkipsCaster(true, true));
}

TEST_CASE("CountsTowardPoseLatch leaves out a rebake queued only by a class change", "[scm]")
{
	REQUIRE_FALSE(CountsTowardPoseLatch(true, true, 0, true));
	REQUIRE_FALSE(CountsTowardPoseLatch(true, true, 2, true));
	REQUIRE(CountsTowardPoseLatch(true, true, 3, true));
	REQUIRE(CountsTowardPoseLatch(true, true, 0, false));
	REQUIRE(CountsTowardPoseLatch(true, false, 0, true));
	REQUIRE(CountsTowardPoseLatch(false, true, 0, true));
}

TEST_CASE("HeadingTurnedPast measures a turn the short way round", "[scm]")
{
	constexpr float threshold = 0.035f;
	REQUIRE_FALSE(HeadingTurnedPast(1.00f, 1.02f, threshold));
	REQUIRE(HeadingTurnedPast(1.00f, 1.05f, threshold));
	// Across the wrap: 6.27 and 0.01 stand about 0.023 apart, not 6.26.
	REQUIRE_FALSE(HeadingTurnedPast(6.27f, 0.01f, threshold));
	REQUIRE(HeadingTurnedPast(6.20f, 0.01f, threshold));
}

TEST_CASE("HoldsFlame takes only a small part round or under the flame", "[scm]")
{
	SECTION("a part round the flame within its bound and margin")
	{
		REQUIRE(HoldsFlame(0.0f, 0.0f, 2.0f, 3.0f, 1.0f));
		REQUIRE(HoldsFlame(0.0f, 0.0f, 7.0f, 3.0f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 7.5f, 3.0f, 1.0f));
		REQUIRE(HoldsFlame(0.0f, 0.0f, 0.0f, 20.0f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 0.0f, 20.5f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 0.0f, 0.0f, 1.0f));
	}
	SECTION("a Grand soul gem's crystal, not a whole hanging lantern")
	{
		REQUIRE(HoldsFlame(0.0f, 0.0f, 12.0f, 17.0f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 0.0f, 24.0f, 1.0f));
	}
	SECTION("a fixture placed at twice its size")
	{
		REQUIRE(HoldsFlame(0.0f, 0.0f, 0.0f, 40.0f, 2.0f));
		REQUIRE(HoldsFlame(0.0f, 0.0f, 14.0f, 6.0f, 2.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 0.0f, 40.5f, 2.0f));
		REQUIRE(HoldsFlame(0.0f, 0.0f, 0.0f, 20.0f, 0.0f));
	}
	SECTION("a candle under a light hung over its wick, not one too far under, beside or over it")
	{
		REQUIRE(HoldsFlame(0.0f, 0.0f, -31.0f, 11.8f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, -40.0f, 11.8f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(20.0f, 0.0f, -31.0f, 11.8f, 1.0f));
		REQUIRE_FALSE(HoldsFlame(0.0f, 0.0f, 31.0f, 11.8f, 1.0f));
		REQUIRE(HoldsFlame(0.0f, 0.0f, -62.0f, 23.6f, 2.0f));
	}
}

TEST_CASE("SteadyScoreFade averages a flicker but follows a light going out at once", "[scm]")
{
	float fade = 1.0f;
	float lowest = 2.0f, highest = 0.0f;
	for (int frame = 0; frame < 200; ++frame) {
		fade = SteadyScoreFade(fade, frame % 2 == 0 ? 0.6f : 1.0f, 0.05f);
		if (frame > 100) {
			lowest = std::min(lowest, fade);
			highest = std::max(highest, fade);
		}
	}
	REQUIRE(highest - lowest < 0.05f);
	REQUIRE(fade == Approx(0.8f).margin(0.03f));
	REQUIRE(SteadyScoreFade(0.8f, 0.0f, 0.05f) == 0.0f);
	REQUIRE(SteadyScoreFade(0.8f, 0.05f, 0.05f) == 0.05f);
	// A light coming back on is ranked at its live fade at once, not ramped up from its average.
	REQUIRE(SteadyScoreFade(0.0f, 1.0f, 0.05f) == 1.0f);
	REQUIRE(SteadyScoreFade(0.05f, 0.7f, 0.05f) == 0.7f);
	// A fixed 0.05 floor follows live between 0.0125 and 0.05, where an inverse-square light's 0.0125 floor still averages it.
	constexpr float inverseSquareFloor = 0.0125f;
	REQUIRE(SteadyScoreFade(0.8f, 0.03f, inverseSquareFloor) == Approx(0.7615f));
	REQUIRE(SteadyScoreFade(0.03f, 0.6f, inverseSquareFloor) == Approx(0.0585f));
	REQUIRE(SteadyScoreFade(0.8f, 0.03f, 0.05f) == 0.03f);
	REQUIRE(SteadyScoreFade(0.8f, inverseSquareFloor, inverseSquareFloor) == inverseSquareFloor);
}

TEST_CASE("MoveLightProjection sees a point as the light did before both moved together", "[scm][split]")
{
	using ShadowCasterManager::MoveLightProjection;
	const float baked[16]{ 0.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 20.0f, -10.0f, -30.0f, 1.0f };
	const auto project = [](const float (&a_proj)[16], float a_x, float a_y, float a_z, int a_column) {
		return a_x * a_proj[a_column] + a_y * a_proj[4 + a_column] + a_z * a_proj[8 + a_column] + a_proj[12 + a_column];
	};
	float moved[16];

	MoveLightProjection(baked, 0.0f, 0.0f, 0.0f, moved);
	for (int i = 0; i < 16; ++i)
		REQUIRE(moved[i] == baked[i]);

	MoveLightProjection(baked, 3.0f, -4.0f, 5.0f, moved);
	for (int column = 0; column < 4; ++column) {
		REQUIRE(project(moved, 13.0f, 16.0f, 35.0f, column) == Approx(project(baked, 10.0f, 20.0f, 30.0f, column)));
		REQUIRE(project(moved, 103.0f, 46.0f, -15.0f, column) == Approx(project(baked, 100.0f, 50.0f, -20.0f, column)));
	}
	REQUIRE(project(moved, 100.0f, 50.0f, -20.0f, 1) == Approx(project(baked, 100.0f, 50.0f, -20.0f, 1) - 3.0f));
}

TEST_CASE("A light added again goes into the shadow list by its type, not by the engine's pick", "[llf]")
{
	using ShadowCasterManager::ReaddedLightList;
	int plain = 0, shadow = 0;
	// A converted shadow light answers IsShadowLight with false, so the engine picks the plain list for it.
	REQUIRE(ReaddedLightList(true, &plain, &shadow) == &shadow);
	REQUIRE(ReaddedLightList(true, &shadow, &shadow) == &shadow);
	// A plain light stays where the engine puts it.
	REQUIRE(ReaddedLightList(false, &plain, &shadow) == &plain);
}

TEST_CASE("A caster refresh preserves redraw admission while its shadow content is invalid", "[llf][shadow-refresh]")
{
	using namespace ShadowCasterManager;
	const auto refreshed = FrameAfterCasterRefresh(42);
	REQUIRE(refreshed < 0);
	REQUIRE_FALSE(DeferNewShadowLight(refreshed, false, false));
	REQUIRE(FrameAfterCasterRefresh(refreshed) == refreshed);
	const auto undrawn = FrameAfterCasterRefresh(-1);
	REQUIRE(undrawn == -1);
	REQUIRE(DeferNewShadowLight(undrawn, false, false));
	REQUIRE_FALSE(DeferNewShadowLight(undrawn, true, false));
	REQUIRE_FALSE(DeferNewShadowLight(undrawn, false, true));
}

TEST_CASE("DefersBakeForPose keeps a moving body's pose fresh without hiding a static change", "[scm][split]")
{
	using ShadowCasterManager::DefersBakeForPose;
	// A fitting seed serves any body until a static change is confirmed.
	REQUIRE(DefersBakeForPose(true, false, true, false));
	REQUIRE_FALSE(DefersBakeForPose(true, true, true, true));
	// With no seed only the player's pose holds the bake back.
	REQUIRE(DefersBakeForPose(true, true, false, false));
	REQUIRE(DefersBakeForPose(true, true, false, true));
	REQUIRE_FALSE(DefersBakeForPose(true, false, false, false));
	REQUIRE_FALSE(DefersBakeForPose(false, false, true, false));
	REQUIRE_FALSE(DefersBakeForPose(false, false, false, false));
}

TEST_CASE("RefilesRefusedLight spreads newly refused lights and files a changing one once an interval", "[scm]")
{
	// Newly refused: filed once its own share of the stagger is over, 0 to 7 frames.
	CHECK(RefilesRefusedLight(false, false, 0u, 8u, 8u));
	CHECK_FALSE(RefilesRefusedLight(false, false, 6u, 15u, 8u));
	CHECK(RefilesRefusedLight(false, false, 7u, 15u, 8u));
	// Filed and standing still: never again.
	CHECK_FALSE(RefilesRefusedLight(true, false, 8u, 8u, 8u));
	CHECK_FALSE(RefilesRefusedLight(true, false, 5000u, 8u, 8u));
	// Moving or flickering: not before the interval is over.
	CHECK_FALSE(RefilesRefusedLight(true, true, 1u, 8u, 8u));
	CHECK_FALSE(RefilesRefusedLight(true, true, 14u, 15u, 8u));
	CHECK(RefilesRefusedLight(true, true, 15u, 15u, 8u));
}
