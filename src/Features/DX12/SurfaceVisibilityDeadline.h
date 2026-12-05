#pragma once

#include "DX12GpuRetirement.h"

#include <atomic>
#include <memory>

namespace DX12Native
{
	// Nonblocking admission hint for independent GPU producers. The shadow
	// queue never waits for this hint; mandatory AS dependencies remain intact.
	inline std::atomic<std::shared_ptr<const FenceDependency>> surfaceVisibilityDeadline{};

	inline void PublishSurfaceVisibilityDeadline(ID3D12Fence* fence, uint64_t value) noexcept
	{
		try {
			surfaceVisibilityDeadline.store(std::make_shared<const FenceDependency>(FencePoint(fence, value)), std::memory_order_release);
		} catch (...) {
			// Failure to allocate a scheduling hint cannot reject visibility.
		}
	}

	inline std::shared_ptr<const FenceDependency> PendingSurfaceVisibilityDeadline()
	{
		const auto pending = surfaceVisibilityDeadline.load(std::memory_order_acquire);
		if (!pending || !pending->fence || !pending->value)
			return {};
		const uint64_t completed = pending->fence->GetCompletedValue();
		return completed != UINT64_MAX && completed < pending->value ? pending : nullptr;
	}
}
