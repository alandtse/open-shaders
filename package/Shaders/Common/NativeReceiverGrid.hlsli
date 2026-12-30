#ifndef NATIVE_RECEIVER_GRID_HLSLI
#define NATIVE_RECEIVER_GRID_HLSLI

#ifdef __cplusplus
namespace DX12Native
{
#	define GRID_CONST inline constexpr
#	define GRID_FUNC inline constexpr
#	define GRID_UINT unsigned
#else
#	define GRID_CONST static const
#	define GRID_FUNC
#	define GRID_UINT uint
#endif
	GRID_CONST GRID_UINT kIlluminationScale = 2u;
	GRID_CONST GRID_UINT kDiffuseLane = 0u;
	GRID_CONST GRID_UINT kReflectionLane = 1u;
	GRID_CONST GRID_UINT kShadowLane = 3u;
	GRID_CONST GRID_UINT kQuarterPhases = kIlluminationScale * kIlluminationScale;
	GRID_CONST GRID_UINT kCheckerPhases = 2u;

	/** @brief Keep the final partial block at odd internal render sizes. */
	GRID_FUNC GRID_UINT ReceiverExtent(GRID_UINT pixels)
	{
		return (pixels + kIlluminationScale - 1u) / kIlluminationScale;
	}

	// GI and AO must pick the same quarter pixel even when only one signal is checkerboarded.
	GRID_FUNC GRID_UINT QuarterLane(GRID_UINT frame, bool checker, GRID_UINT lane)
	{
		const GRID_UINT phase = (checker && lane != kDiffuseLane ? frame / kCheckerPhases : frame) % kQuarterPhases;
		return (phase ^ (phase >> 1u)) ^ lane;
	}

	GRID_FUNC GRID_UINT QuarterCoordinate(GRID_UINT cell, GRID_UINT offset, GRID_UINT extent)
	{
		const GRID_UINT base = cell * kIlluminationScale;
		return base + (base + 1u < extent ? offset : 0u);
	}

	/** @brief Match indirect trace eligibility to the sample centers used by reconstruction. */
	GRID_FUNC bool TraceSample(GRID_UINT x, GRID_UINT y, GRID_UINT width, GRID_UINT height,
		GRID_UINT frame, bool quarter, bool checker, GRID_UINT lane)
	{
		const GRID_UINT stride = quarter ? kIlluminationScale : 1u;
		const GRID_UINT cx = x / stride, cy = y / stride;
		const GRID_UINT parity = quarter && lane == kDiffuseLane ? frame ^ (frame / kQuarterPhases) : frame;
		if (checker && (cx + cy + parity + (lane == kReflectionLane ? 1u : 0u)) % kCheckerPhases != 0u)
			return false;
		const GRID_UINT sampleLane = QuarterLane(frame, checker, lane);
		return !quarter || (x == QuarterCoordinate(cx, sampleLane % kIlluminationScale, width) &&
							   y == QuarterCoordinate(cy, sampleLane / kIlluminationScale, height));
	}
#ifdef __cplusplus
}
#else
uint2 QuarterOffset(uint frame, bool checker, uint lane)
{
	const uint sampleLane = QuarterLane(frame, checker, lane);
	return uint2(sampleLane % kIlluminationScale, sampleLane / kIlluminationScale);
}
#endif
#undef GRID_CONST
#undef GRID_FUNC
#undef GRID_UINT
#endif
