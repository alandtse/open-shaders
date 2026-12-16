#ifndef COMMON_EXTENDED_HORIZON_HLSLI
#define COMMON_EXTENDED_HORIZON_HLSLI

#include "Common/SharedData.hlsli"

namespace ExtendedHorizon
{
	// The same shaders serve all worldspaces, including those without a usable LOD water mesh.
	bool Enabled()
	{
		return SharedData::extendedHorizonSettings.farWaterDistance > 0.0;
	}

	// Depth (z/w) that water folded back from beyond the far clip plane lands at: eight
	// depth quanta inside the far plane, exactly representable in both D24 and D32F
	// buffers - behind everything the scene rendered, in front of the depth clear.
	static const float FoldedDepthStandard = 1.0 - 8.0 / 16777216.0;
	static const float FoldedDepthReversed = 8.0 / 16777216.0;

	// Scene depth at or beyond this counts as "nothing rendered behind the water": the
	// clear value, folded far water, or a depth-biased skirt tile.
#ifdef REVERSE_Z
	static const float EmptyDepthThreshold = 64.0 / 16777216.0;
#else
	static const float EmptyDepthThreshold = 1.0 - 64.0 / 16777216.0;
#endif

	// Standard-convention depth above this is the depth clear, so open sky. It sits between
	// the folded depth and the clear: far water near the far plane never reads as sky.
	static const float SkyDepthThreshold = 1.0 - 4.0 / 16777216.0;

	/** @brief Whether a native scene depth has nothing rendered behind the water. */
	bool IsEmptyDepth(float depth)
	{
#ifdef REVERSE_Z
		return depth <= EmptyDepthThreshold;
#else
		return depth >= EmptyDepthThreshold;
#endif
	}
}

#endif
