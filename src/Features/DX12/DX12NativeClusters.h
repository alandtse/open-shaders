#pragma once

#include <d3d11.h>
#include <d3d12.h>
#include <array>
#include <atomic>
#include <memory>

namespace NativeLLF
{
	struct Frame;
}

namespace DX12Native
{
	/** @brief Keep a native read alive independently of the DX11 consumer. */
	struct ClusterResource
	{
		ID3D12Resource* resource = nullptr;
		std::shared_ptr<const void> owner;
	};

	/** @brief World-space cluster preparation; only completed compatible grids are exposed. */
	class NativeClusters
	{
	public:
		~NativeClusters();

		/** @brief Submit at most one bounded shared-pool preparation step per render frame. */
		void Request(uint32_t frame, std::shared_ptr<const NativeLLF::Frame> inventory);
		/** @brief Nonblocking acquisition for the current ordered inventory. */
		bool Acquire(uint32_t frame, const NativeLLF::Frame& inventory, uint32_t* size);
		ID3D11ShaderResourceView* Get(uint32_t frame) const;
		ClusterResource GetResource(uint32_t frame) const;
		void Reset();
		json GetStatus() const;

	private:
		struct Slot;
		struct State;
		static bool Compatible(const Slot& slot, const NativeLLF::Frame& inventory);
		void Promote(const std::shared_ptr<State>& worker);
		void RetireCurrent(const std::shared_ptr<State>& worker);

		std::atomic<std::shared_ptr<State>> state{};
		// These references are render-thread owned. The worker cannot reuse a
		// slot while either reference (or a fog lease) exists.
		std::shared_ptr<Slot> completed, previousCompleted, current;
		uint32_t currentFrame = UINT32_MAX;
		uint32_t lastScheduledFrame = UINT32_MAX;
	};
}
