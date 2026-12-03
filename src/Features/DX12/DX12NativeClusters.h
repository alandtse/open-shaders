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
		std::array<uint32_t, 3> size{};
		ID3D11ShaderResourceView* srv = nullptr;
	};

	/** @brief World-space cluster preparation; only completed compatible grids are exposed. */
	class NativeClusters
	{
	public:
		~NativeClusters();

		/** @brief Offer an immutable scene membership; GPU completion schedules further batches. */
		void Request(uint32_t frame, std::shared_ptr<const NativeLLF::Frame> inventory);
		/** @brief Nonblocking acquisition for the current ordered inventory. */
		bool Acquire(uint32_t frame, const NativeLLF::Frame& inventory, uint32_t* size);
		ID3D11ShaderResourceView* Get(uint32_t frame) const;
		ClusterResource GetResource(uint32_t frame) const;
		ClusterResource GetCompletedResource(const NativeLLF::Frame& inventory) const;
		void Reset();
		json GetStatus() const;

	private:
		struct Slot;
		struct State;
		static bool Compatible(const Slot& slot, const NativeLLF::Frame& inventory);
		void RetireCurrent(const std::shared_ptr<State>& worker);

		std::atomic<std::shared_ptr<State>> state{};
		// These references are render-thread owned. The worker cannot reuse a
		// slot while either reference (or a fog lease) exists.
		std::shared_ptr<Slot> current;
		uint32_t currentFrame = UINT32_MAX;
	};
}
