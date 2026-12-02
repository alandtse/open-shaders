#pragma once

#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <memory>

namespace NativeLLF
{
	struct Frame;
}

namespace DX12Native
{
	struct TopLevel;
	struct CharacterCasterFrame;

	/** @brief Fog producer inputs, independent of the surface visibility pass. */
	struct FogInputs
	{
		std::shared_ptr<const NativeLLF::Frame> inventory;
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		float4x4 projectionInverse, viewInverse;
		float4 eye;
		std::shared_ptr<const void> clusterOwner;
		uint32_t receiverFrame = UINT32_MAX;
	};

	/** @brief A finite volume receiver grid using view-Z or ray-distance slices. */
	struct FogReceiverGrid
	{
		uint32_t width, height, depth;
		float4 slices;
		bool distanceSlices;
	};

	/** @brief Fenced RayQuery visibility for volumetric local lighting. */
	class FogVisibility
	{
	public:
		~FogVisibility();
		ID3D11ShaderResourceView* Begin(const GraphicsBackend& requested, const FogReceiverGrid& grid,
			const FogInputs& inputs, ID3D12Resource* clusters,
			const uint32_t* clusterSize, uint32_t inventoryCount, float nearPlane, float farPlane);
		void End();
		/** @brief Release finished DX12 input references independently of the DX11 consumer. */
		void RetireCompletedInputs();
		void Reset();

	private:
		struct Slot;
		void Initialize(const GraphicsBackend& requested);
		std::shared_ptr<Slot> Allocate(uint32_t height, uint32_t layers);

		GraphicsBackend backend;
		SharedFence ready, consumed;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<Slot>, 3> slots;
		Slot* active = nullptr;
		VideoMemoryBudget budget;
		bool failureLogged = false;
	};
}
