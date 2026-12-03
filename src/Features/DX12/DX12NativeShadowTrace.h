#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeAcceleration.h"
#include "DX12NativeClusters.h"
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
	struct UnifiedSurfaceFrame;
	struct UnifiedSurfaceState;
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
		ClusterResource clusters;
	};

	/** @brief Quarter-resolution raw visibility and receiver distance; the composite reconstructs the full view. */
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const UnifiedSurfaceFrame> unified;
		std::shared_ptr<const void> clusterOwner;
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
		uint64_t uploadedInventoryRevision = 0;
		uint32_t pipelineVariant = 0;
		// Packed R32_UINT occlusion words, one bit per inventory index.
		// The DX11 consumer retains this frame through its completion fence.
		std::unique_ptr<WrappedResource> lightVisibility;
		winrt::com_ptr<ID3D12DescriptorHeap> clearDescriptors;
		winrt::com_ptr<ID3D11Fence> lightVisibilityFence;
		uint64_t lightVisibilityValue = 0;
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
			NoClusters,
			NoFreeSlot,
			ViewportMismatch,
			Failed,
			Dispatched
		};
		Outcome LastOutcome() const { return lastOutcome.load(std::memory_order_relaxed); }
		uint32_t LastLightCount() const { return lastLightCount.load(std::memory_order_relaxed); }
		uint32_t LastVisibilityCount() const { return lastVisibilityCount.load(std::memory_order_relaxed); }
		void ReportSkipped(Outcome outcome)
		{
			lastLightCount.store(0, std::memory_order_relaxed);
			lastVisibilityCount.store(0, std::memory_order_relaxed);
			lastOutcome.store(outcome, std::memory_order_relaxed);
		}
		~ShadowMaskTrace();
		/** @brief Release completed, unborrowed inputs before the next raster capture. */
		void BeginFrame(uint32_t frame);
		/** @brief Prepare immutable pipeline state on the native CPU executor. */
		void Prepare(const GraphicsBackend& requested);
		void Dispatch(const GraphicsBackend& backend, std::shared_ptr<const RasterFrame> raster,
			std::shared_ptr<const TopLevel> scene, const NativeLLF::Frame& inventory,
			uint32_t frame, const ShadowTraceControls& controls);
		std::shared_ptr<const ShadowMaskFrame> Get(uint32_t frame) const
		{
			return current && current->frame == frame ? current : nullptr;
		}
		void Reset()
		{
			current.reset();
			warmup.reset();
			unifiedState.reset();
			ReportSkipped(Outcome::None);
			initializationFailed.fill(false);
			failureLogged = false;
		}

	private:
		struct Warmup;
		std::shared_ptr<Warmup> warmup;
		std::shared_ptr<UnifiedSurfaceState> unifiedState;
		void AdoptWarmup();
		void Initialize(const GraphicsBackend& requested, uint32_t variant);
		GraphicsBackend backend;
		winrt::com_ptr<ID3D12Fence> completion;
		SharedFence visibilityReady;
		std::array<winrt::com_ptr<ID3D12RootSignature>, 2> roots;
		std::array<winrt::com_ptr<ID3D12PipelineState>, kShadowTracePipelineCount> pipelines;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<ShadowMaskFrame> current;
		uint64_t nextFence = 0;
		VideoMemoryBudget videoBudget;
		std::array<bool, kShadowTracePipelineCount> initializationFailed{};
		bool failureLogged = false;
		std::atomic<Outcome> lastOutcome{ Outcome::None };
		std::atomic<uint32_t> lastLightCount{ 0 };
		std::atomic<uint32_t> lastVisibilityCount{ 0 };
	};
}
