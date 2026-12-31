#pragma once

#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeAcceleration.h"
#include "Globals.h"
#include "GraphicsInterop.h"
#include "IlluminationMotion.h"
#include "IlluminationPipeline.h"
#include "IlluminationSettings.h"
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
	struct HitUpload;
	struct CutoutSet;
	class CutoutCache;
	class IlluminationShadowFilter;
	/** @brief Shared CPU-side limit for prepared lights submitted to native shadows. */
	inline constexpr uint32_t kMaxShadowLights = DX12::kMaxPreparedLights;

	/** @brief Controls for one native shadow visibility dispatch. */
	struct ShadowTraceControls
	{
		uint32_t viewportWidth = 0, viewportHeight = 0;
		bool captureDebugLights = false;
		bool shareReceiver = false;
		bool materials = false;
		bool illumination = false, stochastic = false;
		float emitterRadius = 0.0f;
		float4 dominantLight{};
		DX12::IlluminationSampling shadowTrace;
		DX12::NativeFilterSettings shadowNative;
		bool resetHistory = false;
		uint32_t debugPreparedCount = 0;
		float reach = 0.0f;
		float nearExclusionRadius = kNativeNearExclusionRadius;
		bool staticLightGuides = true;
		float softness = 0.0f;
		uint32_t diagnosticLight = 0, diagnosticGeometryMask = 0xff;
		bool diagnosticOverlay = false;
		std::shared_ptr<const CharacterCasterFrame> characters;

		/** @brief Illumination keeps the entire segment to the sampled emitter. */
		float EmitterExclusion() const { return illumination ? 0.0f : nearExclusionRadius; }

		/** @brief Reports whether static guides participate in this dispatch. */
		bool UsesStaticGuides() const { return staticLightGuides && diagnosticGeometryMask == 0xffu && !(stochastic && emitterRadius > 0.0f); }
	};

	/** @brief Edge length in pixels of the shadow diagnostic capture. */
	inline constexpr uint32_t kShadowDiagnosticAxis = 128;
	/** @brief RGBA words of one shadow diagnostic sample. */
	using ShadowDiagnosticPixel = std::array<uint32_t, 4>;
	/** @brief Bytes of the shadow diagnostic GPU buffer. */
	inline constexpr uint64_t kShadowDiagnosticBytes = uint64_t(kShadowDiagnosticAxis) * kShadowDiagnosticAxis * sizeof(ShadowDiagnosticPixel);
	/** @brief Completed shadow diagnostic capture. */
	struct ShadowDiagnosticSnapshot
	{
		uint32_t frame = 0, scope = 0, width = 0, height = 0, stride = 0;
		uint32_t light = 0, lightReference = 0, geometryMask = 0xff;
		uint64_t geometryRevision = 0;
		size_t preparedInstances = 0;
		std::vector<ShadowDiagnosticPixel> samples;
	};

	/** @brief Visibility publication and inputs retained until fence retirement. */
	struct ShadowMaskFrame
	{
		std::shared_ptr<const TopLevel> scene;
		D3D12_GPU_VIRTUAL_ADDRESS sceneAddress = 0;
		IlluminationMotion::Pose pose;
		SharedFence motionReady;
		bool deformed = false;
		winrt::com_ptr<ID3D12Resource> materialHits;
		winrt::com_ptr<ID3D12Resource> unusedMaterialUAV;
		uint32_t materialRetryUses = 0;
		bool materialsRequested = false;
		std::shared_ptr<const CharacterCasterFrame> characters;
		globals::FrameBuffer camera{};
		std::shared_ptr<const void> clusterOwner;
		winrt::com_ptr<ID3D12Resource> cameraUpload;
		winrt::com_ptr<ID3D12Fence> receiverFence;
		std::shared_ptr<const void> inputOwner;
		std::shared_ptr<const void> guideOwner;
		std::shared_ptr<HitUpload> hitUpload;
		std::shared_ptr<const CutoutSet> cutouts;
		winrt::com_ptr<ID3D12Resource> guideMapping;
		uint32_t boundGuideDescriptors = 0;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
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
		winrt::com_ptr<ID3D12Resource> rawShadow;
		std::shared_ptr<void> filterLifetime;
		std::weak_ptr<void> filterLayout;
		winrt::com_ptr<ID3D12DescriptorHeap> filterViews;
		bool dominantVisibility = false;
		winrt::com_ptr<ID3D11Fence> lightVisibilityFence;
		uint32_t lightVisibilityCapacity = 0;
		uint32_t visibilityLightCount = 0;
		// The receiver shares the visibility fences, but never consumes a packed light word.
		std::unique_ptr<WrappedResource> receiverDepth;
		uint64_t receiverBytes = 0;
		uint32_t receiverRetryUses = 0;
		bool receiverRequested = false;
	};

	/** @brief Dispatches native DXR 1.1 primary shadow visibility queries. */
	class ShadowMaskTrace
	{
	public:
		/** @brief Result classification of a shadow visibility dispatch. */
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
		/** @brief Returns the outcome of the last dispatch. */
		Outcome LastOutcome() const { return lastOutcome.load(std::memory_order_relaxed); }
		/** @brief Returns the light count of the last dispatch. */
		uint32_t LastLightCount() const { return lastLightCount.load(std::memory_order_relaxed); }
		/** @brief Records a skipped dispatch outcome and clears the light count. */
		void ReportSkipped(Outcome outcome)
		{
			lastLightCount.store(0, std::memory_order_relaxed);
			lastOutcome.store(outcome, std::memory_order_relaxed);
		}
		/** @brief Stops asynchronous work and releases slots. */
		~ShadowMaskTrace();
		/** @brief Releases completed, unborrowed inputs before the next primary trace. */
		void BeginFrame(uint32_t frame, bool idle = false);
		/** @brief Prepares immutable pipeline state on the native CPU executor. */
		void Prepare(const GraphicsBackend& requested, uint32_t width = 0, uint32_t height = 0,
			std::shared_ptr<const NativeLLF::Frame> inventory = {}, uint32_t frame = 0, bool shareReceiver = false, bool illumination = false, bool materials = false);
		/** @brief Prepares static visibility guides for the current scene and inventory. */
		void PrewarmStaticGuides(const GraphicsBackend&, std::shared_ptr<const TopLevel>, std::shared_ptr<const NativeLLF::Frame>, uint32_t frame, const ShadowTraceControls&);
		/** @brief Reports whether a visibility offer exists for a frame. */
		bool HasOffer(uint32_t frame) const;
		/** @brief Reports whether this frame supplies receivers without any direct shadow signal. */
		bool ReceiverOnly(uint32_t frame) const;
		/** @brief Reports whether the given camera and viewport match the prepared offer. */
		bool Matches(uint32_t frame, const globals::FrameBuffer& camera, uint32_t width, uint32_t height) const;
		/** @brief Withdraw an obsolete receiver only while its recording job is still queued. */
		bool WithdrawReceiver(uint32_t frame);
		/** @brief Discards the prepared visibility slot for a frame. */
		void Discard(uint32_t frame);
		/** @brief Polls or joins pending command submission at consumption or reset. */
		void FinishPending(bool wait);
		void ClearMotionShader() { motion.ClearShader(); }
		/** @brief Submits the native shadow visibility dispatch for a frame. */
		void Dispatch(const GraphicsBackend& backend, const globals::FrameBuffer& camera,
			std::shared_ptr<const TopLevel> scene, std::shared_ptr<const NativeLLF::Frame> inventory,
			uint32_t frame, const ShadowTraceControls& controls);
		/** @brief Returns the published shadow mask frame for a frame. */
		std::shared_ptr<const ShadowMaskFrame> Get(uint32_t frame) const
		{
			return current && current->frame == frame ? current : nullptr;
		}
		/** @brief Returns the completed diagnostic capture when available. */
		const std::optional<ShadowDiagnosticSnapshot>& GetDiagnostic() const { return diagnosticSnapshot; }
		/** @brief Stops pending work and clears published state. */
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
			slotPreparation.reset();
			oversizedChecks = 0;
			staticGuides.reset();
			guideCutouts.reset();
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
		std::shared_ptr<CutoutCache> cutoutCache;
		std::shared_ptr<const CutoutSet> guideCutouts;
		std::shared_ptr<InputPreparation> inputPreparation;
		std::shared_ptr<SlotPreparation> slotPreparation;
		std::shared_ptr<InputPreparation> SelectInputs(std::shared_ptr<const NativeLLF::Frame>, const GraphicsBackend* prewarm = nullptr);
		/** @brief Installs a prepared slot if it still serves the given request, and drops it otherwise. */
		void FinishSlotPreparation(bool wait, uint32_t width, uint32_t height, uint32_t lightCount);
		static bool IsIdle(const std::shared_ptr<ShadowMaskFrame>& slot, uint64_t finished);
		uint64_t TrackedSlotBytes() const;
		static std::shared_ptr<ShadowMaskFrame> CreateSlot(const GraphicsBackend&, ID3D12PipelineState*, uint32_t width, uint32_t height, uint32_t capacity, uint64_t tracked, bool shareReceiver, bool illumination, bool materials);
		std::shared_ptr<Warmup> warmup;
		std::shared_ptr<Pending> pending;
		std::function<void()> pendingWork;
		void AdoptWarmup();
		void Initialize(const GraphicsBackend& requested, bool illumination);
		/** @brief State shared by the shadow visibility recording helpers. */
		struct RecordingParams;
		/** @brief Records and submits one shadow visibility dispatch. */
		static void RecordShadowCommands(RecordingParams params);
		/** @brief Prepares uploaded inputs, guides and camera constants on the slot. */
		static void PrepareShadowResources(RecordingParams& params);
		/** @brief Writes shadow descriptor views and records the dispatch command list. */
		static void RecordShadowCommandList(RecordingParams& params);
		/** @brief Signals the shared fence for both DX11 consumption and DX12 retirement. */
		static void SubmitShadowRecording(RecordingParams& params);
		GraphicsBackend backend;
		SharedFence visibilityReady;
		IlluminationMotion motion;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, softPipeline;
		IlluminationPipeline visibilityPipeline;
		std::shared_ptr<IlluminationShadowFilter> shadowFilter;
		// Three queued frames, the DXGI default, the one before them, the new one and a second trace of it.
		std::array<std::shared_ptr<ShadowMaskFrame>, 6> slots;
		std::shared_ptr<ShadowMaskFrame> current;
		std::optional<ShadowDiagnosticSnapshot> diagnosticSnapshot;
		uint32_t oversizedChecks = 0;
		uint32_t lastDispatchFrame = UINT32_MAX, dispatchesThisFrame = 0;
		bool initializationFailed = false;
		bool failureLogged = false;
		std::atomic<Outcome> lastOutcome{ Outcome::None };
		std::atomic<uint32_t> lastLightCount{ 0 };
	};
}
