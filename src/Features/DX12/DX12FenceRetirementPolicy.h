#pragma once

#include <cstdint>
#include <limits>

namespace DX12Native
{
	/** @brief Sentinel fence value for an untracked submission that device removal may still retire. */
	inline constexpr uint64_t kUntrackedFenceValue = std::numeric_limits<uint64_t>::max();

	/** @brief Reports whether a tracked fence value proves the target GPU work completed. */
	constexpr bool FenceValueCompleted(bool hasFence, uint64_t completed, uint64_t target)
	{
		return target == 0 || (hasFence && completed != kUntrackedFenceValue &&
								  target != kUntrackedFenceValue && completed >= target);
	}

	/** @brief Reports whether a fence value reached the target or device removal retired it. */
	constexpr bool FenceValueRetired(bool hasFence, uint64_t completed, uint64_t target)
	{
		return target == 0 ||
		       (hasFence && (completed == kUntrackedFenceValue ||
								(target != kUntrackedFenceValue && completed >= target)));
	}
}
