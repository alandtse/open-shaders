#include "Features/SnowAccumulation.h"
#include "Features/SnowDeformationMath.h"
#include "Features/SnowBankTransition.h"
#include "Features/SnowMeshClearance.h"
#include "Utils/LandscapeMaterialWeights.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>

using Catch::Approx;

TEST_CASE("Native terrain topology records the actual triangle diagonal", "[snow-deformation]")
{
	namespace Weights = LandscapeMaterialWeights;
	Weights::CellDiagonals masks{};
	REQUIRE(Weights::AddTriangle(masks, { Weights::GridPoint{ 0, 0 }, { 1, 0 }, { 1, 1 } }));
	REQUIRE(Weights::DecodeDiagonal(masks[0]) == 0);
	REQUIRE(Weights::AddTriangle(masks, { Weights::GridPoint{ 0, 0 }, { 0, 1 }, { 1, 1 } }));
	REQUIRE(Weights::DecodeDiagonal(masks[0]) == 1);
	REQUIRE(Weights::AddTriangle(masks, { Weights::GridPoint{ 1, 0 }, { 2, 0 }, { 1, 1 } }));
	REQUIRE(Weights::AddTriangle(masks, { Weights::GridPoint{ 2, 0 }, { 1, 1 }, { 2, 1 } }));
	REQUIRE(Weights::DecodeDiagonal(masks[1]) == 2);
	REQUIRE_FALSE(Weights::AddTriangle(masks, { Weights::GridPoint{ 0, 0 }, { 2, 0 }, { 0, 1 } }));
}

namespace Math = SnowDeformationMath;

TEST_CASE("Native landscape weights preserve base layer and missing texture semantics", "[snow-deformation]")
{
	namespace Weights = LandscapeMaterialWeights;
	struct Texture
	{};
	struct LoadedData
	{
		Texture* defQuadTextures[4]{};
		Texture* quadTextures[4][Weights::EngineLayers - 1]{};
		std::uint8_t percents[4][Weights::GridVertices][Weights::EngineLayers]{};
	};
	LoadedData data{};
	Texture fallback, layerTexture;
	data.quadTextures[0][0] = &layerTexture;
	data.percents[0][0][0] = 64;
	data.percents[0][0][1] = 32;  // missing texture slot
	data.percents[0][1][0] = 255;
	data.percents[0][1][1] = 255;  // malformed overfull weights
	std::array<Texture*, Weights::EngineLayers> slots{};
	Weights::NativeGrid grid{};
	Weights::ReadNativeQuad(data, 0, &fallback, slots, grid);
	REQUIRE(slots[0] == &fallback);
	REQUIRE(slots[1] == &layerTexture);
	REQUIRE(grid[0][0] == 159);
	REQUIRE(grid[1][0] == 64);
	REQUIRE(grid[2][0] == 0);
	REQUIRE(grid[0][1] == 0);
	REQUIRE(grid[0][2] == 255);
}

TEST_CASE("Material aggregation retains rigid coverage and combines duplicate classes", "[snow-deformation]")
{
	namespace Weights = LandscapeMaterialWeights;
	const std::array<std::uint8_t, 6> native{ 51, 26, 25, 153, 0, 0 };
	const std::array<std::uint8_t, 6> kinds{ 0, 4, 4, 255, 0, 0 };
	const auto weights = Weights::Aggregate(native, kinds);
	REQUIRE(weights[0] == Approx(0.2f));
	REQUIRE(weights[4] == Approx(0.2f));
	REQUIRE(weights[Weights::Rigid] == Approx(0.6f));
	Weights::MaterialWeights response{};
	response[0] = 6.0f;
	response[4] = 2.0f;
	response[Weights::Rigid] = 99.0f;  // rigid remains rigid
	REQUIRE(Weights::WeightedResponse(weights, response) == Approx(1.6f));
	response[4] = 0.0f;  // disabling dirt must not amplify snow
	REQUIRE(Weights::WeightedResponse(weights, response) == Approx(1.2f));
	const auto empty = Weights::Aggregate(std::array<std::uint8_t, 6>{}, kinds);
	REQUIRE(empty[Weights::Rigid] == 1.0f);
}

TEST_CASE("Object snow probes expire by submission frame and support displacement", "[snow-deformation]")
{
	REQUIRE(Math::ObjectProbeMatches(10, 22, 12, 0.5, 0.5, 0.5f));
	REQUIRE_FALSE(Math::ObjectProbeMatches(10, 23, 12, 0.0, 0.0, 0.0f));
	REQUIRE_FALSE(Math::ObjectProbeMatches(23, 22, 12, 0.0, 0.0, 0.0f));
	REQUIRE_FALSE(Math::ObjectProbeMatches(10, 11, 12, 0.8, 0.8, 0.0f));
	REQUIRE_FALSE(Math::ObjectProbeMatches(10, 11, 12, 0.0, 0.0, 1.1f));
	REQUIRE_FALSE(Math::ObjectProbeMatches(10, 11, 12, std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0f));
}

TEST_CASE("Soft ground retention respects material lifetime, rain, pause and disable", "[snow-deformation]")
{
	REQUIRE(Math::GroundKeep(240.0f, 3.0f, 0.0f, false, true, 720.0f) == Approx(0.1f).margin(1e-5f));
	REQUIRE(Math::GroundKeep(240.0f, 0.35f, 0.0f, true, true, 84.0f) == Approx(0.1f).margin(1e-5f));
	REQUIRE(Math::GroundKeep(240.0f, 0.35f, 1.0f, true, true, 1.0f) < Math::GroundKeep(240.0f, 0.35f, 0.0f, true, true, 1.0f));
	REQUIRE(Math::GroundKeep(240.0f, 3.0f, 1.0f, false, true, 1.0f) == Math::GroundKeep(240.0f, 3.0f, 0.0f, false, true, 1.0f));
	REQUIRE(Math::GroundKeep(240.0f, 1.0f, 0.0f, false, true, 0.0f) == 1.0f);
	REQUIRE(Math::GroundKeep(240.0f, 1.0f, 0.0f, false, false, 1.0f) == 0.0f);
}

TEST_CASE("A capsule gets one sample per diameter of length, within bounds", "[snow-deformation]")
{
	REQUIRE(Math::CapsuleSampleCount(0.0f, 2.0f, 4) == 1);
	REQUIRE(Math::CapsuleSampleCount(3.9f, 2.0f, 4) == 1);
	REQUIRE(Math::CapsuleSampleCount(8.0f, 2.0f, 4) == 2);
	REQUIRE(Math::CapsuleSampleCount(80.0f, 2.0f, 4) == 4);
	REQUIRE(Math::CapsuleSampleCount(80.0f, 0.0f, 4) == 4);
	REQUIRE(Math::CapsuleSampleCount(80.0f, 2.0f, 0) == 1);
}

TEST_CASE("Samples run from point A to point B, a lone sample at the middle", "[snow-deformation]")
{
	REQUIRE(Math::CapsuleSampleParameter(0, 1) == Approx(0.5f));
	REQUIRE(Math::CapsuleSampleParameter(0, 3) == Approx(0.0f));
	REQUIRE(Math::CapsuleSampleParameter(1, 3) == Approx(0.5f));
	REQUIRE(Math::CapsuleSampleParameter(2, 3) == Approx(1.0f));
}

TEST_CASE("Contact clipping preserves grounded segments and rejects airborne or buried limbs", "[snow-deformation]")
{
	float first = 0.0f, last = 0.0f;
	REQUIRE(Math::ClipContactInterval(0.0f, 10.0f, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.0f));
	REQUIRE(last == Approx(0.2f));
	REQUIRE(Math::ClipContactInterval(10.0f, 0.0f, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.8f));
	REQUIRE(last == Approx(1.0f));
	REQUIRE(Math::ClipContactInterval(0.0f, 0.0f, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.0f));
	REQUIRE(last == Approx(1.0f));
	REQUIRE_FALSE(Math::ClipContactInterval(3.0f, 12.0f, -32.0f, 2.0f, first, last));
	REQUIRE_FALSE(Math::ClipContactInterval(-50.0f, -40.0f, -32.0f, 2.0f, first, last));
	REQUIRE_FALSE(Math::ClipContactInterval(std::numeric_limits<float>::quiet_NaN(), 0.0f, -32.0f, 2.0f, first, last));
	REQUIRE(Math::ClipContactInterval(-40.0f, 10.0f, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.16f));
	REQUIRE(last == Approx(0.84f));
}

TEST_CASE("Contact clipping resolves tiny nonzero clearance changes at the boundary", "[snow-deformation]")
{
	const float above = 2.000000476837158f;
	const float below = 1.999999523162842f;
	float first = 0.0f, last = 1.0f;
	REQUIRE(Math::ClipContactInterval(above, below, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.5f));
	REQUIRE(last == Approx(1.0f));
	REQUIRE(Math::ClipContactInterval(below, above, -32.0f, 2.0f, first, last));
	REQUIRE(first == Approx(0.0f));
	REQUIRE(last == Approx(0.5f));
}

TEST_CASE("Capsule contact clipping intersects terrain clearance and reach", "[snow-deformation]")
{
	float first = 0.0f, last = 1.0f;
	REQUIRE(Math::ClipContactInterval(-40.0f, 24.0f, -32.0f, 2.0f, first, last));
	REQUIRE(Math::ClipContactReach(-40.0f, 24.0f, -16.0f, first, last));
	REQUIRE(first == Approx(8.0f / 64.0f));
	REQUIRE(last == Approx(24.0f / 64.0f));
	REQUIRE(Math::ClipContactInterval(24.0f, -40.0f, -32.0f, 2.0f, first, last));
	REQUIRE(Math::ClipContactReach(24.0f, -40.0f, -16.0f, first, last));
	REQUIRE(first == Approx(40.0f / 64.0f));
	REQUIRE(last == Approx(56.0f / 64.0f));
	REQUIRE_FALSE(Math::ClipContactReach(24.0f, 20.0f, -16.0f, first, last));
}

TEST_CASE("Root fallback contacts are limited to actors without collision shapes", "[snow-deformation]")
{
	REQUIRE(Math::ShouldEmitRootFallbackPrint(false, false));
	REQUIRE_FALSE(Math::ShouldEmitRootFallbackPrint(true, false));
	REQUIRE_FALSE(Math::ShouldEmitRootFallbackPrint(false, true));
	REQUIRE_FALSE(Math::ShouldEmitRootFallbackPrint(true, true));
}

TEST_CASE("Vertical capsules produce round contacts and horizontal capsules produce longer contacts", "[snow-deformation]")
{
	REQUIRE(Math::ContactHalfLength(3.0f, 0.0f) == Approx(3.0f));
	REQUIRE(Math::ContactHalfLength(3.0f, 2.0f) == Approx(4.0f));
	REQUIRE(Math::ContactHalfLength(3.0f, 20.0f) == Approx(13.0f));
}

TEST_CASE("A hand touches snow only between the underground limit and the snow surface", "[snow-deformation]")
{
	constexpr float radius = 2.0f;
	constexpr float land = 100.0f;
	constexpr float reach = 20.0f;
	constexpr float below = 32.0f;
	REQUIRE(Math::TouchesSnow(land + radius, radius, land, reach, below));
	REQUIRE(Math::TouchesSnow(land + radius + reach, radius, land, reach, below));
	REQUIRE_FALSE(Math::TouchesSnow(land + radius + reach + 0.5f, radius, land, reach, below));
	REQUIRE(Math::TouchesSnow(land + radius - below, radius, land, reach, below));
	REQUIRE_FALSE(Math::TouchesSnow(land + radius - below - 0.5f, radius, land, reach, below));
}

TEST_CASE("A held item is told from a hand by capsule length", "[snow-deformation]")
{
	REQUIRE_FALSE(Math::IsHeldItemCapsule(8.0f, 24.0f));
	REQUIRE_FALSE(Math::IsHeldItemCapsule(24.0f, 24.0f));
	REQUIRE(Math::IsHeldItemCapsule(70.0f, 24.0f));
}

TEST_CASE("A hand print covers the hand's wider ground extent and never shrinks below the minimum", "[snow-deformation]")
{
	REQUIRE(Math::BlobRadius(16.0f, 10.0f, 4.0f) == Approx(8.0f));
	REQUIRE(Math::BlobRadius(10.0f, 16.0f, 4.0f) == Approx(8.0f));
	REQUIRE(Math::BlobRadius(2.0f, 3.0f, 4.0f) == Approx(4.0f));
}

TEST_CASE("A hand brushes the snow only when it moves across the ground", "[snow-deformation]")
{
	REQUIRE_FALSE(Math::IsBrushing(0.0f, 0.0f, 0.25f));
	REQUIRE_FALSE(Math::IsBrushing(0.1f, 0.1f, 0.25f));
	REQUIRE(Math::IsBrushing(0.25f, 0.0f, 0.25f));
	REQUIRE(Math::IsBrushing(-0.2f, 0.2f, 0.25f));
}

TEST_CASE("Contact pressure is weight over footprint area and 0 when unknown", "[snow-deformation]")
{
	REQUIRE(Math::ContactPressure(10.0f, 4.0f) == Approx(2.5f));
	REQUIRE(Math::ContactPressure(0.0f, 4.0f) == 0.0f);
	REQUIRE(Math::ContactPressure(10.0f, 0.0f) == 0.0f);
}

TEST_CASE("Footprints follow the shape on the ground", "[snow-deformation]")
{
	REQUIRE(Math::CircleFootprint(2.0f) == Approx(4.0f * Math::Pi));
	REQUIRE(Math::BoxFootprint(30.0f, 4.0f) == Approx(480.0f));
	REQUIRE(Math::BoxFootprint(-1.0f, 4.0f) == 0.0f);
	REQUIRE(Math::CapsuleFootprint(60.0f, 3.0f) == Approx(6.0f * 66.0f));
	REQUIRE(Math::CapsuleFootprint(0.0f, 3.0f) == Approx(36.0f));
	REQUIRE(Math::BoxFootprint(30.0f, 4.0f) < Math::CircleFootprint(37.5f));
}

TEST_CASE("Weight scale runs from nothing for light bodies to a full print for heavy ones", "[snow-deformation]")
{
	constexpr float light = 0.01f;
	constexpr float heavy = 1.0f;
	REQUIRE(Math::WeightScale(0.0f, light, heavy) == Approx(1.0f));
	REQUIRE(Math::WeightScale(light * 0.1f, light, heavy) == Approx(0.0f));
	REQUIRE(Math::WeightScale(light, light, heavy) == Approx(0.0f));
	REQUIRE(Math::WeightScale(heavy, light, heavy) == Approx(1.0f));
	REQUIRE(Math::WeightScale(heavy * 10.0f, light, heavy) == Approx(1.0f));
	REQUIRE(Math::WeightScale(0.1f, light, heavy) == Approx(0.5f));
	REQUIRE(Math::WeightScale(0.05f, light, heavy) < Math::WeightScale(0.2f, light, heavy));
}

TEST_CASE("Drag grows with burial and never speeds an object up", "[snow-deformation]")
{
	REQUIRE(Math::SubmergedFraction(10.0f, 10.0f, 8.0f) == Approx(0.0f));
	REQUIRE(Math::SubmergedFraction(6.0f, 10.0f, 8.0f) == Approx(0.5f));
	REQUIRE(Math::SubmergedFraction(-5.0f, 10.0f, 8.0f) == Approx(1.0f));
	REQUIRE(Math::DragFactor(3.0f, 0.0f, 0.1f) == Approx(1.0f));
	REQUIRE(Math::DragFactor(3.0f, 1.0f, 0.1f) == Approx(std::exp(-0.3f)));
	REQUIRE(Math::DragFactor(3.0f, 1.0f, 0.1f) < Math::DragFactor(3.0f, 0.5f, 0.1f));
	REQUIRE(Math::DragFactor(-1.0f, 1.0f, 0.1f) == Approx(1.0f));
}

TEST_CASE("Light objects rest near the snow top and heavy ones at the ground", "[snow-deformation]")
{
	REQUIRE(Math::RestHeight(20.0f, 0.0f, 0.0f) == Approx(20.0f));
	REQUIRE(Math::RestHeight(20.0f, 0.0f, 1.0f) == Approx(0.0f));
	REQUIRE(Math::RestHeight(20.0f, 0.0f, 0.25f) == Approx(15.0f));
	REQUIRE(Math::RestHeight(20.0f, 12.0f, 0.0f) == Approx(8.0f));
	REQUIRE(Math::RestHeight(20.0f, 12.0f, 0.5f) == Approx(0.0f));
	REQUIRE(Math::RestHeight(20.0f, 50.0f, 0.0f) == Approx(0.0f));
	REQUIRE(Math::FloorRiseSpeed(-2.0f, 6.0f, 60.0f) == Approx(0.0f));
	REQUIRE(Math::FloorRiseSpeed(5.0f, 6.0f, 60.0f) == Approx(30.0f));
	REQUIRE(Math::FloorRiseSpeed(50.0f, 6.0f, 60.0f) == Approx(60.0f));
}

TEST_CASE("Wading slows a mover in proportion to leg burial", "[snow-deformation]")
{
	REQUIRE(Math::WadeSlowdown(0.0f, 40.0f, 0.5f) == Approx(0.0f));
	REQUIRE(Math::WadeSlowdown(20.0f, 40.0f, 0.5f) == Approx(0.25f));
	REQUIRE(Math::WadeSlowdown(80.0f, 40.0f, 0.5f) == Approx(0.5f));
	REQUIRE(Math::WadeSlowdown(-5.0f, 40.0f, 0.5f) == Approx(0.0f));
	REQUIRE(Math::WadeSlowdown(20.0f, 40.0f, 3.0f) == Approx(0.5f));
}

TEST_CASE("Cold adapted races are recognised by name", "[snow-deformation]")
{
	REQUIRE(Math::IsColdAdaptedName("Frost Troll"));
	REQUIRE(Math::IsColdAdaptedName("Frostbite Spider"));
	REQUIRE(Math::IsColdAdaptedName("Ice Wraith"));
	REQUIRE(Math::IsColdAdaptedName("snowy sabre cat"));
	REQUIRE(Math::IsColdAdaptedName("Draugr Ghost"));
	REQUIRE_FALSE(Math::IsColdAdaptedName("Nord"));
	REQUIRE_FALSE(Math::IsColdAdaptedName("Troll"));
	REQUIRE_FALSE(Math::IsColdAdaptedName("Sliceblade"));
	REQUIRE_FALSE(Math::IsColdAdaptedName(""));
}

TEST_CASE("An object presses fully on the ground and not at all above reach", "[snow-deformation]")
{
	REQUIRE(Math::ObjectPressFactor(0.0f, 20.0f) == Approx(1.0f));
	REQUIRE(Math::ObjectPressFactor(-5.0f, 20.0f) == Approx(1.0f));
	REQUIRE(Math::ObjectPressFactor(10.0f, 20.0f) == Approx(0.5f));
	REQUIRE(Math::ObjectPressFactor(20.0f, 20.0f) == Approx(0.0f));
	REQUIRE(Math::ObjectPressFactor(48.0f, 20.0f) == Approx(0.0f));
	REQUIRE(Math::ObjectPressFactor(1.0f, 0.0f) == Approx(0.0f));
}

TEST_CASE("A probe read gives the blanket under an object only while fresh", "[snow-deformation]")
{
	REQUIRE(Math::MeasuredBlanket(false, 0, 10, 12, 8.0f, 20.0f) == Approx(0.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 10, 12, 8.0f, 20.0f) == Approx(8.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 22, 12, 8.0f, 20.0f) == Approx(8.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 23, 12, 8.0f, 20.0f) == Approx(0.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 10, 12, 50.0f, 20.0f) == Approx(20.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 10, 12, -3.0f, 20.0f) == Approx(0.0f));
	REQUIRE(Math::MeasuredBlanket(true, 10, 10, 12, 8.0f, -1.0f) == Approx(0.0f));
}

TEST_CASE("An item with no fresh probe read is unmeasured, not bare ground", "[snow-deformation]")
{
	REQUIRE_FALSE(Math::HasFreshBlanket(false, 0, 10, 12));
	REQUIRE(Math::HasFreshBlanket(true, 10, 22, 12));
	REQUIRE_FALSE(Math::HasFreshBlanket(true, 10, 23, 12));
	REQUIRE(Math::HasFreshBlanket(true, 10, 10, 12));
	REQUIRE(Math::MeasuredBlanket(true, 10, 10, 12, 0.0f, 20.0f) == Approx(0.0f));
}

TEST_CASE("A float candidate holds its press until a positive read, then floats", "[snow-deformation]")
{
	constexpr float carve = 20.0f;
	constexpr float weightScale = 1.0f;
	constexpr float minWeightScale = 0.1f;
	constexpr uint64_t maxAge = 12;
	const auto noSnow = [&](bool a_hasSample, uint64_t a_sampleFrame, uint64_t a_frame, float a_raise) {
		return a_hasSample && Math::HasFreshBlanket(a_hasSample, a_sampleFrame, a_frame, maxAge) &&
		       Math::MeasuredBlanket(a_hasSample, a_sampleFrame, a_frame, maxAge, a_raise, carve) <= 0.0f;
	};

	REQUIRE(Math::ProbesSnow(true, carve, false, true));
	REQUIRE_FALSE(noSnow(false, 0, 1, 0.0f));
	REQUIRE(Math::PressesSnow(noSnow(false, 0, 1, 0.0f), weightScale, minWeightScale));
	REQUIRE_FALSE(Math::PressesSnow(noSnow(true, 1, 4, 0.0f), weightScale, minWeightScale));
	REQUIRE(Math::PressesSnow(noSnow(true, 1, 40, 8.0f), weightScale, minWeightScale));

	const float blanket = Math::MeasuredBlanket(true, 1, 4, maxAge, 8.0f, carve);
	const float rest = Math::RestHeight(blanket, 0.0f, 0.25f);
	REQUIRE_FALSE(noSnow(true, 1, 4, 8.0f));
	REQUIRE(rest > 1.0f);
	REQUIRE(Math::PressesSnow(false, 0.25f, minWeightScale));
	REQUIRE_FALSE(Math::PressesSnow(false, 0.05f, minWeightScale));
	REQUIRE(Math::ExternalDepression(2.0f, 2.0f) == Approx(0.0f));
	REQUIRE(Math::ExternalDepression(2.03f, 2.0f) == Approx(0.0f));
	REQUIRE(Math::ExternalDepression(6.0f, 2.0f) == Approx(6.0f));
	REQUIRE(Math::RestHeight(blanket, Math::ExternalDepression(2.0f, 2.0f), 0.25f) == Approx(rest));
	REQUIRE(Math::RestHeight(blanket, Math::ExternalDepression(6.0f, 2.0f), 0.25f) == Approx(Math::RestHeight(blanket, 6.0f, 0.25f)));

	constexpr float churn = 0.8f;
	const float sinkCap = blanket - rest;
	const float cappedDepth = Math::FloatingStampDepth(10.0f, sinkCap, churn);
	const float ownDent = Math::OwnStampDent(cappedDepth, churn, 0.0f);
	REQUIRE(ownDent == Approx(sinkCap));
	REQUIRE(Math::ExternalDepression(ownDent, ownDent) == Approx(0.0f));
	REQUIRE(Math::ExternalDepression(ownDent + 0.5f, ownDent) == Approx(ownDent + 0.5f));
	REQUIRE(Math::OwnStampDent(2.0f, churn, blanket) == Approx(2.0f * 1.8f + blanket));
}

TEST_CASE("Objects are probed only while gathering over carvable snow that needs a reading", "[snow-deformation]")
{
	REQUIRE(Math::ProbesSnow(true, 20.0f, true, false));
	REQUIRE(Math::ProbesSnow(true, 20.0f, false, true));
	REQUIRE_FALSE(Math::ProbesSnow(false, 20.0f, true, true));
	REQUIRE_FALSE(Math::ProbesSnow(true, 0.0f, true, true));
	REQUIRE_FALSE(Math::ProbesSnow(true, 20.0f, false, false));
}

TEST_CASE("A floated item is released once the snow under it is gone", "[snow-deformation]")
{
	REQUIRE(Math::RunsSnowPhysics(8.0f, false));
	REQUIRE(Math::RunsSnowPhysics(0.0f, true));
	REQUIRE_FALSE(Math::RunsSnowPhysics(0.0f, false));

	const float rest = Math::RestHeight(0.0f, 0.0f, 0.0f);
	REQUIRE(Math::ReleasesFloat(true, 15.0f, rest, 2.0f));
	REQUIRE_FALSE(Math::ReleasesFloat(true, 1.0f, rest, 2.0f));
	REQUIRE_FALSE(Math::ReleasesFloat(false, 15.0f, rest, 2.0f));
}

TEST_CASE("Bare ground has no rest height to float at", "[snow-deformation]")
{
	REQUIRE(Math::RestHeight(Math::MeasuredBlanket(true, 10, 10, 12, 0.0f, 20.0f), 0.0f, 0.0f) == Approx(0.0f));
	REQUIRE(Math::RestHeight(Math::MeasuredBlanket(true, 10, 10, 12, 20.0f, 20.0f), 0.0f, 0.0f) == Approx(20.0f));
	REQUIRE(Math::RestHeight(Math::MeasuredBlanket(true, 10, 10, 12, 10.0f, 20.0f), 0.0f, 0.0f) == Approx(10.0f));
}

TEST_CASE("A harder landing carves a deeper print up to a cap", "[snow-deformation]")
{
	REQUIRE(Math::ImpactDepthScale(0.0f, 400.0f, 2.0f) == Approx(1.0f));
	REQUIRE(Math::ImpactDepthScale(-50.0f, 400.0f, 2.0f) == Approx(1.0f));
	REQUIRE(Math::ImpactDepthScale(200.0f, 400.0f, 2.0f) == Approx(1.5f));
	REQUIRE(Math::ImpactDepthScale(400.0f, 400.0f, 2.0f) == Approx(2.0f));
	REQUIRE(Math::ImpactDepthScale(4000.0f, 400.0f, 2.0f) == Approx(2.0f));
	REQUIRE(Math::ImpactDepthScale(300.0f, 400.0f, 0.5f) == Approx(1.0f));
}

TEST_CASE("Print walls slump by elapsed time, not by frame count", "[snow-deformation]")
{
	REQUIRE(Math::ReposeStep(0.1f, 1.0f / 60.0f) == Approx(0.1f));
	REQUIRE(Math::ReposeStep(0.1f, 1.0f / 120.0f) == Approx(0.05f));
	REQUIRE(Math::ReposeStep(0.1f, 1.0f / 30.0f) == Approx(0.2f));
	REQUIRE(Math::ReposeStep(0.1f, 0.0f) == 0.0f);
	REQUIRE(Math::ReposeStep(0.1f, -1.0f) == 0.0f);
	REQUIRE(Math::ReposeStep(0.1f, 0.25f) == 1.0f);
}

TEST_CASE("Snowfall follows the weather transition", "[snow-deformation]")
{
	REQUIRE(Math::BlendSnowfall(false, true, 0.0f) == Approx(0.0f));
	REQUIRE(Math::BlendSnowfall(false, true, 0.25f) == Approx(0.25f));
	REQUIRE(Math::BlendSnowfall(false, true, 1.0f) == Approx(1.0f));
	REQUIRE(Math::BlendSnowfall(true, false, 0.25f) == Approx(0.75f));
	REQUIRE(Math::BlendSnowfall(true, true, 0.4f) == Approx(1.0f));
	REQUIRE(Math::BlendSnowfall(false, false, 0.4f) == Approx(0.0f));
	REQUIRE(Math::BlendSnowfall(false, true, -2.0f) == Approx(0.0f));
	REQUIRE(Math::BlendSnowfall(false, true, 3.0f) == Approx(1.0f));
	REQUIRE(Math::BlendSnowfall(false, true, std::numeric_limits<float>::quiet_NaN()) == Approx(1.0f));
}

TEST_CASE("Prints fill to a tenth over their lifetime, faster as snowfall grows", "[snow-deformation]")
{
	constexpr float lifetime = 240.0f;
	constexpr float refill = 0.05f;
	REQUIRE(std::pow(Math::KeepPerSecond(lifetime, refill, 0.0f), lifetime) == Approx(0.1f).epsilon(0.001));
	const float calm = Math::KeepPerSecond(lifetime, refill, 0.0f);
	REQUIRE(Math::KeepPerSecond(lifetime, refill, 0.5f) == Approx(calm * 0.975f));
	REQUIRE(Math::KeepPerSecond(lifetime, refill, 1.0f) == Approx(calm * 0.95f));
	REQUIRE(Math::KeepPerSecond(lifetime, refill, 4.0f) == Approx(calm * 0.95f));
}

TEST_CASE("Windward rounding softens steep banks without crossing open paths", "[snow-deformation][snow-transport]")
{
	struct Node
	{
		int x;
		unsigned links;
		float delta;
		float edge = 0.8f;
		int y = 0;
		unsigned reason = 0;
	};
	std::array<Node, 3> bank{ Node{ 0, 1, 18 }, Node{ 1, 3, 18 }, Node{ 2, 2, 6 } };
	auto height = [&](size_t i, float rounding) {
		return SnowBankTransition::centreDelta(bank.data(), bank[i], 1, 1, 1, rounding);
	};
	auto transfer = [&]() { return height(1, 2) - height(1, 3); };
	const auto strong = transfer();
	REQUIRE(strong > 0);
	REQUIRE(strong <= 1);
	REQUIRE(height(2, 3) > height(2, 2));
	REQUIRE(height(0, 3) + height(1, 3) + height(2, 3) == Approx(42));

	bank[2].edge = 0.2f;
	REQUIRE(transfer() > 0);
	REQUIRE(transfer() < strong);
	bank[2].edge = 0;
	REQUIRE(transfer() == 0);
	bank[2].edge = 0.8f;
	bank[2].links = 0;
	REQUIRE(transfer() == 0);
	bank[2].links = 2;
	bank[2].delta = 16;
	REQUIRE(transfer() == 0);
}

TEST_CASE("Mesh clearance checks the eight neighbours and never releases the centre", "[snow-deformation]")
{
	using namespace SnowMeshClearance;
	int calls = 0;
	const auto mask = CheckRing([&](int dx, int dy) {
		++calls;
		return dx != -1 || dy != 1;
	});
	REQUIRE(calls + 1 == kProbeCost);
	REQUIRE((mask & kChecked) != 0);
	REQUIRE((mask & Bit(0, 0)) == 0);
	REQUIRE((mask & Bit(-1, 1)) == 0);
	REQUIRE((mask & Bit(1, -1)) != 0);
	REQUIRE(CheckRing([](int, int) { return false; }) == kChecked);
	REQUIRE(CheckRing([](int, int) { return true; }) == 0x1ef + kChecked);
}

TEST_CASE("Mesh cap diagnostics respect shared corners, missing data and negative coordinates", "[snow-deformation]")
{
	using namespace SnowMeshClearance;
	using Land = std::array<float, 4>;
	const auto mask = CheckRing([](int, int) { return true; });
	Land left{ 100.0f, 0.0f, .25f, float(mask | (7u << kLayerShift)) };
	Land right{ 100.0f, 0.0f, .75f, 0.0f };
	const auto lookup = [&](int x, int y) -> const Land* {
		if (y || x < -1 || x > 0)
			return nullptr;
		return x == -1 ? &left : &right;
	};
	const auto centre = Inspect(-2, 0, lookup);
	REQUIRE(centre.known);
	REQUIRE(centre.cap == .25f);
	REQUIRE(centre.sources == 1);
	REQUIRE(centre.clear == 0);
	REQUIRE(centre.layer == 7);
	const auto mid = Inspect(-1, 0, lookup);
	REQUIRE(mid.cap == .5f);
	REQUIRE(mid.sources == 2);
	REQUIRE(mid.checked == 1);
	REQUIRE(mid.clear == 1);
	right[3] = float(mask);
	REQUIRE(Inspect(-1, 0, lookup).clear == 2);
	REQUIRE_FALSE(Inspect(-1, 1, lookup).known);
	left[1] = -1.0f;
	REQUIRE_FALSE(Inspect(-1, 0, lookup).known);
}

TEST_CASE("Mesh cap refresh keeps a confirmed ring until the replacement check is due", "[snow-deformation]")
{
	using namespace SnowMeshClearance;
	REQUIRE(NeedsCheck(2u << kLayerShift, 1, 1024));
	REQUIRE_FALSE(NeedsCheck(kChecked, 1023, 1024));
	REQUIRE_FALSE(NeedsCheck(kChecked | Bit(0, -1), 1023, 1024));
	REQUIRE(NeedsCheck(kChecked | Bit(1, 0), 1024, 1024));
}

TEST_CASE("Snow accumulation defaults and saved switches are independent", "[snow-deformation]")
{
	using Options = SnowTransport::Options;
	const auto defaults = Options::Load(nlohmann::json::object());
	REQUIRE(defaults.snowbanks);
	REQUIRE(defaults.groundDrift);
	REQUIRE(defaults.spindrift);
	const auto partial = Options::Load({ { "GroundDrift", false } });
	REQUIRE(partial.snowbanks);
	REQUIRE_FALSE(partial.groundDrift);
	REQUIRE(partial.spindrift);
	const auto mixed = Options::Load({ { "GroundDrift", "invalid" }, { "Spindrift", false } });
	REQUIRE(mixed.groundDrift);
	REQUIRE_FALSE(mixed.spindrift);
	REQUIRE(Options::Load(nullptr).Save() == defaults.Save());
	for (unsigned mask = 0; mask < 8; ++mask) {
		Options choice{ bool(mask & 1), bool(mask & 2), bool(mask & 4) };
		const auto saved = choice.Save();
		const auto loaded = Options::Load(saved);
		REQUIRE(saved.size() == 3);
		REQUIRE(loaded.snowbanks == choice.snowbanks);
		REQUIRE(loaded.groundDrift == choice.groundDrift);
		REQUIRE(loaded.spindrift == choice.spindrift);
		REQUIRE(loaded.NeedsGround() == bool(mask & 3));
	}
}
