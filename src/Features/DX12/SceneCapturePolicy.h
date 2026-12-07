#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace DX12
{
	// An empty watch is the initial inventory phase; all object changes invalidate it.
	inline bool CaptureAffected(std::span<const uint32_t> sortedReferences, uint32_t formID)
	{
		return formID && (sortedReferences.empty() || std::binary_search(sortedReferences.begin(), sortedReferences.end(), formID));
	}

	constexpr double EngineCaptureBudget(double requestedUs, double engineCpuFraction, bool shaderCompiling)
	{
		return requestedUs * (engineCpuFraction > 0.9 || shaderCompiling ? 0.5 : 1.0);
	}
}
