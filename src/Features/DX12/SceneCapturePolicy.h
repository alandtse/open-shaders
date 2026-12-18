#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace DX12
{
	/** @brief Reports whether an observed form belongs to the watched capture inventory. */
	inline bool CaptureAffected(std::span<const uint32_t> sortedReferences, uint32_t formID)
	{
		return formID && (sortedReferences.empty() || std::binary_search(sortedReferences.begin(), sortedReferences.end(), formID));
	}

	/** @brief Scales a capture time budget by engine CPU pressure and requested workload stage. */
	constexpr double EngineCaptureBudget(double requestedUs, double engineCpuFraction, bool shaderCompiling, unsigned requestedStage = 0)
	{
		const double cpuScale = 1.0 - 0.5 * std::clamp((engineCpuFraction - 0.70) / 0.20, 0.0, 1.0);
		const double stageScale = 1.0 - 0.5 * double(std::min(requestedStage, 8u)) / 8.0;
		return requestedUs * (shaderCompiling ? 0.5 : std::min(cpuScale, stageScale));
	}
}
