#pragma once

#include "../../../package/Shaders/Common/NativeShadowOutput.hlsli"
#include "DX12NativeAcceleration.h"
#include "Globals.h"
#include "GraphicsInterop.h"
#include <array>
#include <functional>
#include <atomic>
#include <memory>
#include <optional>
#include <vector>

namespace NativeLLF { struct Frame; }

namespace DX12Native
{
	struct CharacterCasterFrame;
	struct ShadowTraceControls
	{
		uint32_t viewportWidth = 0, viewportHeight = 0;
		uint32_t samples = SampledShadow::kSampledShadowDefaultSamples;
		bool captureDebugLights = false;
		bool reconstruct = true;
		float reach = 1.0f, nearExclusionRadius = 0.0f;
		float primaryNear = 0.1f, primaryFar = 100000.0f;
		globals::FrameBuffer camera{};
		bool firstPerson = false;
	};

	// Fixed output extent per camera view, independent of inventory size.
	// All referenced producer resources remain alive through this dispatch fence.
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const NativeLLF::Frame> inventory;
		std::shared_ptr<const void> lightResources;
		std::unique_ptr<WrappedResource> mask, distance;
		winrt::com_ptr<ID3D12Resource> rawMask, identity, constants;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D11Fence> sharedReady;
		uint64_t readyValue = 0, sharedValue = 0, allocationBytes = 0;
		uint32_t frame = 0, width = 0, height = 0;
		std::vector<DX12::PreparedLight> debugLights;
		uint32_t debugPreparedCount = 0;
	};

	class ShadowMaskTrace
	{
	public:
		enum class Outcome : uint8_t { None, NoScene, NoLights, NoCamera, NoFreeSlot, Failed, Dispatched };
		ShadowMaskTrace();
		~ShadowMaskTrace();
		void Reset();
		void ReportSkipped(Outcome outcome);
		Outcome LastOutcome() const;
		uint32_t LastLightCount() const;
		uint32_t LastSampleCount() const;
		std::shared_ptr<const ShadowMaskFrame> Get(uint32_t frame) const;
		// Record and submit synchronously on the engine render thread; GPU completion is queue-ordered.
		bool Request(const GraphicsBackend& backend, std::shared_ptr<const TopLevel> scene,
			std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t frame, ShadowTraceControls controls,
			std::function<std::shared_ptr<const CharacterCasterFrame>()> resolveCharacters);
	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
