#pragma once

#include "DX12GpuRetirement.h"

#include <atomic>
#include <memory>

namespace DX12Native
{
	/** @brief Nonblocking admission hint for independent GPU producers. */
	inline std::atomic<std::shared_ptr<const FenceDependency>> surfaceVisibilityDeadline{};

	/** @brief Publishes the fence value that schedules surface visibility ahead of independent producers. */
	inline void PublishSurfaceVisibilityDeadline(ID3D12Fence* fence, uint64_t value) noexcept
	{
		try {
			surfaceVisibilityDeadline.store(std::make_shared<const FenceDependency>(FencePoint(fence, value)), std::memory_order_release);
		} catch (...) {
			// Failure to allocate a scheduling hint cannot reject visibility.
		}
	}

	/** @brief Returns the pending surface visibility deadline, or null when none is outstanding. */
	inline std::shared_ptr<const FenceDependency> PendingSurfaceVisibilityDeadline()
	{
		const auto pending = surfaceVisibilityDeadline.load(std::memory_order_acquire);
		if (!pending || !pending->fence || !pending->value)
			return {};
		const uint64_t completed = pending->fence->GetCompletedValue();
		return completed != UINT64_MAX && completed < pending->value ? pending : nullptr;
	}
}
