#pragma once

#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "Utils/ClusteredLightData.h"

#include <array>
#include <atomic>
#include <memory>
#include <span>

namespace DX12Native
{
	/** @brief Produces native cluster lists and publishes them to the engine renderer. */
	class NativeClusters
	{
	public:
		~NativeClusters();

		/** @brief Dispatch one frame and enqueue the DX11 consumer wait. */
		bool Publish(const GraphicsBackend& backend, uint32_t frame, std::span<const ClusteredLighting::LightData> lights,
			const uint32_t (&size)[3], float nearPlane, float farPlane);
		/** @brief Return the current frame's packed cluster count and index texture. */
		ID3D11ShaderResourceView* Get(uint32_t frame) const;
		/** @brief Texture resource for DX12 consumers on the producer queue. */
		ID3D12Resource* GetResource(uint32_t frame) const;
		/** @brief Retire in-flight storage without blocking the render thread. */
		void Reset();

		/** @brief Report cumulative publication outcomes to the runtime status consumer. */
		json GetStatus() const;

	private:
		std::atomic<uint64_t> publications{}, busy{}, budgetDenied{}, invalidInputs{}, dispatchFailures{}, deviceRemovals{};
		struct Slot;
		void Initialize(const GraphicsBackend& backend);
		void RetireCurrent();

		GraphicsBackend backend;
		SharedFence ready;
		SharedFence consumed;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<Slot>, 3> slots;
		Slot* current = nullptr;
		bool failureLogged = false;
	};
}
