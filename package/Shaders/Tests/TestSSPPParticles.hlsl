// HLSL Unit Tests for Screen Space Physical Particles spawn, resting, drag and height field math
#include "/Shaders/PhysicalSnow/SnowSparkle.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/Core/ParticleForces.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/Core/ParticleSpawnShape.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/Core/RestingGeometry.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/Flames/FlameCardMath.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/HeightFieldCollision.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/NativeParticles/NativeParticleBillboard.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/RadialCubeFaces.hlsli"
#include "/Shaders/ScreenSpacePhysicalParticles/SmokeVolume/SmokeVolumeMath.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

static const float kTolerance = 1e-4;
static const float kDensityTolerance = 0.15;
static const uint kSamples = 4096;
static const float3 kBoundsMin = float3(-100.0, -100.0, 10.0);
static const float3 kBoundsMax = float3(100.0, 100.0, 50.0);

static const uint RadialDepthAvailable = 1u;
static const float3 RadialOrigin = float3(0.0, 0.0, 100.0);
static const float RadialRange = 4096.0;
static const uint kRadialDimension = 256u;
static const float kCrateTop = 40.0;
static const float3 kCrateCenter = float3(200.0, 0.0, kCrateTop);
static const float kCrateHalfWidth = 30.0;
static const float kWallDistance = 100.0;

// Ray-traced stand-in for the captured cubemap: a floor at z = 0 with an optional crate top and wall.
struct RadialScene
{
	bool hasFloor;
	bool hasCrate;
	bool hasWall;

	void GetDimensions(out uint width, out uint height, out uint faces)
	{
		width = kRadialDimension;
		height = kRadialDimension;
		faces = 6u;
	}

	float Load(int4 texel)
	{
		const float2 xy = (float2(texel.xy) + 0.5) / kRadialDimension * float2(2, -2) + float2(-1, 1);
		const float3 ray = normalize(RadialForward[texel.z] + RadialRight[texel.z] * xy.x + RadialUp[texel.z] * xy.y);
		float nearest = 0.0;
		if (hasFloor && ray.z < 0.0)
			nearest = RadialOrigin.z / -ray.z;
		if (hasCrate && ray.z < 0.0) {
			const float hit = (RadialOrigin.z - kCrateTop) / -ray.z;
			if (all(abs(RadialOrigin.xy + ray.xy * hit - kCrateCenter.xy) <= kCrateHalfWidth))
				nearest = hit;
		}
		if (hasWall && ray.x > 0.0) {
			const float hit = kWallDistance / ray.x;
			nearest = nearest > 0.0 ? min(nearest, hit) : hit;
		}
		return nearest <= RadialRange ? nearest : 0.0;
	}
};
static RadialScene RadialDepth;
#include "/Shaders/ScreenSpacePhysicalParticles/RadialCollision.hlsli"

void SetRadialScene(bool hasFloor, bool hasCrate, bool hasWall)
{
	RadialDepth.hasFloor = hasFloor;
	RadialDepth.hasCrate = hasCrate;
	RadialDepth.hasWall = hasWall;
}

SSPPBurstRequest MakeSpawnRequest(uint shape)
{
	SSPPBurstRequest request = (SSPPBurstRequest)0;
	request.Seed = 1234u;
	request.SpawnShape = shape;
	return request;
}

/// @tags particles, spawn
[numthreads(1, 1, 1)] void TestSSPPViewSectorDensityDropsOnlyBehindTheView() {
	const float halfAngle = Math::PI / 4.0;
	const float innerFraction = 0.2;
	const float background = 0.25;
	SSPPBurstRequest request = MakeSpawnRequest(SSPP_EMITTER_SHAPE_VIEW_SECTOR);
	request.ShapeParameters = float4(0.0, halfAngle, innerFraction, background);

	uint inner = 0;
	uint ahead = 0;
	uint outsideBounds = 0;
	for (uint index = 0; index < kSamples; ++index) {
		const float3 position = SSPPBuildSpawnPosition(request, index, 0u, kBoundsMin, kBoundsMax);
		const float radius = length(position.xy) / kBoundsMax.x;
		outsideBounds += radius > 1.0 + kTolerance || position.z < kBoundsMin.z || position.z > kBoundsMax.z;
		if (radius < innerFraction)
			++inner;
		else if (abs(atan2(position.y, position.x)) <= halfAngle)
			++ahead;
	}

	const uint behind = kSamples - inner - ahead;
	const float innerArea = innerFraction * innerFraction;
	const float aheadArea = (1.0 - innerArea) * halfAngle / Math::PI;
	const float behindArea = 1.0 - innerArea - aheadArea;
	const float aheadDensity = ahead / aheadArea;
	ASSERT(AreEqual, outsideBounds, 0u);
	ASSERT(IsTrue, abs((inner / innerArea) / aheadDensity - 1.0) < kDensityTolerance);
	ASSERT(IsTrue, abs((behind / behindArea) / aheadDensity - background) < kDensityTolerance * background);
}

	/// @tags particles, spawn
	[numthreads(1, 1, 1)] void TestSSPPBoxAndCanopySpawnsStayInsideTheirBounds()
{
	uint outside = 0;
	for (uint index = 0; index < kSamples; ++index) {
		const uint shape = index % 2u == 0u ? SSPP_EMITTER_SHAPE_BOX : SSPP_EMITTER_SHAPE_CANOPY;
		const float3 position = SSPPBuildSpawnPosition(MakeSpawnRequest(shape), index, 0u, kBoundsMin, kBoundsMax);
		outside += any(position < kBoundsMin - kTolerance) || any(position > kBoundsMax + kTolerance);
	}
	ASSERT(AreEqual, outside, 0u);
}

/// @tags particles, spawn
[numthreads(1, 1, 1)] void TestSSPPPointSpawnsUseTheOrigin() {
	SSPPBurstRequest request = MakeSpawnRequest(0u);
	request.Origin = float3(1.0, 2.0, 3.0);
	const float3 position = SSPPBuildSpawnPosition(request, 7u, 1u, kBoundsMin, kBoundsMax);
	ASSERT(IsTrue, all(position == request.Origin));
}

	/// @tags particles, resting
	[numthreads(1, 1, 1)] void TestSSPPRestingBasisIsOrthonormalAndBarelyTilted()
{
	const float3 surface = normalize(float3(0.3, -0.2, 0.9));
	for (uint index = 0; index < 32; ++index) {
		const float seed = index / 32.0;
		float3 normal, right, up;
		SSPPRestingBasis(surface, seed, normal, right, up);
		ASSERT(IsTrue, abs(dot(normal, right)) < kTolerance && abs(dot(normal, up)) < kTolerance && abs(dot(right, up)) < kTolerance);
		ASSERT(IsTrue, abs(length(right) - 1.0) < kTolerance && abs(length(up) - 1.0) < kTolerance);
		ASSERT(IsTrue, abs(SSPPRestingTilt(seed)) <= SSPP_RESTING_MAXIMUM_TILT);
		ASSERT(IsTrue, dot(SSPPRestingNormal(surface, seed, false), surface) >= cos(SSPP_RESTING_MAXIMUM_TILT) - kTolerance);
		ASSERT(IsTrue, dot(SSPPRestingNormal(surface, seed, true), surface) > 1.0 - kTolerance);
	}
}

/// @tags particles, forces
[numthreads(1, 1, 1)] void TestSSPPDirectionalDragSolvesTheImplicitStep() {
	const float3 velocity = float3(10.0, -4.0, 7.0);
	const float3 diagonal = float3(2.0, 3.0, 4.0);
	const float3 offDiagonal = float3(0.5, -0.25, 0.75);
	const float elapsed = 0.1;
	const float3 result = SSPPApplyDirectionalDrag(velocity, diagonal, offDiagonal, elapsed);
	const float3x3 drag = float3x3(
		diagonal.x, offDiagonal.x, offDiagonal.y,
		offDiagonal.x, diagonal.y, offDiagonal.z,
		offDiagonal.y, offDiagonal.z, diagonal.z);
	const float3 restored = result + mul(drag, result) * elapsed;
	ASSERT(IsTrue, all(abs(restored - velocity) < kTolerance));
	ASSERT(IsTrue, length(result) < length(velocity));
}

	/// @tags particles, forces
	[numthreads(1, 1, 1)] void TestSSPPSubstepsFollowElapsedTimeWithinTheirLimits()
{
	ASSERT(AreEqual, SSPPSubstepCount(0.0), 1u);
	ASSERT(AreEqual, SSPPSubstepCount(0.02), 3u);
	ASSERT(AreEqual, SSPPSubstepCount(1.0), SSPP_MAXIMUM_SUBSTEPS);
}

/// @tags particles, heightfield
[numthreads(1, 1, 1)] void TestSSPPHeightFieldSlopeTakesTheGentlerMatchingSide() {
	ASSERT(AreEqual, SSPP_LimitedHeightFieldSlope(0.0, 2.0, 7.0), 2.0);
	ASSERT(AreEqual, SSPP_LimitedHeightFieldSlope(7.0, 2.0, 0.0), -2.0);
	ASSERT(AreEqual, SSPP_LimitedHeightFieldSlope(0.0, 5.0, 1.0), 0.0);
	ASSERT(AreEqual, SSPP_LimitedHeightFieldSlope(SSPP_MISSING_HEIGHT, 2.0, 7.0), 0.0);
	ASSERT(IsTrue, SSPP_HeightFieldSlopeSupports(2.0, 3.0));
	ASSERT(IsFalse, SSPP_HeightFieldSlopeSupports(2.0, 1.0));
	ASSERT(IsFalse, SSPP_HeightFieldSlopeSupports(0.0, 1.0));
}

	/// @tags particles, heightfield
	[numthreads(1, 1, 1)] void TestSSPPHeightFieldPixelsGrowEastAndSouth()
{
	const float2 center = float2(1000.0, 2000.0);
	ASSERT(IsTrue, all(SSPP_HeightFieldPixel(float2(901.0, 2099.0), center, 100.0, 10.0) == int2(0, 0)));
	ASSERT(IsTrue, all(SSPP_HeightFieldPixel(float2(1099.0, 1901.0), center, 100.0, 10.0) == int2(19, 19)));
	ASSERT(IsTrue, all(SSPP_HeightFieldPixel(float2(899.0, 2101.0), center, 100.0, 10.0) == int2(-1, -1)));
}

/// @tags particles, snow
[numthreads(1, 1, 1)] void TestSnowGlintPeaksWhenFacetMirrorsLight() {
	const float3 light = normalize(float3(0.3, 0.2, 0.9));
	const float3 viewRay = normalize(float3(0.7, -0.4, 0.1));
	const float3 mirror = normalize(light - viewRay);
	ASSERT(IsTrue, abs(SnowSparkle::FacetGlint(mirror, viewRay, light, 1.0) - SnowSparkle::FacetPeak) < 1e-2);
	ASSERT(IsTrue, abs(SnowSparkle::FacetGlint(-mirror, viewRay, light, 1.0) - SnowSparkle::FacetPeak) < 1e-2);
	ASSERT(IsTrue, SnowSparkle::FacetGlint(normalize(cross(mirror, viewRay)), viewRay, light, 1.0) < 1e-2);
	ASSERT(IsTrue, isfinite(SnowSparkle::FacetGlint(mirror, light, light, 1.0)));
	ASSERT(AreEqual, SnowSparkle::FacetGlint(mirror, viewRay, light, 0.0), 0.0);
	ASSERT(IsTrue, abs(SnowSparkle::FacetGlint(mirror, viewRay, light, 2.0) - 2.0 * SnowSparkle::FacetPeak) < 1e-2);
}

	/// @tags particles, snow
	[numthreads(1, 1, 1)] void TestSnowForwardScatterAveragesToOne()
{
	const uint steps = 256;
	float sum = 0;
	for (uint i = 0; i < steps; ++i) {
		float cosine = (i + 0.5) / steps * 2.0 - 1.0;
		sum += SnowSparkle::ForwardScatter(float3(sqrt(1.0 - cosine * cosine), 0, cosine), float3(0, 0, 1), 1.0);
	}
	ASSERT(IsTrue, abs(sum / steps - 1.0) < 1e-2);
	ASSERT(IsTrue, SnowSparkle::ForwardScatter(float3(0, 0, 1), float3(0, 0, 1), 1.0) > 2.0);
	ASSERT(AreEqual, SnowSparkle::ForwardScatter(float3(0, 0, 1), float3(0, 0, 1), 0.0), 1.0);
}

/// @tags particles, snow
[numthreads(1, 1, 1)] void TestSnowFacetNormalTumblesAtUnitLength() {
	for (uint i = 0; i < 16; ++i) {
		const float3 facet = SnowSparkle::FacetNormal(i / 16.0, i * 1.1);
		ASSERT(IsTrue, abs(length(facet) - 1.0) < 1e-4);
		ASSERT(IsTrue, distance(facet, SnowSparkle::FacetNormal(i / 16.0, i * 1.1 + 0.5)) > 0.1);
		ASSERT(IsTrue, distance(facet, SnowSparkle::FacetNormal((i + 0.5) / 16.0, i * 1.1)) > 1e-3);
	}
}

	/// @tags particles, resting
	[numthreads(1, 1, 1)] void TestSSPPRestingSupportIsMissingOnlyWhenTheCaptureShowsIt()
{
	const float3 up = float3(0.0, 0.0, 1.0);
	const float offset = 1.0;
	SetRadialScene(true, true, false);
	ASSERT(IsFalse, RadialSupportMissing(kCrateCenter, up, offset));
	SetRadialScene(true, false, false);
	ASSERT(IsTrue, RadialSupportMissing(kCrateCenter, up, offset));
	ASSERT(IsFalse, RadialSupportMissing(float3(2000.0, 0.0, 0.0), up, offset));
	SetRadialScene(true, false, true);
	ASSERT(IsFalse, RadialSupportMissing(float3(200.0, 0.0, 160.0), up, offset));
	SetRadialScene(false, false, false);
	ASSERT(IsFalse, RadialSupportMissing(kCrateCenter, up, offset));
}

/// @tags particles, vr
[numthreads(1, 1, 1)] void TestNativeUprightCardIgnoresHeadRotation() {
	const float3 fromViewer = float3(30.0, 400.0, -120.0);
	const float3 level = NativeUprightRight(fromViewer, float3(1.0, 0.0, 0.0));
	const float3 turned = NativeUprightRight(fromViewer, normalize(float3(-0.4, 0.7, 0.6)));
	ASSERT(IsTrue, distance(level, turned) < kTolerance);
	ASSERT(IsTrue, abs(length(level) - 1.0) < kTolerance);
	ASSERT(IsTrue, abs(dot(level, fromViewer)) < kTolerance * length(fromViewer));
	ASSERT(AreEqual, level.z, 0.0);
	ASSERT(IsTrue, NativeUprightRight(float3(0.0, 1.0, 0.0), float3(0.0, 1.0, 0.0)).x > 0.0);
}

	/// @tags particles, vr
	[numthreads(1, 1, 1)] void TestNativeUprightCardStaysUsableOverhead()
{
	const float3 right = NativeUprightRight(float3(0.0, 0.0, 250.0), normalize(float3(0.6, 0.8, 0.3)));
	ASSERT(IsTrue, distance(right, float3(0.6, 0.8, 0.0)) < kTolerance);
	ASSERT(IsFalse, any(isnan(NativeUprightRight(float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 1.0)))));
}

/// @tags sspp, smoke
/// A ray from outside or along a face enters and leaves at the box ends, and one from inside starts at the viewer.
[numthreads(1, 1, 1)] void TestSmokeBoxIntervalFromOutsideAndInside() {
	const float3 boxMin = float3(10.0f, -5.0f, -5.0f);
	const float3 boxMax = float3(30.0f, 5.0f, 5.0f);
	const float2 outside = SmokeVolume::BoxInterval(0.0f.xxx, float3(1.0f, 0.0f, 0.0f), boxMin, boxMax);
	ASSERT(IsTrue, abs(outside.x - 10.0f) < kTolerance);
	ASSERT(IsTrue, abs(outside.y - 30.0f) < kTolerance);
	const float2 inside = SmokeVolume::BoxInterval(float3(20.0f, 0.0f, 0.0f), float3(-1.0f, 0.0f, 0.0f), boxMin, boxMax);
	ASSERT(IsTrue, inside.x == 0.0f);
	ASSERT(IsTrue, abs(inside.y - 10.0f) < kTolerance);
	const float2 alongFace = SmokeVolume::BoxInterval(float3(0.0f, -5.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), boxMin, boxMax);
	ASSERT(IsTrue, abs(alongFace.x - 10.0f) < kTolerance);
	ASSERT(IsTrue, abs(alongFace.y - 30.0f) < kTolerance);
}

	/// @tags sspp, smoke
	/// Rays that miss, point away or run parallel outside the box give an empty interval.
	[numthreads(1, 1, 1)] void TestSmokeBoxIntervalMisses()
{
	const float3 boxMin = float3(10.0f, -5.0f, -5.0f);
	const float3 boxMax = float3(30.0f, 5.0f, 5.0f);
	const float2 away = SmokeVolume::BoxInterval(0.0f.xxx, float3(-1.0f, 0.0f, 0.0f), boxMin, boxMax);
	ASSERT(IsTrue, away.x >= away.y);
	const float2 parallel = SmokeVolume::BoxInterval(float3(0.0f, 6.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), boxMin, boxMax);
	ASSERT(IsTrue, parallel.x >= parallel.y);
	const float2 beside = SmokeVolume::BoxInterval(0.0f.xxx, normalize(float3(1.0f, 1.0f, 0.0f)), boxMin, boxMax);
	ASSERT(IsTrue, beside.x >= beside.y);
}

/// @tags sspp, smoke
/// Smoke thins only between the eye and the fade distance, and a zero distance leaves it whole.
[numthreads(1, 1, 1)] void TestSmokeNearFade() {
	ASSERT(AreEqual, SmokeVolume::NearFade(0.0f, 96.0f), 0.0f);
	ASSERT(AreEqual, SmokeVolume::NearFade(48.0f, 96.0f), 0.5f);
	ASSERT(AreEqual, SmokeVolume::NearFade(300.0f, 96.0f), 1.0f);
	ASSERT(AreEqual, SmokeVolume::NearFade(1.0f, 0.0f), 1.0f);
}

	/// @tags sspp, smoke
	/// Looking through the middle of a puff absorbs the opacity of the sprite it replaces, whatever its size.
	[numthreads(1, 1, 1)] void TestSmokePuffKeepsSpriteOpacity()
{
	static const uint kSteps = 512u;
	const float opacities[3] = { 0.1f, 0.5f, 0.9f };
	const float radii[3] = { 6.0f, 12.0f, 48.0f };
	for (uint index = 0; index < 3; ++index) {
		const float extinction = SmokeVolume::PuffExtinction(opacities[index], radii[index]);
		const float stepLength = 2.0f * radii[index] / kSteps;
		float optical = 0.0f;
		for (uint step = 0; step < kSteps; ++step) {
			const float r = (step + 0.5f) / kSteps * 2.0f - 1.0f;
			optical += extinction * (1.0f - r * r) * (1.0f - r * r) * stepLength;
		}
		ASSERT(IsTrue, abs(1.0f - exp(-optical) - opacities[index]) < 0.001f);
	}
}

/// @tags sspp, flames
/// A flame's picture stands upright on its card, and the game's rotation turns it clockwise.
[numthreads(1, 1, 1)] void TestFlamePictureStandsUpright() {
	const float2 topLeft = float2(-1.0f, 1.0f);
	const float4 frame = float4(0.25f, 0.25f, 0.5f, 0.5f);
	ASSERT(IsTrue, all(abs(FlameCards::PictureUV(topLeft, frame) - float2(0.25f, 0.5f)) < 1e-6f));
	ASSERT(IsTrue, all(abs(FlameCards::PictureUV(-topLeft, frame) - float2(0.5f, 1.0f)) < 1e-6f));
	const float2 quarterTurn = float2(0.0f, 1.0f);
	ASSERT(IsTrue, all(abs(FlameCards::TurnCorner(float2(0.0f, 1.0f), quarterTurn) - float2(1.0f, 0.0f)) < 1e-6f));
}

	/// @tags sspp, flames
	/// Stretched sprites keep their width, grow by the aspect their speed gives them, and lean along their movement when asked to.
	[numthreads(1, 1, 1)] void TestStretchedSpriteFollowsItsSpeed()
{
	const uint kAlongMovement = 1u;
	const uint kBySpeed = 2u;
	const float2 aspects = float2(1.0f, 0.5f);
	const float2 speeds = float2(10.0f, 30.0f);
	const float2 corner = float2(1.0f, 1.0f);
	ASSERT(IsTrue, all(abs(NativeBillboardOffset(corner, float2(0.0f, 5.0f), 0.0f, kBySpeed, aspects, speeds) - float2(1.0f, 1.0f)) < 1e-5f));
	ASSERT(IsTrue, all(abs(NativeBillboardOffset(corner, float2(0.0f, 20.0f), 0.0f, kBySpeed, aspects, speeds) - float2(1.0f, 1.0f / 0.75f)) < 1e-5f));
	ASSERT(IsTrue, all(abs(NativeBillboardOffset(corner, float2(40.0f, 0.0f), 0.0f, kBySpeed, aspects, speeds) - float2(1.0f, 2.0f)) < 1e-5f));
	ASSERT(IsTrue, all(abs(NativeBillboardOffset(corner, float2(40.0f, 0.0f), 0.0f, kBySpeed | kAlongMovement, aspects, speeds) - float2(2.0f, -1.0f)) < 1e-5f));
	ASSERT(IsTrue, all(abs(NativeBillboardOffset(corner, 0.0f.xx, 0.0f, kAlongMovement, aspects, speeds) - float2(1.0f, 1.0f)) < 1e-5f));
}

/// @tags sspp, flames
/// The cards of a flame together cover as much as one sprite facing the viewer, from every direction.
[numthreads(1, 1, 1)] void TestFlameCardsKeepTheirLightFromEverySide() {
	const float3 views[4] = { float3(1.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, -1.0f), float3(0.6f, -0.8f, 0.0f), float3(-0.48f, 0.6f, 0.64f) };
	for (uint index = 0; index < 4; ++index)
		ASSERT(IsTrue, abs(dot(FlameCards::CardShares(views[index]), abs(views[index])) - 1.0f) < 1e-4f);
	ASSERT(IsTrue, abs(FlameCards::CardShares(views[0]).x - 1.0f) < 1e-4f);
	ASSERT(AreEqual, FlameCards::CardShares(views[0]).z, 0.0f);
}

	/// @tags sspp, flames
	/// Cards that share a flame let through as much of the scene as its sprite did.
	[numthreads(1, 1, 1)] void TestFlameCardOpacityAddsUp()
{
	const float through = (1.0f - FlameCards::CardOpacity(0.6f, 0.3f, false)) * (1.0f - FlameCards::CardOpacity(0.6f, 0.7f, false));
	ASSERT(IsTrue, abs(through - 0.4f) < 1e-4f);
	ASSERT(AreEqual, FlameCards::CardOpacity(0.0f, 0.5f, false), 0.0f);
	const float added = FlameCards::CardOpacity(0.6f, 0.3f, true) + FlameCards::CardOpacity(0.6f, 0.7f, true);
	ASSERT(IsTrue, abs(added - 0.6f) < 1e-4f);
}

/// @tags sspp, smoke
/// Smoke ends at the ceiling and is whole half a radius below it.
[numthreads(1, 1, 1)] void TestSmokeRoofFade() {
	ASSERT(AreEqual, SmokeVolume::RoofFade(-5.0f, 20.0f), 0.0f);
	ASSERT(AreEqual, SmokeVolume::RoofFade(0.0f, 20.0f), 0.0f);
	ASSERT(IsTrue, abs(SmokeVolume::RoofFade(5.0f, 20.0f) - 0.5f) < 0.001f);
	ASSERT(AreEqual, SmokeVolume::RoofFade(10.0f, 20.0f), 1.0f);
	ASSERT(AreEqual, SmokeVolume::RoofFade(3.0e38f, 20.0f), 1.0f);
}
