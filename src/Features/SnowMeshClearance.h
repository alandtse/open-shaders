#pragma once

#include <cstdint>

namespace SnowMeshClearance
{
	// LandGrid.w stores an exact integer. Bits 0..8 follow the 3x3 footprint in
	// row order. The coarse centre (bit 4) can never be released by a probe.
	constexpr uint32_t kChecked = 1u << 9;
	constexpr uint32_t kProbeCost = 9;  // repeat the centre and check eight neighbours
	// Mirrors STLandClearanceRowStride in SnowTransportLayout.hlsli.
	constexpr int32_t kRowStride = 3;

	constexpr int32_t kRadius = 16;

	constexpr bool NeedsCheck(uint32_t a_info, uint64_t a_age, uint64_t a_refresh)
	{
		return !(a_info & kChecked) || a_age >= a_refresh;
	}

	constexpr uint32_t Bit(int a_dx, int a_dy)
	{
		return 1u << ((a_dy + 1) * kRowStride + a_dx + 1);
	}

	template <class Probe>
	uint32_t CheckRing(Probe&& a_clear)
	{
		uint32_t mask = kChecked;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx)
				if ((dx || dy) && a_clear(dx, dy))
					mask |= Bit(dx, dy);
		return mask;
	}
}
