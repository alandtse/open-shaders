// HLSL Unit Tests for ScreenSpaceGI/PositionReconstruction.hlsli
#include "/Shaders/ScreenSpaceGI/PositionReconstruction.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

namespace TestConstants
{
	// VR eye projection with unit x/y scale: the CPU uploads Mul = (2 / P00 * 2, -2 / P11), Add = (-1 / P00, 1 / P11).
	static const float2 SBS_NDC_TO_VIEW_MUL = float2(4.0, -2.0);
	static const float2 NDC_TO_VIEW_ADD = float2(-1.0, 1.0);

	// SSGI accepts a history tap when the world-space delta stays under this fraction of the depth.
	static const float DEPTH_DISOCCLUSION = 0.1;

	static const float DEPTH = 700.0;
	static const float EXACT_TOLERANCE = 0.002;
}

/// World-space delta between the same static surface seen before and after a yaw of `yawRadians`, as a fraction of depth.
float StaticSurfaceDeltaFraction(const float eyeNdcX, const float yawRadians, const bool sideBySideScaled)
{
	const float c = cos(yawRadians);
	const float s = sin(yawRadians);

	const float3 prevView = float3(eyeNdcX * TestConstants::DEPTH, 0, TestConstants::DEPTH);
	const float3 currView = float3(c * prevView.x + s * prevView.z, 0, -s * prevView.x + c * prevView.z);

	// The game hands the shader eye-local screen positions in [0, 1].
	const float2 prevScreen = float2(prevView.x / prevView.z * 0.5 + 0.5, 0.5);
	const float2 currScreen = float2(currView.x / currView.z * 0.5 + 0.5, 0.5);

	const float3 prevPos = SSGIPosition::ScreenToViewEyeLocal(prevScreen, prevView.z, TestConstants::SBS_NDC_TO_VIEW_MUL, TestConstants::NDC_TO_VIEW_ADD, sideBySideScaled);
	const float3 currViewPos = SSGIPosition::ScreenToViewEyeLocal(currScreen, currView.z, TestConstants::SBS_NDC_TO_VIEW_MUL, TestConstants::NDC_TO_VIEW_ADD, sideBySideScaled);
	const float3 currPos = float3(c * currViewPos.x - s * currViewPos.z, 0, s * currViewPos.x + c * currViewPos.z);

	return length(currPos - prevPos) / TestConstants::DEPTH;
}

/// Largest screen-position error after rebuilding a view-space position and projecting it back with the unit eye projection.
float MaxProjectionRoundTripError(const bool sideBySideScaled)
{
	const float screenXs[5] = { 0.05, 0.25, 0.5, 0.75, 0.95 };
	const float screenYs[3] = { 0.1, 0.5, 0.9 };
	float maxError = 0.0;
	[unroll] for (uint xIndex = 0; xIndex < 5; ++xIndex)
	{
		[unroll] for (uint yIndex = 0; yIndex < 3; ++yIndex)
		{
			const float2 screenPos = float2(screenXs[xIndex], screenYs[yIndex]);
			const float3 viewPos = SSGIPosition::ScreenToViewEyeLocal(screenPos, TestConstants::DEPTH, TestConstants::SBS_NDC_TO_VIEW_MUL, TestConstants::NDC_TO_VIEW_ADD, sideBySideScaled);
			const float2 projected = float2(viewPos.x / viewPos.z * 0.5 + 0.5, 0.5 - viewPos.y / viewPos.z * 0.5);
			maxError = max(maxError, length(projected - screenPos));
		}
	}
	return maxError;
}

/// @tags ssgi, vr
/// A rebuilt position must project back to the eye-local pixel it came from.
[numthreads(1, 1, 1)] void TestEyeLocalPositionProjectsBackToSamePixel() {
	ASSERT(IsTrue, MaxProjectionRoundTripError(true) < TestConstants::EXACT_TOLERANCE);
}

	/// @tags ssgi, vr
	/// The doubled side-by-side scale puts the eye centre off-axis, so positions no longer project back.
	[numthreads(1, 1, 1)] void TestDoubledScaleDoesNotProjectBackToSamePixel()
{
	ASSERT(IsTrue, MaxProjectionRoundTripError(false) > 0.1);
}

/// @tags ssgi, vr
[numthreads(1, 1, 1)] void TestEyeLocalMulHalvesOnlyX() {
	const float2 mul = SSGIPosition::EyeLocalNDCToViewMul(TestConstants::SBS_NDC_TO_VIEW_MUL, true);
	ASSERT(IsTrue, abs(mul.x - 2.0) < 0.0001);
	ASSERT(IsTrue, abs(mul.y - (-2.0)) < 0.0001);
}

	/// @tags ssgi, flat
	[numthreads(1, 1, 1)] void TestEyeLocalMulUnchangedWhenNotSideBySide()
{
	const float2 mul = SSGIPosition::EyeLocalNDCToViewMul(float2(2.0, -2.0), false);
	ASSERT(IsTrue, abs(mul.x - 2.0) < 0.0001);
	ASSERT(IsTrue, abs(mul.y - (-2.0)) < 0.0001);
}

/// @tags ssgi, vr, reprojection
/// A static surface must reconstruct to the same world position across head yaw anywhere in the eye.
[numthreads(1, 1, 1)] void TestStaticSurfaceKeepsWorldPositionUnderYaw() {
	const float yawsDegrees[4] = { 1.0, 3.0, 6.0, 10.0 };
	const float ndcX[7] = { -0.8, -0.5, -0.2, 0.0, 0.2, 0.5, 0.8 };
	[unroll] for (uint yawIndex = 0; yawIndex < 4; ++yawIndex)
	{
		[unroll] for (uint xIndex = 0; xIndex < 7; ++xIndex)
		{
			const float delta = StaticSurfaceDeltaFraction(ndcX[xIndex], radians(yawsDegrees[yawIndex]), true);
			ASSERT(IsTrue, delta < TestConstants::EXACT_TOLERANCE);
		}
	}
}

	/// @tags ssgi, vr, reprojection
	/// Reconstructing eye-local positions with the doubled x scale breaks the history test at head-turn angles.
	[numthreads(1, 1, 1)] void TestDoubledScaleRejectsStaticSurfaceUnderYaw()
{
	ASSERT(IsTrue, StaticSurfaceDeltaFraction(0.5, radians(10.0), false) > TestConstants::DEPTH_DISOCCLUSION);
}
