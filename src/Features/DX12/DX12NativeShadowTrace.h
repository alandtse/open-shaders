#pragma once

#include "../../../package/Shaders/Common/NativeSurfaceVisibility.hlsli"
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
		bool performance = false;
		std::shared_ptr<const CharacterCasterFrame> characters;
		ClusterResource clusters;
	};

	/** @brief Immutable compact surface visibility and the receiver/cluster generations it addresses. */
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const UnifiedSurfaceFrame> unified;
		std::shared_ptr<const void> clusterOwner;
		std::shared_ptr<const RasterFrame> raster;
		winrt::com_ptr<ID3D12Resource> cameraUpload, lightUpload, demandReadback, halfAtlas;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12Fence> readyFence;
		winrt::com_ptr<ID3D11Fence> consumerReadyFence;
		uint64_t readyValue = 0, allocationBytes = 0;
		uint32_t frame = 0, width = 0, height = 0;
		uint32_t atlasRows = 0, halfRows = 0;
		bool performance = false;
		uint32_t scope = 0, cell = 0;
		uintptr_t sceneIdentity = 0;
		uint64_t contextEpoch = 0, geometryRevision = 0, generation = 0;
		bool published = false, demandSampled = false;
		ID3D11ShaderResourceView* clusterView = nullptr;
		std::vector<DX12::PreparedLight> debugLights;
		uint32_t debugPreparedCount = 0;
		uint64_t uploadedInventoryRevision = 0;
		// Compact cluster-local bitsets. The DX11 consumer retains the entire frame
		// through its consumption fence.
		std::unique_ptr<WrappedResource> lightVisibility;
		winrt::com_ptr<ID3D12DescriptorHeap> clearDescriptors;
		uint32_t visibilityLightCount = 0;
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
		uint32_t LastDemandWords() const { return lastDemandWords.load(std::memory_order_relaxed); }
		uint32_t LastCapacityWords() const { return lastCapacityWords.load(std::memory_order_relaxed); }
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
		std::shared_ptr<const ShadowMaskFrame> GetSubmitted(uint32_t frame, const NativeLLF::Frame& inventory, const TopLevel& scene) const;
		void Reset()
		{
			++generation;
			requestedWords = requestedHalfWords = 0;
			requestedWidth = requestedHeight = 0;
			lastDemandWords.store(0, std::memory_order_relaxed);
			lastCapacityWords.store(0, std::memory_order_relaxed);
			current.reset();
			warmup.reset();
			unifiedState.reset();
			ReportSkipped(Outcome::None);
			initializationFailed = false;
			failureLogged = false;
		}

	private:
		struct Warmup;
		std::shared_ptr<Warmup> warmup;
		std::shared_ptr<UnifiedSurfaceState> unifiedState;
		void AdoptWarmup();
		void Initialize(const GraphicsBackend& requested);
		GraphicsBackend backend;
		winrt::com_ptr<ID3D12Fence> completion;
		winrt::com_ptr<ID3D11Fence> consumerCompletion;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, halfPipeline, spatialPipeline;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<ShadowMaskFrame> current;
		uint64_t nextFence = 0;
		VideoMemoryBudget videoBudget;
		bool initializationFailed = false;
		uint64_t generation = 1, requestedWords = 0, requestedHalfWords = 0;
		uint32_t requestedWidth = 0, requestedHeight = 0;
		std::atomic<uint32_t> lastDemandWords{ 0 }, lastCapacityWords{ 0 };
		bool failureLogged = false;
		std::atomic<Outcome> lastOutcome{ Outcome::None };
		std::atomic<uint32_t> lastLightCount{ 0 };
		std::atomic<uint32_t> lastVisibilityCount{ 0 };
	};
}
