#pragma once

#include <array>
#include <atomic>
#include <d3d11.h>
#include <d3d12.h>
#include <memory>

namespace NativeLLF
{
	struct Frame;
}

namespace DX12Native
{
	using RasterClusterMetadata = std::array<uint32_t, 16>;

	/** @brief Keeps a native cluster texture alive independently of the DX11 consumer. */
	struct ClusterResource
	{
		ID3D12Resource* resource = nullptr;
		std::shared_ptr<const void> owner;
		std::array<uint32_t, 3> size{};
		// RT Illumination can reuse a completed grid with a bounded list of changed indices.
		std::array<uint32_t, 8> extra{};
		uint32_t extraCount = 0;
	};

	/** @brief Prepares world-space light clusters and exposes only completed compatible grids. */
	class NativeClusters
	{
	public:
		/** @brief Stops the preparation worker and releases cluster resources. */
		~NativeClusters();

		/** @brief Offers an immutable scene membership for cluster preparation. */
		void Request(std::shared_ptr<const NativeLLF::Frame> inventory);
		/** @brief Acquires the published cluster resource without blocking. */
		bool Acquire(uint32_t frame, const NativeLLF::Frame& inventory, uint32_t* size);
		/** @brief Returns the cluster shader resource view for a frame. */
		ID3D11ShaderResourceView* Get(uint32_t frame) const;
		/** @brief Returns the cluster consumer metadata for a frame. */
		RasterClusterMetadata GetConsumerMetadata(uint32_t frame) const;
		/** @brief Returns the completed cluster resource for an inventory. */
		ClusterResource GetCompletedResource(const NativeLLF::Frame& inventory) const;
		/** @brief Stops preparation and clears published clusters. */
		void Reset();
		/** @brief Returns diagnostic cluster status JSON. */
		json GetStatus() const;

	private:
		struct Slot;
		struct State;
		struct RasterGrid;
		static bool FindPatch(const Slot& slot, const NativeLLF::Frame& inventory, ClusterResource& result);
		static bool Compatible(const Slot& slot, const NativeLLF::Frame& inventory);
		void RetireCurrent(const std::shared_ptr<State>& worker);

		std::atomic<std::shared_ptr<State>> state{};
		// These references are render-thread owned. The worker cannot reuse a slot while either reference (or a fog lease) exists.
		std::shared_ptr<Slot> current;
		std::shared_ptr<RasterGrid> rasterGrid;
		RasterClusterMetadata currentMetadata{};
		uint32_t currentFrame = UINT32_MAX;
	};
}
