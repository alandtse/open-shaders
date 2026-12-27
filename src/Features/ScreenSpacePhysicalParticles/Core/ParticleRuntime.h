#pragma once

#include "Buffer.h"
#include "Features/ScreenSpacePhysicalParticles/Core/FeatureActivity.h"
#include "Features/ScreenSpacePhysicalParticles/Core/IdleTracker.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleTypes.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/StagingReadbackRing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles::Core
{
	enum class BuiltinMaintenancePolicy : std::uint32_t
	{
		kNone,
		kDebugWakeCycle = 2,
		kResting = 4
	};

	struct alignas(16) RestingInputs
	{
		float wakeSpeed{ 20.0F };
		float windLift{ 0.35F };
		std::uint32_t wakeEnabled{ 1 };
		float flowSpeed{ 180.0F };
		float4 waterMapping{};
		float4 flowMapping{};
		std::uint32_t waterAvailable{};
		std::uint32_t featureBudget{};
		float waterPad[2]{};
		float4 rippleMapping{};
		float4 retireCenterRadius{};
	};
	static_assert(sizeof(RestingInputs) == 96);

	/** @brief Supplies the water, ripple and flow inputs that resting particles sample. */
	class IRestingParticleInputs
	{
	public:
		virtual ~IRestingParticleInputs() = default;
		/** @brief Fills a_inputs with this frame's resting inputs. */
		virtual void UpdateRestingInputs(RestingInputs& a_inputs) = 0;
	};

	struct PersistentListDesc
	{
		std::string name;
		std::uint32_t ownerFeature{};
		float maintenanceIntervalSeconds{};
		std::uint32_t capacity{};  // zero uses the global particle capacity
		BuiltinMaintenancePolicy builtinPolicy{ BuiltinMaintenancePolicy::kNone };
		std::uint32_t requiredCollisionProviders{};
	};

	struct GPUEventConsumerContext
	{
		ID3D11ShaderResourceView* events{};
		ID3D11UnorderedAccessView* counters{};  // fixed common slot u7
		ID3D11Buffer* dispatchArguments{};
		std::uint32_t dispatchArgumentOffset{};
		ID3D11Buffer* lifecycleConstants{};
	};

	/** @brief Consumes the events a route produced, such as landing or lifetime ends. */
	class IGPUEventConsumer
	{
	public:
		virtual ~IGPUEventConsumer() = default;
		/** @brief True when the owner's resources are bound and a dispatch is safe. */
		[[nodiscard]] virtual bool IsReady() const noexcept = 0;
		/** @brief Consumes this frame's events using the runtime's bound resources. */
		virtual void Consume(const GPUEventConsumerContext& a_context) = 0;
		/** @brief Longest time in seconds that visuals built from events outlive the last particle. */
		[[nodiscard]] virtual float LingerSeconds() const noexcept { return 0.0F; }
	};

	struct NewbornInitializerDesc
	{
		std::string name;
		std::string profilerName;
	};

	struct NewbornInitializationContext
	{
		ID3D11DeviceContext* context{};
		ID3D11ShaderResourceView* frameRequests{};       // t0
		ID3D11ShaderResourceView* emissionChunks{};      // t1
		ID3D11ShaderResourceView* freeIDs{};             // t2
		ID3D11ShaderResourceView* particleTemplates{};   // t3
		ID3D11ShaderResourceView* radialDepth{};         // t4
		ID3D11ShaderResourceView* solidHeight{};         // t5
		ID3D11ShaderResourceView* waterHeight{};         // t6
		ID3D11ShaderResourceView* routeDescriptors{};    // t7
		ID3D11ShaderResourceView* simulationProfiles{};  // t8
		ID3D11UnorderedAccessView* positionAge{};        // u0
		ID3D11UnorderedAccessView* velocityLifetime{};   // u1
		ID3D11UnorderedAccessView* appearance{};         // u2
		ID3D11UnorderedAccessView* metadata{};           // u3
		ID3D11UnorderedAccessView* contactData{};        // u4
		ID3D11UnorderedAccessView* routeArena{};         // u5
		ID3D11UnorderedAccessView* auxiliaryState{};     // u6
		ID3D11UnorderedAccessView* counters{};           // u7
		ID3D11Buffer* frameConstants{};                  // b0
		ID3D11Buffer* collisionConstants{};              // b1
		ID3D11Buffer* emitterConstants{};                // b2
		ID3D11Buffer* lifecycleConstants{};              // b3
		ID3D11Buffer* gamePerFrameConstants{};           // b12
		ID3D11Buffer* dispatchArguments{};
		std::uint32_t dispatchArgumentOffset{};

		/**
		 * @brief Binds the shared newborn SRVs, UAVs and constant buffers for an initializer dispatch.
		 * @param a_featureConstants Initializer constant buffer, bound at b4.
		 * @param a_extraResources Extra SRVs bound after simulationProfiles.
		 * @return SRV count to release with Unbind.
		 */
		std::uint32_t Bind(ID3D11Buffer* a_featureConstants,
			std::span<ID3D11ShaderResourceView* const> a_extraResources = {}) const
		{
			ID3D11ShaderResourceView* srvs[11]{ frameRequests, emissionChunks, freeIDs, particleTemplates,
				radialDepth, solidHeight, waterHeight, routeDescriptors, simulationProfiles };
			const auto extra = static_cast<std::uint32_t>(
				std::min(a_extraResources.size(), std::size(srvs) - 9U));
			for (std::uint32_t i = 0; i < extra; ++i)
				srvs[9U + i] = a_extraResources[i];
			ID3D11UnorderedAccessView* uavs[]{ positionAge, velocityLifetime, appearance, metadata,
				contactData, routeArena, auxiliaryState, counters };
			ID3D11Buffer* buffers[]{ frameConstants, collisionConstants, emitterConstants,
				lifecycleConstants, a_featureConstants };
			context->CSSetConstantBuffers(0, 5, buffers);
			context->CSSetConstantBuffers(12, 1, &gamePerFrameConstants);
			context->CSSetShaderResources(0, 9U + extra, srvs);
			context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
			return 9U + extra;
		}

		/** @brief Releases the newborn bindings and the compute shader. */
		void Unbind(std::uint32_t a_srvCount) const
		{
			ID3D11ShaderResourceView* srvs[11]{};
			ID3D11UnorderedAccessView* uavs[8]{};
			context->CSSetShaderResources(0, a_srvCount, srvs);
			context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	};

	/** @brief Initializes particles born this frame before simulation runs. */
	class INewbornParticleInitializer
	{
	public:
		virtual ~INewbornParticleInitializer() = default;
		/** @brief Creates this initializer's GPU resources. */
		virtual void SetupResources() {}
		/** @brief Drops per-frame state after a runtime reset. */
		virtual void Reset() {}
		/** @brief Drops the cached shaders. */
		virtual void ClearShaderCache() {}
		/** @brief True when the initializer's resources and shaders are ready. */
		[[nodiscard]] virtual bool IsReady() const noexcept = 0;
		/** @brief Initializes this frame's newborn particles using the runtime's bound resources. */
		virtual void Dispatch(const NewbornInitializationContext& a_context) = 0;
		/** @brief Called instead of Dispatch when this frame consumed requests while the initializer was not ready. */
		virtual void DiscardRequests() {}
	};

	struct EventConsumerDesc
	{
		std::string name;
		std::uint32_t ownerFeature{};
		bool countOnly{};
	};

	/// Where a render class draws. Solid particles belong in kDeferred: they write the G-buffer and depth, so
	/// lighting, atmosphere and upscaling see them. kPreDecal is for particles resting on a surface: they write
	/// the G-buffer but must not write depth. kPostComposite draws have no depth and are composited as whatever
	/// lies behind them; kPostWorld is for translucent particles.
	enum class ParticleRenderStage
	{
		kPreDecal,
		kDeferred,
		kPostComposite,
		kPostWorld
	};

	struct RenderClassDesc
	{
		std::string name;
		std::uint32_t drawOrder{};
		bool enabled{ true };
		std::uint32_t vertexCountPerInstance{ 4 };
		bool flatDraw{};  // One instance containing all particle vertices.
		std::uint32_t startVertexLocation{};
		std::uint32_t preparationThreads{};
		float cullRadiusScale{ 1.0F };
		float maximumDistance{};
		std::uint32_t cullingFlags{ static_cast<std::uint32_t>(RenderCullFlags::kFrustum) };
		std::string preparationProfilerName;
		std::string drawProfilerName;
		ParticleRenderStage stage{ ParticleRenderStage::kDeferred };
		/// A second draw of the same visible particles; preparation runs only for `stage`.
		std::optional<ParticleRenderStage> additionalStage;
	};

	struct ParticleRenderContext
	{
		ID3D11DeviceContext* context{};
		ID3D11ShaderResourceView* positionAge{};         // common t0
		ID3D11ShaderResourceView* velocityLifetime{};    // common t1
		ID3D11ShaderResourceView* appearance{};          // common t2
		ID3D11ShaderResourceView* metadata{};            // common t3
		ID3D11ShaderResourceView* contactData{};         // common t4
		ID3D11ShaderResourceView* visibleParticleIDs{};  // common t5
		ID3D11ShaderResourceView* counters{};            // common t6 (compute only)
		ID3D11Buffer* frameConstants{};                  // common b0 (compute only)
		ID3D11Buffer* gamePerFrameConstants{};           // common b12
		ID3D11Buffer* preparationArguments{};
		ID3D11Buffer* drawArguments{};
		RenderClassID renderClass{};
		std::uint32_t particleCapacity{};
		std::uint32_t visibleSegmentBase{};
		std::uint32_t preparationArgumentOffset{};
		std::uint32_t drawArgumentOffset{};
		ID3D11ShaderResourceView* auxiliaryState{};
		ID3D11ShaderResourceView* ribbonData{};
		ID3D11Buffer* ribbonConstants{};
		ID3D11Buffer* ribbonDrawArguments{};
		ID3D11Buffer* stereoConstants{};
		// Target holds gamma-space color; pass to SSPPColor::ToSceneTarget.
		bool sceneGammaTarget{};
		ParticleRenderStage stage{};  // The stage being drawn.

		void DispatchPreparation() const noexcept;
		void DrawInstancedIndirect() const noexcept;
	};

	/** @brief Draws one render class's visible particles. */
	class IParticleRenderer
	{
	public:
		virtual ~IParticleRenderer() = default;
		/** @brief Creates this renderer's GPU resources. */
		virtual void SetupResources() {}
		/** @brief Drops per-frame state after a runtime reset. */
		virtual void Reset() {}
		/** @brief Drops the cached shaders. */
		virtual void ClearShaderCache() {}
		/** @brief True when the renderer's resources and shaders are ready. */
		[[nodiscard]] virtual bool IsReady() const noexcept = 0;
		/** @brief Runs optional compute preparation for this frame's visible particles. */
		virtual void Prepare(const ParticleRenderContext& a_context) = 0;
		/** @brief Draws this frame's visible particles using the runtime's bound resources. */
		virtual void Draw(const ParticleRenderContext& a_context) = 0;
		/** @brief True when Prepare and Draw have work although no particle of the render class exists; they are skipped otherwise. */
		[[nodiscard]] virtual bool HasIdleWork() const { return false; }
	};

	/// Lets dependent features follow runtime resets and draw stages.
	class IParticleRuntimeObserver
	{
	public:
		virtual ~IParticleRuntimeObserver() = default;
		/// Runs on the thread that calls Reset, which may not be the render thread.
		virtual void OnRuntimeReset() {}
		/// Runs on the render thread after a stage's particles are drawn.
		virtual void OnStageDrawn(ParticleRenderStage) {}
		/// True when OnStageDrawn has GPU work for a stage although there are no particles to draw; an idle stage is not isolated otherwise.
		[[nodiscard]] virtual bool HasIdleWork(ParticleRenderStage) const { return false; }
	};

	struct RendererInfo
	{
		RenderClassID id{ kInvalidRoute };
		std::string stableKey;
		std::string name;
		std::uint32_t drawOrder{};
		bool enabled{};
		bool rendererPresent{};
		bool ready{};
		bool active{};
		std::uint32_t visibleCount{};
	};

	struct PersistentListInfo
	{
		PersistentListID id{ kInvalidRoute };
		std::string name;
		FeatureID ownerFeature{ kInvalidRoute };
		std::uint32_t activeCount{};
		std::uint32_t capacity{};
		float maintenanceIntervalSeconds{};
	};

	struct EventRouteInfo
	{
		EventRouteID id{ kInvalidRoute };
		std::string name;
		FeatureID ownerFeature{ kInvalidRoute };
		std::uint32_t produced{};
		std::uint32_t consumed{};
	};

	struct FeatureInfo
	{
		FeatureID id{ kInvalidRoute };
		std::string stableKey;
		// Zero means use the global particle capacity.
		std::uint32_t maximumLiveParticles{};
		std::uint32_t liveParticles{};
		std::uint64_t requestedParticles{};
		std::uint64_t grantedParticles{};
		std::uint64_t droppedParticles{};
		std::uint64_t budgetClampedParticles{};
	};

	class ParticleRuntime final
	{
	public:
		static ParticleRuntime& GetSingleton() noexcept;
		~ParticleRuntime();

		static constexpr std::uint32_t kMinimumCapacity = 8192;
		static constexpr std::uint32_t kMaximumCapacity = 524288;
		static constexpr std::uint32_t kSimulationClassCount =
			static_cast<std::uint32_t>(SimulationClass::kCount);
		static constexpr std::uint32_t kRibbonCount = 256;
		static constexpr std::uint32_t kRibbonParticles = kRibbonCount * 32;
		static constexpr std::uint32_t kRibbonWords = kRibbonCount * 4 + kRibbonParticles * 4 + 2;
		struct alignas(16) RibbonConstants
		{
			std::uint32_t particleBase, metadataBase, queueBase, queueCount;
		};
		static constexpr std::uint32_t kRenderClassCount = kMaxRenderClasses;
		static constexpr std::uint32_t kPersistentListCount = kMaxPersistentLifecycleLists;
		static constexpr std::uint32_t kEventRouteCount = kMaxEventRoutes;
		static constexpr std::uint32_t kRouteCount = kLifecycleRouteCount;
		static constexpr std::uint32_t kMaxBurstRequests = 128;
		static constexpr std::uint32_t kMaxPersistentEmitters = 1024;
		static constexpr std::uint32_t kMaxEmitterCommands = kMaxPersistentEmitters;
		static constexpr std::uint32_t kMaxFrameRequests =
			kMaxBurstRequests + kMaxPersistentEmitters;
		static constexpr std::uint32_t kEmissionChunkSize = 256;
		static constexpr std::uint32_t kMaxEmissionChunks =
			kMaxFrameRequests + (kMaximumCapacity + kEmissionChunkSize - 1U) / kEmissionChunkSize;
		// Native moving-force snapshots may retain two profiles per leased entry.
		static constexpr std::uint32_t kMaxSimulationProfiles = 2304;
		static constexpr std::uint32_t kMaxParticleTemplates = 64;
		static constexpr std::uint32_t kMaxEmissionProfiles = 64;
		static constexpr std::uint32_t kMaxCollisionRules =
			kMaxSimulationProfiles * kCollisionRuleSlots;
		static constexpr std::uint32_t kThreads = 64;

		static constexpr RenderClassID kDebugRenderClass = 0;
		static constexpr FeatureID kDebugFeature = 0;
		static constexpr SimulationProfileID kDebugNoCollisionProfile = 0;
		static constexpr SimulationProfileID kDebugWorldProfile = 1;
		static constexpr SimulationProfileID kDebugWorldWaterProfile = 2;
		static constexpr SimulationProfileID kDebugWorldPlayerProfile = 3;
		static constexpr ParticleTemplateID kDebugNoCollisionTemplate = 0;
		static constexpr ParticleTemplateID kDebugWorldTemplate = 1;
		static constexpr ParticleTemplateID kDebugWorldWaterTemplate = 2;
		static constexpr ParticleTemplateID kDebugWorldPlayerTemplate = 3;

		/** @brief Allocates the pool at a_capacity and creates every core buffer, view and constant buffer. */
		void SetupResources(std::uint32_t a_capacity);
		/** @brief Requests a pool reset on the next frame. */
		void Reset();
		/** @brief Drops every cached runtime shader. */
		void ClearShaderCache();

		/** @brief Queues a burst request; false when the CPU queue is full. */
		[[nodiscard]] bool QueueBurst(const BurstRequestGPU& a_request) noexcept;
		/// Emits debug particles at the world-space origin, normalizing the launch direction.
		[[nodiscard]] bool QueueDebugBurst(const float3& a_origin, const float3& a_forward) noexcept;

		/** @brief Registers a feature budget owner, reusing the id for a repeated stable key. */
		[[nodiscard]] FeatureID RegisterFeature(std::string_view a_stableKey);
		/** @brief Caps the feature's live particles; zero restores the global capacity. */
		[[nodiscard]] bool SetFeatureLiveParticleBudget(
			FeatureID a_feature,
			std::uint32_t a_maximumLiveParticles) noexcept;
		/** @brief Registered features with their live and cumulative counts. */
		[[nodiscard]] std::vector<FeatureInfo> FeatureInfos() const;

		/// Creates an emitter; returns an invalid handle on rejection.
		[[nodiscard]] EmitterHandle CreateEmitter(const EmitterDesc& a_desc) noexcept;
		/** @brief Replaces a live emitter's descriptor; false for a stale handle. */
		[[nodiscard]] bool UpdateEmitter(EmitterHandle a_handle, const EmitterDesc& a_desc) noexcept;
		/** @brief Destroys an emitter; false for a stale handle. */
		[[nodiscard]] bool DestroyEmitter(EmitterHandle a_handle) noexcept;

		/// Registers a persistent list; returns an invalid handle on rejection.
		[[nodiscard]] PersistentListHandle RegisterPersistentList(
			const PersistentListDesc& a_desc,
			IRestingParticleInputs* a_inputs = nullptr);
		/// Registers an event route; returns an invalid handle on rejection.
		[[nodiscard]] EventRouteHandle RegisterGPUEventConsumer(
			const EventConsumerDesc& a_desc,
			IGPUEventConsumer* a_consumer = nullptr);
		// The callback must remain alive until runtime teardown.
		[[nodiscard]] NewbornInitializerID RegisterNewbornInitializer(
			std::string_view a_stableKey,
			const NewbornInitializerDesc& a_desc,
			INewbornParticleInitializer* a_initializer);
		/// Registers a renderer whose callback must remain alive until runtime teardown.
		[[nodiscard]] RenderClassID RegisterRenderer(
			std::string_view a_stableKey,
			const RenderClassDesc& a_desc,
			IParticleRenderer* a_renderer);
		/** @brief Enables or disables one render class; false for an unknown id. */
		[[nodiscard]] bool SetRendererEnabled(RenderClassID a_id, bool a_enabled) noexcept;
		/// Adds an observer during feature setup; it must remain alive until runtime teardown.
		void AddObserver(IParticleRuntimeObserver* a_observer);
		/// Notifies observers that a render stage has been drawn.
		void NotifyStageDrawn(ParticleRenderStage a_stage);
		/// True when the last simulated frame has particles to draw in a stage, or an observer has work for it anyway.
		[[nodiscard]] bool HasStageWork(ParticleRenderStage a_stage) const;
		/** @brief Registered renderers with their readiness and visible counts. */
		[[nodiscard]] std::vector<RendererInfo> RendererInfos() const;
		/** @brief Registered persistent lists with their active counts. */
		[[nodiscard]] std::vector<PersistentListInfo> PersistentListInfos() const;
		/** @brief Registered event routes with their produced and consumed counts. */
		[[nodiscard]] std::vector<EventRouteInfo> EventRouteInfos() const;
		/** @brief Asks a feature's particles to drain; returns how many were requested. */
		[[nodiscard]] std::uint32_t RequestFeatureDrain(std::uint32_t a_ownerFeature) noexcept;

		/** @brief The collision providers the published templates and lists need this frame. */
		[[nodiscard]] std::uint32_t RequiredCollisionProviders() const noexcept
		{
			return static_cast<std::uint32_t>(
				collisionProviderActivityState.load(std::memory_order_acquire) >> 32U);
		}

		/**
		 * @brief Advances the time since the pool last held particles or queued work; call once per frame before RunFrame.
		 * @param a_demand True when a caller needs the simulation although no particle exists yet.
		 * @return Unpaused seconds the pool has been empty; zero while anything is left to simulate.
		 */
		double UpdateIdle(float a_deltaTime, bool a_demand);
		/** @brief The value the last UpdateIdle returned. */
		[[nodiscard]] double EmptySeconds() const noexcept { return idleTracker.EmptySeconds(); }
		/** @brief Simulated seconds since the last particle that wind can move; zero while one may be alive. */
		[[nodiscard]] double WindEmptySeconds() const noexcept { return activity.WindEmptySeconds(); }
		/** @brief True while a route can receive events or its consumer's visuals may still show. */
		[[nodiscard]] bool EventRouteActive(EventRouteID a_id) const noexcept;
		[[nodiscard]] bool AnyEventRouteActive() const noexcept;
		/**
		 * @brief Stands in for RunFrame while there are no particles to simulate or draw.
		 * @param a_captureCamera Provides PendingWorldCamera for other post-world draws.
		 */
		void SkipFrame(float a_deltaTime, bool a_captureCamera);
		/** @brief Simulates one frame from unpaused game time; false when no frame can be submitted. */
		bool RunFrame(float a_deltaTime);
		/// Draws the current frame's pre-decal classes before vanilla blended decals.
		void DrawPreDecals();
		/// Draws the current frame's deferred classes after successful RunFrame.
		void DrawDeferred();
		/** @brief Draws the current frame's post-composite classes. */
		void DrawPostComposite();

		/** @brief Draws the current frame's post-world classes and releases the late frame. */
		void DrawPostWorld();
		/// Returns a borrowed camera buffer, or nullptr when no late frame is pending.
		ID3D11Buffer* PendingWorldCamera() const noexcept { return postWorldPending ? cameraFrameSnapshot.get() : nullptr; }
		/// Returns the borrowed b13 eye-remap buffer, or nullptr outside VR.
		ID3D11Buffer* StereoConstants() const noexcept { return stereoConstants ? stereoConstants->CB() : nullptr; }
		/** @brief True while the scene target expects gamma-encoded colour. */
		[[nodiscard]] static bool SceneTargetIsGamma() noexcept;

		/** @brief Overwrites a registered simulation profile; invalid ids are counted and ignored. */
		void SetSimulationProfile(SimulationProfileID a_id, const SimulationProfileGPU& a_profile);
		/** @brief Registers a simulation profile by stable key; returns an invalid id on rejection. */
		[[nodiscard]] SimulationProfileID RegisterSimulationProfile(
			std::string_view a_stableKey,
			const SimulationProfileGPU& a_profile);
		/** @brief Sets the response for one collision channel of a simulation profile. */
		void SetCollisionRule(
			SimulationProfileID a_profileID,
			CollisionChannel a_channel,
			const CollisionRuleGPU& a_rule);
		/** @brief Overwrites a registered particle template; invalid ids are counted and ignored. */
		void SetParticleTemplate(ParticleTemplateID a_id, const ParticleTemplateGPU& a_template);
		/** @brief Registers a particle template by stable key; returns an invalid id on rejection. */
		[[nodiscard]] ParticleTemplateID RegisterParticleTemplate(
			std::string_view a_stableKey,
			const ParticleTemplateGPU& a_template);
		/** @brief Overwrites a registered emission profile; invalid ids are counted and ignored. */
		void SetEmissionProfile(EmissionProfileID a_id, const EmissionProfileGPU& a_profile);
		/** @brief Registers an emission profile by stable key; returns an invalid id on rejection. */
		[[nodiscard]] EmissionProfileID RegisterEmissionProfile(
			std::string_view a_stableKey,
			const EmissionProfileGPU& a_profile);

		/** @brief True once the core resources and shaders are ready and RunFrame can submit. */
		[[nodiscard]] bool Ready() const noexcept { return ready; }
		/** @brief True while the runtime's shaders are still compiling, so not being ready is not a failure yet. */
		[[nodiscard]] bool ShadersPending() const noexcept { return shaders.Pending(); }
		/** @brief Slot count of the current pool. */
		[[nodiscard]] std::uint32_t Capacity() const noexcept { return capacity; }
		/** @brief Frames submitted since the last resource setup. */
		[[nodiscard]] std::uint64_t FrameCounter() const noexcept { return frameCounter; }
		/// Render-thread simulation time, excluding pauses and discarded time above the step limit.
		[[nodiscard]] double SimulatedSeconds() const noexcept { return simulatedSeconds; }
		/// Most recent asynchronously read-back counter snapshot.
		[[nodiscard]] const DiagnosticsSnapshot& Diagnostics() const noexcept { return diagnostics; }
		/// Writes the actor-collision simulation buffers and counters to directory.
		void DumpActorCollisionInputs(const std::filesystem::path& directory) const;
		/** Override scheduling cadence for session-only DevBench comparisons; zero disables it. */
		void SetReorderInterval(std::uint32_t interval) noexcept { reorderInterval.store((std::min)(interval, 64U), std::memory_order_relaxed); }

	private:
		std::atomic_uint32_t reorderInterval{ 4 };
		class DebugParticleRenderer;
		ParticleRuntime();

		enum Counter : std::uint32_t
		{
			kFreeTop,
			kDynamicA = 1,
			kDynamicB = kDynamicA + kSimulationClassCount,
			kRender = kDynamicB + kSimulationClassCount,
			kFrameCulled = kRender + kRenderClassCount,
			kAllocated,
			kHighWater,
			kBurstRequests,
			kRequestedParticles,
			kGrantedParticles,
			kDroppedParticles,
			kRecycledParticles,
			kInvalidProfiles,
			kListOverflows,
			kEventOverflows,
			kCollisionQueries,
			kCollisionHits = kCollisionQueries + kCollisionQueryChannelCount,
			kCollisionResponses = kCollisionHits + kCollisionQueryChannelCount,
			kInvalidCollisionRules = kCollisionResponses + kCollisionResponseCount,
			kPersistentA,
			kPersistentB = kPersistentA + kPersistentListCount,
			kFrameRequestCount = kPersistentB + kPersistentListCount,
			kEmissionChunkCount,
			kFrameActiveEmitterCount,
			kEmitterCreatesApplied,
			kEmitterUpdatesApplied,
			kEmitterDestroysApplied,
			kPersistentRequests,
			kPersistentParticlesRequested,
			kPersistentParticlesGranted,
			kPersistentParticlesDropped,
			kInvalidEmitterCommands,
			kRequestArenaOverflows,
			kEmissionChunkOverflows,
			kRoute = kEmissionChunkOverflows + 1,
			kEventCount = kRoute + kRouteCount,
			kEventsProducedByRoute,
			kEventsConsumedByRoute = kEventsProducedByRoute + kEventRouteCount,
			kStaleReferences = kEventsConsumedByRoute + kEventRouteCount,
			kDuplicateRoutes,
			kInvalidDestinations,
			kQuarantinedParticles,
			kFreeReturns,
			kMaintenanceRuns,
			kDynamicTransitions,
			kPersistentTransitions = kDynamicTransitions + kSimulationClassCount,
			kRenderCandidates = kPersistentTransitions + kPersistentListCount,
			kRenderFrustumCulled,
			kRenderDistanceCulled,
			kRenderDisabledOrMissing,
			kRenderInvalidClass,
			kRenderStaleReferences,
			kRenderBinOverflows,
			kFeatureLive = kRenderBinOverflows + 1,
			kFeatureRequested = kFeatureLive + kMaxParticleFeatures,
			kFeatureGranted = kFeatureRequested + kMaxParticleFeatures,
			kFeatureDropped = kFeatureGranted + kMaxParticleFeatures,
			kFeatureBudgetClamped = kFeatureDropped + kMaxParticleFeatures,
			kCounterCount = kFeatureBudgetClamped + kMaxParticleFeatures
		};

		struct alignas(16) FrameConstants
		{
			std::uint32_t capacity{};
			std::uint32_t listSegmentCapacity{};
			std::uint32_t inputCounterBase{};
			std::uint32_t outputCounterBase{};

			std::uint32_t dispatchClass{};
			std::uint32_t persistentRebuildMask{};
			std::uint32_t simulationProfileCount{};
			std::uint32_t particleTemplateCount{};

			float deltaTime{};
			std::uint32_t renderClassCount{ kRenderClassCount };
			std::uint32_t renderCounterBase{ kRender };
			std::uint32_t frameCulledCounter{ kFrameCulled };

			std::uint32_t freeTopCounter{ kFreeTop };
			std::uint32_t allocatedCounter{ kAllocated };
			std::uint32_t highWaterCounter{ kHighWater };
			std::uint32_t diagnosticsBase{ kBurstRequests };

			std::uint32_t registeredFeatureCount{};
			std::uint32_t featureLiveCounterBase{ kFeatureLive };
			std::uint32_t featureRequestedCounterBase{ kFeatureRequested };
			std::uint32_t featureGrantedCounterBase{ kFeatureGranted };

			std::uint32_t featureDroppedCounterBase{ kFeatureDropped };
			std::uint32_t featureBudgetClampedCounterBase{ kFeatureBudgetClamped };
			std::uint32_t pad[2]{};
		};
		STATIC_ASSERT_ALIGNAS_16(FrameConstants);
		static_assert(sizeof(FrameConstants) == 96);

		// Exact mirror of the collision-provider and optional budget constants at b1.
		struct alignas(16) CollisionFrameConstants
		{
			std::uint32_t radialDepthAvailable{};
			std::uint32_t solidHeightAvailable{};
			std::uint32_t waterHeightAvailable{};
			std::uint32_t actorCount{};

			float2 solidCenter{};
			float solidHalfExtent{};
			float solidTexelSize{};

			float2 waterCenter{};
			float waterHalfExtent{};
			float waterTexelSize{};

			float3 collisionFramePadding{};
			std::uint32_t collisionRuleCount{};
			float3 radialOrigin{};
			float radialRange{};
			float4 actorCollisionSphere{};
		};
		STATIC_ASSERT_ALIGNAS_16(CollisionFrameConstants);
		static_assert(sizeof(CollisionFrameConstants) == 96);

		struct alignas(16) EmitterFrameConstants
		{
			std::uint32_t maxEmitters{ kMaxPersistentEmitters };
			std::uint32_t activeEmitterCount{};
			std::uint32_t cpuRequestCount{};
			std::uint32_t emitterCommandCount{};

			std::uint32_t maxFrameRequests{ kMaxFrameRequests };
			std::uint32_t maxEmissionChunks{ kMaxEmissionChunks };
			std::uint32_t frameRequestCounter{ kFrameRequestCount };
			std::uint32_t emissionChunkCounter{ kEmissionChunkCount };

			std::uint32_t activeEmitterCounter{ kFrameActiveEmitterCount };
			std::uint32_t emitterDiagnosticsBase{ kEmitterCreatesApplied };
			std::uint32_t planningPriority{};

			std::uint32_t emissionChunkSize{ kEmissionChunkSize };
			std::uint32_t emissionProfileCount{};
			float deltaTime{};
			std::uint32_t readyInitializerMask{};

			std::uint32_t planningFeature{ kInvalidRoute };

			float3 playerPosition{};
			float maximumEmitterDistanceSquared{};
		};
		STATIC_ASSERT_ALIGNAS_16(EmitterFrameConstants);
		static_assert(sizeof(EmitterFrameConstants) == 80);

		struct alignas(16) LifecycleFrameConstants
		{
			std::uint32_t routeCounterBase{ kRoute };
			std::uint32_t eventCountCounter{ kEventCount };
			std::uint32_t eventCapacity{};
			std::uint32_t routeEpoch{ 1 };

			std::uint32_t persistentCounterBaseA{ kPersistentA };
			std::uint32_t persistentCounterBaseB{ kPersistentB };
			std::uint32_t persistentDestinationParityMask{};
			std::uint32_t persistentListCount{};

			std::uint32_t eventsProducedCounterBase{ kEventsProducedByRoute };
			std::uint32_t eventsConsumedCounterBase{ kEventsConsumedByRoute };
			std::uint32_t lifecycleDiagnosticsBase{ kStaleReferences };
			std::uint32_t dispatchRoute{};

			std::uint32_t maintenanceList{};
			std::uint32_t maintenancePolicy{};
			float maintenanceElapsed{};
			std::uint32_t retiringOwnerFeature{ kInvalidRoute };
		};
		STATIC_ASSERT_ALIGNAS_16(LifecycleFrameConstants);
		static_assert(sizeof(LifecycleFrameConstants) == 64);

		struct alignas(16) RenderFrameConstants
		{
			std::uint32_t diagnosticsBase{ kRenderCandidates };
			std::uint32_t registeredClassCount{};
			std::uint32_t classCapacity{ kRenderClassCount };
			std::uint32_t indexBase{ kCounterCount };
		};
		STATIC_ASSERT_ALIGNAS_16(RenderFrameConstants);
		static_assert(sizeof(RenderFrameConstants) == 16);

		struct alignas(16) StereoData
		{
			float alphaTestRef = 0.0f;
			float stereoEnabled = 1.0f;
			float2 eyeOffsetScale{ -0.5f, 0.5f };
			float4 eyeClipEdge[2]{ { -1.0f, 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f } };
		};
		static_assert(sizeof(StereoData) == 48);

		enum class CPUSlotState : std::uint8_t
		{
			kFree,
			kLive,
			kPendingDestroy
		};

		enum class BurstSlotState : std::uint8_t
		{
			kEmpty,
			kWriting,
			kReady,
			kReading
		};

		struct BurstQueueSlot
		{
			std::atomic<BurstSlotState> state{ BurstSlotState::kEmpty };
			BurstRequestGPU request{};
			std::uint32_t generation{};
		};

		enum class PendingEmitterOperation : std::uint8_t
		{
			kNone,
			kCreate,
			kUpdate,
			kDestroy,
			kCancelCreate
		};

		struct CPUEmitterSlot
		{
			EmitterDesc desired{};
			std::uint32_t generation{};
			CPUSlotState state{ CPUSlotState::kFree };
			PendingEmitterOperation pending{ PendingEmitterOperation::kNone };
			bool queued{};
		};

		struct EmitterUploadCounts
		{
			std::uint32_t commands{};
			std::uint32_t activeEmitters{};
			std::uint32_t initializerMask{};
		};

		struct PersistentListSlot
		{
			PersistentListDesc desc{};
			std::string profilerName;
			IRestingParticleInputs* restingInputs{};
			std::uint32_t generation{};
			std::uint32_t currentArena{};
			float elapsedSeconds{};
			bool registered{};
			bool drainRequested{};
			bool drainThisFrame{};
			bool rebuildThisFrame{};
			bool occupied{};
		};

		struct EventConsumerSlot
		{
			EventConsumerDesc desc{};
			IGPUEventConsumer* consumer{};
			std::uint32_t generation{};
			bool registered{};
		};

		struct NewbornInitializerSlot
		{
			std::string stableKey;
			NewbornInitializerDesc desc{};
			INewbornParticleInitializer* initializer{};
			bool registered{};
			bool setupPending{ true };
		};

		struct InitializerExecutionSlot
		{
			NewbornInitializerID id{};
			INewbornParticleInitializer* initializer{};
			NewbornInitializerDesc desc{};
		};

		struct RendererSlot
		{
			std::string stableKey;
			RenderClassDesc desc{};
			IParticleRenderer* renderer{};
			bool registered{};
			bool setupPending{ true };
		};

		struct RendererExecutionSlot
		{
			RenderClassID renderClass{};
			IParticleRenderer* renderer{};
			RenderClassDesc desc{};
			bool enabled{};
		};

		struct DiagnosticsReadbackMeta
		{
			std::uint32_t arena{};
			std::uint32_t persistentParity{};
			std::uint32_t renderClassCount{};
			std::uint32_t featureCount{};
			std::uint64_t frame{};
			std::uint64_t rejectedCPUCommands{};
			std::uint64_t rejectedCPUParticles{};
			std::uint64_t rejectedEmitterCommands{};
			std::uint64_t rejectedEmitterHandles{};
			std::uint64_t activityEpoch{};
			FeatureActivity<kMaxParticleFeatures>::RequestEpochs featureEpochs{};
			std::array<std::uint64_t, kMaxParticleFeatures> rejectedCPURequestedByFeature{};
			std::array<std::uint64_t, kMaxParticleFeatures> rejectedCPUDroppedByFeature{};
		};

		void CreateCoreBuffers();
		void CreateReadbackResources();
		void CreateIndirectBuffers();
		void CreateRenderStates();
		void EnsureShaders();
		void UpdateShaders();
		/** @brief Copies the main view's constants, which later passes overwrite; false when the game has none. */
		[[nodiscard]] bool CaptureCamera();
		bool ShadersReady() const noexcept;
		[[nodiscard]] bool CoreResourcesReady() const noexcept;
		void InitializePool();
		void ResetBurstQueue() noexcept;
		[[nodiscard]] bool ReserveBurstSlots(std::span<std::uint32_t> a_slots) noexcept;
		void PublishBurstSlot(
			std::uint32_t a_slot,
			const BurstRequestGPU& a_request,
			std::uint32_t a_generation) noexcept;
		void ResetEmitterRegistry();
		void UploadDirtyConfiguration();
		void UploadRouteDescriptors();
		void SetupRegisteredRenderers();
		void SetupRegisteredInitializers();
		void RefreshInitializerExecutionPlan();
		void RefreshRenderClassConfiguration();
		[[nodiscard]] CollisionFrameConstants BuildCollisionFrameConstants() const noexcept;
		[[nodiscard]] std::uint32_t InitializerMaskForTemplate(ParticleTemplateID a_template) const noexcept;
		/// A newborn initializer that picks another profile must stay within the uses of its template's profile.
		[[nodiscard]] ParticleUses UsesForTemplate(ParticleTemplateID a_template) const noexcept;
		/// Adds the uses of a profile and of those its collisions switch to; a chain longer than a_transitions counts as using everything.
		void AddProfileUses(SimulationProfileID a_profile, std::uint32_t a_transitions, ParticleUses& a_uses) const noexcept;
		void RefreshActiveRenderers();
		std::uint32_t UploadBurstRequests(std::uint32_t& a_initializerMask);
		EmitterUploadCounts UploadEmitterCommands();
		void CopyBurstRequestsToUnifiedArena(std::uint32_t a_requestCount);
		void ResetTransientCounters(
			const FrameConstants& a_constants,
			const EmitterFrameConstants& a_emitterConstants,
			const LifecycleFrameConstants& a_lifecycleConstants);
		void ReclassifyDynamicParticles(FrameConstants& a_constants);
		void ResetDynamicOutputCounters(const FrameConstants& a_constants);
		void ApplyEmitterCommands(const EmitterFrameConstants& a_constants);
		void BuildSimulationArguments(const FrameConstants& a_constants);
		void MaintainPersistentLists(
			const FrameConstants& a_constants,
			const LifecycleFrameConstants& a_lifecycleConstants);
		void Simulate(const FrameConstants& a_constants, const CollisionFrameConstants& collisionConstants);
		void ReorderDynamicParticles(const FrameConstants& a_constants);
		void UpdatePersistentEmitters(const EmitterFrameConstants& a_emitterConstants);
		void PlanAndInitialize(const EmitterFrameConstants& a_emitterConstants);
		void InitializeFeatureNewborns(
			const EmitterFrameConstants& a_emitterConstants,
			const CollisionFrameConstants& collisionConstants);
		void BuildRouteArguments();
		void TransitionRoutes(const LifecycleFrameConstants& a_lifecycleConstants);
		void ConsumeEvents(const LifecycleFrameConstants& a_lifecycleConstants);
		void MergeFreeReturns(const LifecycleFrameConstants& a_lifecycleConstants);
		void BindVisibilityInputs();
		void ClassifyUnmaintained(const FrameConstants& a_constants);
		void PrepareRibbons();
		void BuildRenderArguments(const FrameConstants& a_constants);
		void PrepareAndDrawRenderers(ParticleRenderStage a_stage);
		void DrawBuiltinDebug(const ParticleRenderContext& a_context);
		void QueueDiagnosticsReadback();
		void ReadDiagnostics(const D3D11_MAPPED_SUBRESOURCE& a_mapped, const DiagnosticsReadbackMeta& a_meta);
		void UnbindComputeResources() const;

		[[nodiscard]] std::uint32_t CurrentCounterBase() const noexcept;
		[[nodiscard]] std::uint32_t OutputCounterBase() const noexcept;
		[[nodiscard]] static PersistentEmitterGPU BuildEmitterGPU(
			const EmitterDesc& a_desc,
			std::uint32_t a_generation) noexcept;
		void RefreshCollisionProviderConfiguration() noexcept;
		[[nodiscard]] std::uint32_t CollisionProvidersForTemplate(
			ParticleTemplateID a_template) const noexcept;
		[[nodiscard]] std::uint32_t EmitterCollisionProviderMask(
			const EmitterDesc& a_desc) const noexcept;
		void RecordCollisionProviderActivity(std::uint32_t a_mask) noexcept;
		[[nodiscard]] std::uint32_t CollisionProviderActivityEpoch() const noexcept;
		void ReconcileCollisionProviders(
			std::uint32_t a_sampledEpoch,
			std::uint32_t a_requiredMask) noexcept;

		std::uint32_t capacity{};
		std::uint32_t currentArena{};
		std::uint32_t persistentParityMask{};
		std::uint32_t persistentDestinationParityMask{};
		std::uint32_t routeEpoch{ 1 };
		std::uint64_t frameCounter{};
		double simulatedSeconds{};
		IdleTracker idleTracker;
		FeatureActivity<kMaxParticleFeatures> activity;
		std::uint32_t activeStages{};
		bool postCompositePending{};
		bool postWorldPending{};
		bool ready{};
		bool configurationDirty{ true };
		std::atomic_bool routeDescriptorConfigurationDirty{ true };
		std::atomic_bool resetPending{};
		std::atomic_bool simulationProfileReclassificationPending{};

		std::array<BurstQueueSlot, kMaxBurstRequests> burstQueue{};
		std::atomic<std::uint32_t> burstReservationCursor{};
		std::atomic<std::uint32_t> burstQueueGeneration{ 1U };
		std::atomic<std::uint64_t> rejectedCPUCommands{};
		std::atomic<std::uint64_t> rejectedCPUParticles{};
		std::atomic<std::uint64_t> rejectedEmitterCommands{};
		std::atomic<std::uint64_t> rejectedEmitterHandles{};
		// [63:32] conservative provider mask, [31:0] producer activity epoch; single CAS avoids racing clears.
		std::atomic<std::uint64_t> collisionProviderActivityState{};
		std::array<std::atomic<std::uint32_t>, kSimulationClassCount>
			simulationClassCollisionProviderMasks{};
		std::array<std::atomic<std::uint32_t>, kMaxParticleTemplates>
			particleTemplateCollisionProviderMasks{};
		std::array<std::atomic<std::uint32_t>, kPersistentListCount>
			persistentListCollisionProviderMasks{};
		std::uint32_t submittedActivityEpoch{};
		std::atomic<std::uint32_t> registeredFeatureCount{};
		std::array<std::atomic<std::uint64_t>, kMaxParticleFeatures>
			rejectedCPURequestedByFeature{};
		std::array<std::atomic<std::uint64_t>, kMaxParticleFeatures>
			rejectedCPUDroppedByFeature{};

		std::array<CPUEmitterSlot, kMaxPersistentEmitters> emitterSlots{};
		std::array<BurstRequestGPU, kMaxBurstRequests> burstUploadScratch{};
		std::array<EmitterCommandGPU, kMaxEmitterCommands> emitterCommandScratch{};
		std::array<EmitterHandle, kMaxPersistentEmitters> activeEmitterScratch{};
		std::array<std::atomic<std::uint32_t>, kMaxPersistentEmitters>
			liveEmitterCollisionProviderMasks{};
		std::array<std::uint32_t, kMaxEmitterCommands> dirtyEmitterSlots{};
		std::uint32_t dirtyEmitterCount{};
		std::vector<std::uint32_t> freeEmitterSlots;

		std::array<PersistentListSlot, kPersistentListCount> persistentLists{};
		std::array<EventConsumerSlot, kEventRouteCount> eventConsumers{};
		std::uint32_t registeredPersistentListCount{};
		std::uint32_t registeredEventRouteCount{};
		std::uint32_t publishedPersistentListCount{};
		std::array<std::uint32_t, kPersistentListCount> pendingFeatureDrains{};
		std::uint32_t pendingFeatureDrainCount{};

		std::array<NewbornInitializerSlot, kMaxNewbornInitializers> newbornInitializers{};
		std::array<InitializerExecutionSlot, kMaxNewbornInitializers> initializerExecutionPlan{};
		std::uint32_t registeredNewbornInitializerCount{};
		std::uint32_t initializerExecutionCount{};
		std::atomic<std::uint64_t> initializerConfigurationGeneration{ 1 };
		std::uint64_t publishedInitializerConfigurationGeneration{};
		std::atomic_bool initializerSetupPending{};

		std::array<RendererSlot, kRenderClassCount> renderers{};
		std::vector<IParticleRuntimeObserver*> observers;
		std::array<RendererExecutionSlot, kRenderClassCount> rendererExecutionPlan{};
		// Byte-addressed so RenderClassGPU's alignas(16) does not pad ParticleRuntime under MSVC /WX.
		std::array<std::byte, sizeof(RenderClassGPU) * kRenderClassCount>
			renderClassGPUDescriptorBytes{};
		std::uint32_t registeredRenderClassCount{};
		std::uint32_t rendererExecutionCount{};
		std::atomic<std::uint64_t> rendererConfigurationGeneration{ 1 };
		std::uint64_t publishedRendererConfigurationGeneration{};
		std::atomic_bool rendererSetupPending{};
		std::unique_ptr<DebugParticleRenderer> debugRenderer;

		std::vector<SimulationProfileGPU> simulationProfiles;
		std::vector<CollisionRuleGPU> collisionRules;
		std::vector<ParticleTemplateGPU> particleTemplates;
		std::vector<EmissionProfileGPU> emissionProfiles;
		std::vector<std::string> simulationProfileKeys;
		std::vector<std::string> particleTemplateKeys;
		std::vector<std::string> emissionProfileKeys;
		std::vector<std::string> featureKeys;
		std::vector<ParticleFeatureGPU> features;
		std::atomic<std::uint64_t> featureConfigurationGeneration{ 1 };
		std::uint64_t uploadedFeatureConfigurationGeneration{};

		std::unique_ptr<Buffer> positionAge;
		std::unique_ptr<Buffer> velocityLifetime;
		std::unique_ptr<Buffer> appearance;
		std::unique_ptr<Buffer> metadata;
		std::unique_ptr<ConstantBuffer> restingCB;
		std::unique_ptr<Buffer> contactData;
		std::unique_ptr<Buffer> particleAuxiliaryState;
		std::unique_ptr<Buffer> freeIDs;
		std::unique_ptr<Buffer> counters;
		std::array<std::unique_ptr<Buffer>, 2> dynamicArenas;
		std::unique_ptr<Buffer> reorderScratch;
		std::array<std::unique_ptr<Buffer>, 2> persistentArenas;
		std::unique_ptr<Buffer> routeArena;
		std::unique_ptr<Buffer> routeDescriptors;
		std::unique_ptr<Buffer> eventArena;
		winrt::com_ptr<ID3D11ShaderResourceView> renderIndexSRV;
		std::unique_ptr<Buffer> renderClassBuffer;
		std::unique_ptr<Buffer> burstUpload;
		std::unique_ptr<Buffer> frameRequests;
		std::unique_ptr<Buffer> emissionChunks;
		std::unique_ptr<Buffer> emitterStates;
		std::unique_ptr<Buffer> emitterCommandUpload;
		std::unique_ptr<Buffer> activeEmitterUpload;
		std::unique_ptr<Buffer> simulationProfileBuffer;
		std::unique_ptr<Buffer> collisionRuleBuffer;
		std::unique_ptr<Buffer> particleTemplateBuffer;
		std::unique_ptr<Buffer> emissionProfileBuffer;
		std::unique_ptr<Buffer> featureBuffer;
		std::unique_ptr<ConstantBuffer> frameCB;
		std::unique_ptr<ConstantBuffer> stereoConstants;
		winrt::com_ptr<ID3D11Buffer> cameraFrameSnapshot;
		std::array<float, 16> classifiedViewProjection{};
		bool lateCameraChangeLogged{};
		std::unique_ptr<ConstantBuffer> collisionFrameCB;
		std::unique_ptr<ConstantBuffer> emitterFrameCB;
		std::unique_ptr<ConstantBuffer> lifecycleFrameCB;
		std::unique_ptr<ConstantBuffer> renderFrameCB;
		std::unique_ptr<ConstantBuffer> ribbonCB;
		winrt::com_ptr<ID3D11ShaderResourceView> ribbonDataSRV;
		std::unique_ptr<Buffer> ribbonDrawArgs;
		winrt::com_ptr<ID3D11ComputeShader> ribbonSimulationCS, ribbonPrepareCS;

		std::unique_ptr<Buffer> simulationDispatchArgs;
		std::unique_ptr<Buffer> emissionDispatchArgs;
		std::unique_ptr<Buffer> renderDrawArgs;
		std::unique_ptr<Buffer> renderPreparationArgs;
		std::unique_ptr<Buffer> routeDispatchArgs;
		std::unique_ptr<Buffer> eventDispatchArgs;
		std::unique_ptr<Buffer> persistentDispatchArgs;

		static constexpr std::uint32_t kReadbackSlots = 3;
		static constexpr std::uint32_t kReadbackCadence = 15;
		Util::StagingReadbackRing<ID3D11Buffer, kReadbackSlots, DiagnosticsReadbackMeta> diagnosticsReadback;
		DiagnosticsSnapshot diagnostics{};

		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> resetCountersCS;
		winrt::com_ptr<ID3D11ComputeShader> resetDynamicCountersCS;
		winrt::com_ptr<ID3D11ComputeShader> buildSimulationArgsCS;
		winrt::com_ptr<ID3D11ComputeShader> emissionPlanCS;
		winrt::com_ptr<ID3D11ComputeShader> emissionCS;
		winrt::com_ptr<ID3D11ComputeShader> applyEmitterCommandsCS;
		winrt::com_ptr<ID3D11ComputeShader> updateEmittersCS;
		winrt::com_ptr<ID3D11ComputeShader> simulationCS;
		winrt::com_ptr<ID3D11ComputeShader> indexParticlesCS, reorderParticlesCS;
		winrt::com_ptr<ID3D11ComputeShader> reclassifySimulationProfilesCS;
		winrt::com_ptr<ID3D11ComputeShader> classifyPersistentCS;
		winrt::com_ptr<ID3D11ComputeShader> buildRenderArgsCS;
		winrt::com_ptr<ID3D11ComputeShader> buildRouteArgsCS;
		winrt::com_ptr<ID3D11ComputeShader> transitionCS;
		winrt::com_ptr<ID3D11ComputeShader> freeClaimCS;
		winrt::com_ptr<ID3D11ComputeShader> freeMergeCS;
		winrt::com_ptr<ID3D11ComputeShader> builtinMaintenanceCS;
		winrt::com_ptr<ID3D11ComputeShader> countEventConsumerCS;
		winrt::com_ptr<ID3D11VertexShader> debugVS;
		winrt::com_ptr<ID3D11PixelShader> debugPS;
		winrt::com_ptr<ID3D11BlendState> debugBlendState;
		winrt::com_ptr<ID3D11DepthStencilState> debugDepthState;
		winrt::com_ptr<ID3D11RasterizerState> debugRasterizerState;
		winrt::com_ptr<ID3D11SamplerState> spawnHeightSampler;
		winrt::com_ptr<ID3D11SamplerState> rippleSampler;
	};
}
