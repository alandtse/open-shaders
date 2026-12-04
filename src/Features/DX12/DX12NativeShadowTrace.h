#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeAcceleration.h"
#include "Globals.h"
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
		uint32_t primaryDivisor = kDefaultPrimaryReceiverDivisor;
		bool captureDebugLights = false;
		uint32_t debugPreparedCount = 0;
		float reach = 0.0f;  // Zero selects the retained shadow-offloading profile.
		float nearExclusionRadius = kOffloadingNearRadius;
		bool overdrive = false;
		std::shared_ptr<const CharacterCasterFrame> characters;
	};

	/** @brief One trace dispatch: its per-light visibility words and the inputs it holds until its fence retires. */
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		globals::FrameBuffer camera{};
		std::unique_ptr<WrappedResource> receiverDepth;
		std::shared_ptr<const void> clusterOwner;
		winrt::com_ptr<ID3D12Resource> cameraUpload, lightUpload, primaryGrid;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12Fence> readyFence;
		uint64_t readyValue = 0, allocationBytes = 0;
		uint32_t frame = 0, width = 0, height = 0;
		uint32_t maskWidth = 0, maskHeight = 0;
		uint32_t primaryDivisor = 1, primaryWidth = 0, primaryHeight = 0;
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
	};

	/** @brief Native Scene DXR1.1 RayQuery dispatch, independent of Native Lighting and FSR. */
	class ShadowMaskTrace
	{
	public:
		enum class Outcome : uint8_t
		{
			None,
			InitializationFailed,
			NoCamera,
			NoScene,
			NoLights,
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
		/** @brief Release completed, unborrowed inputs before the next primary trace. */
		void BeginFrame(uint32_t frame);
		/** @brief Prepare immutable pipeline state on the native CPU executor. */
		void Prepare(const GraphicsBackend& requested);
		bool Matches(uint32_t frame, const globals::FrameBuffer& camera, uint32_t width, uint32_t height, uint32_t divisor) const;
		void Discard(uint32_t frame) { if (current && current->frame == frame) current.reset(); }
		void Dispatch(const GraphicsBackend& backend, const globals::FrameBuffer& camera,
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
			ReportSkipped(Outcome::None);
			initializationFailed.fill(false);
			failureLogged = false;
		}

	private:
		struct Warmup;
		std::shared_ptr<Warmup> warmup;
		void AdoptWarmup();
		void Initialize(const GraphicsBackend& requested, uint32_t variant);
		GraphicsBackend backend;
		winrt::com_ptr<ID3D12Fence> completion;
		SharedFence visibilityReady;
		std::array<winrt::com_ptr<ID3D12RootSignature>, 2> roots;
		std::array<winrt::com_ptr<ID3D12PipelineState>, kShadowTracePipelineCount> pipelines;
		winrt::com_ptr<ID3D12PipelineState> primaryPipeline;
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
