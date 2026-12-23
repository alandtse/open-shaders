#pragma once
#include <cstdint>

namespace DX12
{
	/** @brief Evaluates an alpha comparison against the threshold. */
	inline bool AlphaAccept(float a, float t, uint32_t compare)
	{
		switch (compare) {
		case 0:
			return true;
		case 1:
			return a < t;
		case 2:
			return a == t;
		case 3:
			return a <= t;
		case 4:
			return a > t;
		case 5:
			return a != t;
		case 6:
			return a >= t;
		default:
			return false;
		}
	}
	/** @brief Classifies an alpha range as fully accepted, rejected or mixed. */
	inline int AlphaRangeClass(float lo, float hi, float threshold, uint32_t compare)
	{
		if (compare == 2u || compare == 5u) {
			if (lo == hi)
				return AlphaAccept(lo, threshold, compare) ? 1 : -1;
			if (threshold < lo || threshold > hi)
				return compare == 5u ? 1 : -1;
			return 0;
		}
		const bool a = AlphaAccept(lo, threshold, compare), b = AlphaAccept(hi, threshold, compare);
		return a == b ? (a ? 1 : -1) : 0;
	}

}
