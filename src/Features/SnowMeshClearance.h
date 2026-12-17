#pragma once

#include <cstdint>

namespace SnowMeshClearance
{
	// LandGrid.w stores an exact integer. Bits 0..8 follow the 3x3 footprint in
	// row order. The coarse centre (bit 4) can never be released by a probe.
	constexpr uint32_t kChecked = 1u << 9;
	constexpr uint32_t kLayerShift = 10;
	constexpr uint32_t kProbeCost = 9;  // repeat the centre and check eight neighbours

	constexpr int32_t kRadius = 16;

	constexpr bool NeedsCheck(uint32_t a_info, uint64_t a_age, uint64_t a_refresh)
	{
		return !(a_info & kChecked) || a_age >= a_refresh;
	}

	constexpr uint32_t Bit(int a_dx, int a_dy)
	{
		return 1u << ((a_dy + 1) * 3 + a_dx + 1);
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

	struct Sample
	{
		float cap = 1.0f;
		uint32_t sources = 0;
		uint32_t checked = 0;
		uint32_t clear = 0;
		uint32_t layer = 0;
		bool known = true;
	};

	// Inspect only nonzero bilinear contributors, including on negative coordinates.
	template <class Lookup>
	Sample Inspect(int32_t a_x, int32_t a_y, Lookup&& a_lookup)
	{
		Sample sample;
		const int fx = a_x & 1;
		const int fy = a_y & 1;
		const float weight = 1.0f / ((1 + fx) * (1 + fy));
		for (int y = 0; y <= fy; ++y) {
			for (int x = 0; x <= fx; ++x) {
				const auto* land = a_lookup((a_x - fx) / 2 + x, (a_y - fy) / 2 + y);
				if (!land || (*land)[1] < 0.0f) {
					sample.known = false;
					continue;
				}
				if ((*land)[2] >= 1.0f)
					continue;
				sample.cap -= (1.0f - (*land)[2]) * weight;
				const auto info = static_cast<uint32_t>((*land)[3]);
				if (!sample.sources++)
					sample.layer = info >> kLayerShift;
				sample.checked += (info & kChecked) != 0;
				sample.clear += (info & Bit(fx - 2 * x, fy - 2 * y)) != 0;
			}
		}
		return sample;
	}
}
