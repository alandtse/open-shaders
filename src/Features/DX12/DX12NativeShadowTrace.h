#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeAcceleration.h"
#include "Globals.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace NativeLLF
{
	struct Frame;
}

namespace DX12Native
{
	struct CharacterCasterFrame;
	// Shared CPU-side limit for prepared lights submitted to the native shadow RayQuery.
	inline constexpr uint32_t kMaxShadowLights = DX12::kMaxPreparedLights;

	// Shadow dispatch controls.
	struct ShadowTraceControls
	{
		uint32_t viewportWidth = 0, viewportHeight = 0;
		bool captureDebugLights = false;
		uint32_t debugPreparedCount = 0;
		float reach = 0.0f;  // Zero selects the shader's default native surface reach.
		float nearExclusionRadius = kNativeNearExclusionRadius;
		bool staticLightGuides = true;
		float softness = 0.0f;
		uint32_t diagnosticLight = 0, diagnosticGeometryMask = 0xff;
		bool diagnosticOverlay = false;
		std::shared_ptr<const CharacterCasterFrame> characters;

		bool UsesStaticGuides() const { return staticLightGuides && diagnosticGeometryMask == 0xffu; }
	};

	inline constexpr uint32_t kShadowDiagnosticAxis = 128;
	using ShadowDiagnosticPixel = std::array<uint32_t, 4>;
	inline constexpr uint64_t kShadowDiagnosticBytes = uint64_t(kShadowDiagnosticAxis) * kShadowDiagnosticAxis * sizeof(ShadowDiagnosticPixel);
	struct ShadowDiagnosticSnapshot
	{
		uint32_t frame = 0, scope = 0, width = 0, height = 0, stride = 0;
		uint32_t light = 0, lightReference = 0, geometryMask = 0xff;
		uint64_t geometryRevision = 0;
		size_t preparedInstances = 0;
		std::vector<ShadowDiagnosticPixel> samples;
	};

	// Visibility publication and inputs retained until fence retirement.
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		std::shared_ptr<const CharacterCasterFrame> characters;
		globals::FrameBuffer camera{};
		std::shared_ptr<const void> clusterOwner;
		winrt::com_ptr<ID3D12Resource> cameraUpload;
		std::shared_ptr<const void> inputOwner;
		std::shared_ptr<const void> guideOwner;
		winrt::com_ptr<ID3D12Resource> guideMapping;
		uint32_t boundGuideDescriptors = 0;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12Fence> readyFence;
		uint64_t readyValue = 0, allocationBytes = 0;
#ifdef TRACY_ENABLE
		winrt::com_ptr<ID3D12QueryHeap> timestamps;
		winrt::com_ptr<ID3D12Resource> timestampReadback;
		uint64_t timestampFrequency = 0;
		bool timingPending = false;
#endif
		uint32_t frame = 0, width = 0, height = 0;
		std::vector<DX12::PreparedLight> debugLights;
		uint32_t debugPreparedCount = 0;
		winrt::com_ptr<ID3D12Resource> diagnosticBuffer, diagnosticReadback;
		uint32_t diagnosticStride = 0, diagnosticLight = 0, diagnosticReference = 0, diagnosticGeometryMask = 0xff;
		uint64_t diagnosticAllocationBytes = 0;
		bool diagnosticPending = false;
		// Packed R32_UINT occlusion words, two bits per inventory index. The DX11 consumer retains this frame through its completion fence.
		std::unique_ptr<WrappedResource> lightVisibility;
		winrt::com_ptr<ID3D11Fence> lightVisibilityFence;
		uint64_t lightVisibilityValue = 0;
		uint32_t lightVisibilityCapacity = 0;
		uint32_t visibilityLightCount = 0;
	};

	// Native DXR 1.1 visibility dispatch.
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
		void ReportSkipped(Outcome outcome)
		{
			lastLightCount.store(0, std::memory_order_relaxed);
			lastOutcome.store(outcome, std::memory_order_relaxed);
		}
		~ShadowMaskTrace();
		// Release completed, unborrowed inputs before the next primary trace.
		void BeginFrame(uint32_t frame);
		// Prepare immutable pipeline state on the native CPU executor.
		void Prepare(const GraphicsBackend& requested, uint32_t width = 0, uint32_t height = 0,
			std::shared_ptr<const NativeLLF::Frame> inventory = {}, uint32_t frame = 0);
		void PrewarmStaticGuides(const GraphicsBackend&, std::shared_ptr<const TopLevel>, std::shared_ptr<const NativeLLF::Frame>, uint32_t frame, const ShadowTraceControls&);
		bool HasOffer(uint32_t frame) const;
		bool Matches(uint32_t frame, const globals::FrameBuffer& camera, uint32_t width, uint32_t height) const;
		void Discard(uint32_t frame);
		// Poll at producer hooks, join CPU command submission only at consumption or reset.
		void FinishPending(bool wait);
		void Dispatch(const GraphicsBackend& backend, const globals::FrameBuffer& camera,
			std::shared_ptr<const TopLevel> scene, std::shared_ptr<const NativeLLF::Frame> inventory,
			uint32_t frame, const ShadowTraceControls& controls);
		std::shared_ptr<const ShadowMaskFrame> Get(uint32_t frame) const
		{
			return current && current->frame == frame ? current : nullptr;
		}
		const std::optional<ShadowDiagnosticSnapshot>& GetDiagnostic() const { return diagnosticSnapshot; }
		void Reset()
		{
			FinishPending(true);
			current.reset();
			diagnosticSnapshot.reset();
			for (auto& slot : slots)
				if (slot)
					slot->diagnosticPending = false;
			warmup.reset();
			inputPreparation.reset();
			staticGuides.reset();
			ReportSkipped(Outcome::None);
			initializationFailed = false;
			failureLogged = false;
		}

	private:
		struct Warmup;
		struct Pending;
		struct InputPreparation;
		struct SlotPreparation;
		struct StaticGuideCache;
		std::shared_ptr<StaticGuideCache> staticGuides;
		std::shared_ptr<InputPreparation> inputPreparation;
		std::shared_ptr<SlotPreparation> slotPreparation;
		std::shared_ptr<InputPreparation> SelectInputs(const GraphicsBackend&, std::shared_ptr<const NativeLLF::Frame>);
		void FinishSlotPreparation(bool wait);
		uint64_t TrackedSlotBytes() const;
		static std::shared_ptr<ShadowMaskFrame> CreateSlot(const GraphicsBackend&, ID3D12PipelineState*, uint32_t width, uint32_t height, uint32_t capacity, uint64_t tracked);
		std::shared_ptr<Warmup> warmup;
		std::shared_ptr<Pending> pending;
		std::function<void()> pendingWork;
		void AdoptWarmup();
		void Initialize(const GraphicsBackend& requested);
		GraphicsBackend backend;
		winrt::com_ptr<ID3D12Fence> completion;
		SharedFence visibilityReady;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, softPipeline;
		std::array<std::shared_ptr<ShadowMaskFrame>, 4> slots;
		std::shared_ptr<ShadowMaskFrame> current;
		std::optional<ShadowDiagnosticSnapshot> diagnosticSnapshot;
		uint64_t nextFence = 0;
		uint32_t lastDispatchFrame = UINT32_MAX, dispatchesThisFrame = 0;
		bool initializationFailed = false;
		bool failureLogged = false;
		std::atomic<Outcome> lastOutcome{ Outcome::None };
		std::atomic<uint32_t> lastLightCount{ 0 };
	};
}
