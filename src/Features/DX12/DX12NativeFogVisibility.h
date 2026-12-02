#pragma once

#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <atomic>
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
		float4x4 projectionInverse, viewInverse, viewProjection, view;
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

	/** @brief Independent producer for one camera-space fog receiver stream. */
	class FogVisibility
	{
	public:
		~FogVisibility();
		void Request(ID3D11Device* device, ID3D11DeviceContext* context, const FogReceiverGrid& grid,
			const FogInputs& inputs, ID3D12Resource* clusters, const uint32_t* clusterSize,
			float nearPlane, float farPlane);
		ID3D11ShaderResourceView* Acquire(const FogReceiverGrid& grid, const FogInputs& inputs);
		void End();
		void Reset();
		json GetStatus() const;

	private:
		struct Slot;
		struct State;
		std::atomic<std::shared_ptr<State>> state{};
		std::shared_ptr<State> activeState;
		std::shared_ptr<Slot> active;
	};
}
