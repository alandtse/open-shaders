#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeAcceleration.h"
#include "DX12NativeRasterCapture.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace NativeLLF { struct Frame; }

namespace DX12Native
{
	struct CharacterCasterFrame;
	// Shared CPU-side limit for prepared lights submitted to the native shadow RayQuery.
	inline constexpr uint32_t kMaxShadowLights = DX12::kMaxPreparedLights;

	/** @brief Shadow-only behavior. Live matched values override companion fallbacks. */
	struct ShadowTraceControls
	{
		uint32_t viewportWidth = 0, viewportHeight = 0;
		bool captureDebugLights = false;
		uint32_t debugPreparedCount = 0;
		float reach = 0.0f;  // Zero selects the retained shadow-offloading profile.
		float nearExclusionRadius = kOffloadingNearRadius;
		bool overdrive = false;
		std::shared_ptr<const CharacterCasterFrame> characters;
	};

	/** @brief Quarter-resolution raw visibility and receiver distance; the composite reconstructs the full view. */
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const RasterFrame> raster;
		winrt::com_ptr<ID3D12Resource> mask, cameraUpload, lightUpload;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12Fence> readyFence;
		uint64_t readyValue = 0, allocationBytes = 0;
		uint32_t frame = 0, width = 0, height = 0;
		uint32_t maskWidth = 0, maskHeight = 0;
		uint32_t quality = kShadowQualityOffloading;
		std::vector<DX12::PreparedLight> debugLights;
		uint32_t debugPreparedCount = 0;
		uint32_t pipelineVariant = 0;
		// Packed R32_UINT occlusion words, one bit per inventory index.
		// The DX11 consumer retains this frame through its completion fence.
		std::unique_ptr<WrappedResource> lightVisibility;
		winrt::com_ptr<ID3D12DescriptorHeap> clearDescriptors;
		uint64_t geometryRevision = 0, contextEpoch = 0;
		uintptr_t sceneIdentity = 0;
		uint32_t scope = 0, cell = 0, characterFrame = UINT32_MAX;
		bool hasCharacters = false;
		uint32_t lightVisibilityCapacity = 0;
		uint32_t visibilityLightCount = 0;
		// RG32F: weighted visibility and receiver distance (zero for invalid receivers).
	};

	/** @brief Native Scene DXR1.1 RayQuery dispatch, independent of Native Lighting and FSR. */
	class ShadowMaskTrace
	{
	public:
		enum class Outcome : uint8_t
		{
			None,
			InitializationFailed,
			NoRaster,
			NoScene,
			NoLights,
			NoFreeSlot,
			ViewportMismatch,
			Failed,
			Dispatched
		};
		Outcome LastOutcome() const;
		uint32_t LastLightCount() const;
		uint32_t LastVisibilityCount() const;
		void ReportSkipped(Outcome outcome);
		~ShadowMaskTrace();
		/** @brief Offer an early pipeline warmup, independently of receiver depth. */
		void Prepare(ID3D11Device* device, ID3D11DeviceContext* context);
		/** @brief Publish immutable inputs into the coalescing native producer mailbox. */
		void Request(ID3D11Device* device, ID3D11DeviceContext* context,
			std::shared_ptr<const RasterFrame> raster, std::shared_ptr<const TopLevel> scene,
			std::shared_ptr<const NativeLLF::Frame> inventory, uint32_t frame, const ShadowTraceControls& controls);
		std::shared_ptr<const ShadowMaskFrame> Get(uint32_t frame) const;
		void Reset();
		json GetStatus() const;

	private:
		struct State;
		std::atomic<std::shared_ptr<State>> state{};
		std::shared_ptr<State> EnsureState(ID3D11Device* device, ID3D11DeviceContext* context);
		std::atomic<Outcome> skipped{ Outcome::None };
	};
}
