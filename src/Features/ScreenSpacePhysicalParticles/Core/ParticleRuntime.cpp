#include "ParticleRuntime.h"
#include "Features/SnowTransport.h"
#include "Utils/ActorUtils.h"

#include "Deferred.h"
#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Collision/ActorCollisionProvider.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/WindField.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/ScreenSpacePhysicalParticles/RadialDepthCubemap.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/WaterRipples.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace ScreenSpacePhysicalParticles::Core
{
	void ParticleRuntime::DumpActorCollisionInputs(const std::filesystem::path& directory) const
	{
		if (!ready)
			return;
		const auto save = [&](const char* name, ID3D11Buffer* buffer) {
			if (buffer)
				Util::SaveBufferToFile(globals::d3d::device, globals::d3d::context, directory / name, buffer, "SSPP::ReadbackStaging");
		};
		save("positions.bin", positionAge->resource.get());
		save("velocities.bin", velocityLifetime->resource.get());
		save("metadata.bin", metadata->resource.get());
		save("appearance.bin", appearance->resource.get());
		save("contact.bin", contactData->resource.get());
		save("dynamic.bin", dynamicArenas[currentArena]->resource.get());
		save("profiles.bin", simulationProfileBuffer->resource.get());
		save("rules.bin", collisionRuleBuffer->resource.get());
		save("counters.bin", counters->resource.get());
		save("events.bin", eventArena->resource.get());
		save("camera-snapshot.bin", cameraFrameSnapshot.get());
		save("camera-current.bin", *globals::game::perFrame.get());
		const auto saveTexture = [&](const char* name, ID3D11ShaderResourceView* view) {
			if (!view)
				return;
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			auto texture = resource.try_as<ID3D11Texture2D>();
			if (texture)
				Util::SaveTextureToFile(globals::d3d::device, globals::d3d::context, directory / name, texture.get());
		};
		const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
		saveTexture("grass-masks.dds", Util::AsReal(targets[MASKS].SRV));
		saveTexture("grass-motion.dds", Util::AsReal(targets[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV));
		saveTexture("grass-depth.dds", Util::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV));
		std::ofstream file(directory / "particles.json");
		file << nlohmann::json{ { "capacity", capacity }, { "arena", currentArena }, { "frame", frameCounter }, { "profiles", simulationProfileKeys }, { "dynamicCounter", currentArena == 0 ? kDynamicA : kDynamicB }, { "collisionQueries", kCollisionQueries }, { "collisionHits", kCollisionHits }, { "collisionResponses", kCollisionResponses }, { "eventsProduced", kEventsProducedByRoute }, { "eventsConsumed", kEventsConsumedByRoute }, { "eventCount", kEventCount } }.dump(2);
	}

	namespace
	{
		constexpr std::uint32_t kReorderMinimumActiveParticles = 4096;
		constexpr float kMaximumFrameDeltaSeconds = 1.0F / 20.0F;
		constexpr std::uint32_t kMaximumProfileTransitions = 3;

		constexpr std::uint32_t StageBit(ParticleRenderStage a_stage) noexcept { return 1U << static_cast<std::uint32_t>(a_stage); }

		using Util::CreateStructuredBuffer;

		float ClampFrameDelta(float a_deltaTime) noexcept
		{
			return std::clamp(a_deltaTime, 0.0F, kMaximumFrameDeltaSeconds);
		}

		float3 NormalizeAxis(const float3& a_value) noexcept
		{
			const auto normalized = Util::SafeNormalize(a_value);
			return normalized.LengthSquared() > 0.0F ? normalized : float3{ 0.0F, 1.0F, 0.0F };
		}

		void UploadDynamicBuffer(Buffer& a_buffer, const void* a_data, std::size_t a_bytes, bool a_clear)
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			DX::ThrowIfFailed(globals::d3d::context->Map(
				a_buffer.resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			if (a_clear)
				std::memset(mapped.pData, 0, a_buffer.desc.ByteWidth);
			std::memcpy(mapped.pData, a_data, a_bytes);
			globals::d3d::context->Unmap(a_buffer.resource.get(), 0);
		}

		using Util::AreFinite;
		using Util::IsFinite;

		[[nodiscard]] bool IsValidDistribution(
			const ScalarDistributionGPU& a_distribution) noexcept
		{
			return AreFinite(
					   a_distribution.range.x,
					   a_distribution.range.y,
					   a_distribution.shape) &&
			       a_distribution.type <=
			           static_cast<std::uint32_t>(DistributionType::kBiasHigh);
		}

		template <class... Distributions>
		[[nodiscard]] bool AreValidDistributions(
			const Distributions&... a_distributions) noexcept
		{
			return (... && IsValidDistribution(a_distributions));
		}

		[[nodiscard]] bool IsValidEmissionProfile(
			const EmissionProfileGPU& a_profile) noexcept
		{
			return AreValidDistributions(
					   a_profile.initialSpeed,
					   a_profile.horizontalAngleDegrees,
					   a_profile.verticalAngleDegrees,
					   a_profile.lifetime,
					   a_profile.radius,
					   a_profile.opacity) &&
			       std::isfinite(a_profile.generalScalar) &&
			       a_profile.spawnShape <= static_cast<std::uint32_t>(EmitterShape::kViewSector) &&
			       a_profile.spawnPlacement <=
			           static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom) &&
			       a_profile.trajectoryPolicy <= static_cast<std::uint32_t>(
													 EmissionTrajectoryPolicy::kPercentileHeavyTailCoupled);
		}

		[[nodiscard]] bool IsValidEmitterDesc(const EmitterDesc& a_desc) noexcept
		{
			return IsFinite(a_desc.origin) && IsFinite(a_desc.forward) &&
			       IsFinite(a_desc.right) && IsFinite(a_desc.vertical) &&
			       IsFinite(a_desc.boundsMin) && IsFinite(a_desc.boundsMax) &&
			       IsFinite(a_desc.shapeParameters) &&
			       AreFinite(a_desc.strength, a_desc.particlesPerSecond);
		}

		[[nodiscard]] bool IsValidBurstRequest(const BurstRequestGPU& a_request) noexcept
		{
			return IsFinite(a_request.origin) && IsFinite(a_request.forward) &&
			       IsFinite(a_request.right) && IsFinite(a_request.vertical) &&
			       IsFinite(a_request.spawnBoundsMin) &&
			       IsFinite(a_request.spawnBoundsMax) &&
			       IsFinite(a_request.shapeParameters) &&
			       AreFinite(
					   a_request.strength,
					   a_request.generalScalar,
					   a_request.emissionStartPhase,
					   a_request.emissionSpan) &&
			       AreValidDistributions(
					   a_request.initialSpeed,
					   a_request.horizontalAngleDegrees,
					   a_request.verticalAngleDegrees,
					   a_request.lifetime,
					   a_request.radius,
					   a_request.opacity) &&
			       a_request.trajectoryPolicy <= static_cast<std::uint32_t>(
													 EmissionTrajectoryPolicy::kPercentileHeavyTailCoupled) &&
			       a_request.spawnShape <= static_cast<std::uint32_t>(EmitterShape::kViewSector) &&
			       a_request.spawnPlacement <=
			           static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
		}

		std::uint32_t CollisionRuleIndex(CollisionChannel a_channel) noexcept
		{
			switch (a_channel) {
			case CollisionChannel::kWorldSolid:
				return static_cast<std::uint32_t>(CollisionRuleSlot::kWorldSolid);
			case CollisionChannel::kWater:
				return static_cast<std::uint32_t>(CollisionRuleSlot::kWater);
			case CollisionChannel::kPlayer:
				return static_cast<std::uint32_t>(CollisionRuleSlot::kPlayer);
			default:
				return kInvalidRoute;
			}
		}

		constexpr std::uint32_t kAllCollisionProviders =
			static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth) |
			static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField) |
			static_cast<std::uint32_t>(CollisionQueryPolicy::kOverheadHeightField) |
			static_cast<std::uint32_t>(CollisionQueryPolicy::kWaterHeightField) |
			static_cast<std::uint32_t>(CollisionQueryPolicy::kActorCapsules);
	}

	void ParticleRenderContext::DispatchPreparation() const noexcept
	{
		if (context && preparationArguments)
			context->DispatchIndirect(preparationArguments, preparationArgumentOffset);
	}

	void ParticleRenderContext::DrawInstancedIndirect() const noexcept
	{
		if (context && drawArguments)
			context->DrawInstancedIndirect(drawArguments, drawArgumentOffset);
	}

	class ParticleRuntime::DebugParticleRenderer final : public IParticleRenderer
	{
	public:
		explicit DebugParticleRenderer(ParticleRuntime& a_runtime) noexcept :
			runtime(a_runtime) {}

		[[nodiscard]] bool IsReady() const noexcept override
		{
			return runtime.debugVS && runtime.debugPS && runtime.debugBlendState &&
			       runtime.debugDepthState && runtime.debugRasterizerState;
		}

		void Prepare(const ParticleRenderContext&) override {}

		void Draw(const ParticleRenderContext& a_context) override
		{
			runtime.DrawBuiltinDebug(a_context);
		}

	private:
		ParticleRuntime& runtime;
	};

	ParticleRuntime& ParticleRuntime::GetSingleton() noexcept
	{
		static ParticleRuntime singleton;
		return singleton;
	}

	ParticleRuntime::ParticleRuntime()
	{
		simulationProfiles.resize(4);
		collisionRules.resize(4U * kCollisionRuleSlots);
		particleTemplates.resize(4);
		emissionProfiles.resize(1);
		simulationProfileKeys = {
			"SSPP.Debug.NoCollision",
			"SSPP.Debug.World",
			"SSPP.Debug.WorldWater",
			"SSPP.Debug.WorldPlayer"
		};
		particleTemplateKeys = {
			"SSPP.Debug.NoCollision",
			"SSPP.Debug.World",
			"SSPP.Debug.WorldWater",
			"SSPP.Debug.WorldPlayer"
		};
		emissionProfileKeys = { "SSPP.Debug.Default" };
		const auto debugFeature = RegisterFeature("SSPP.Debug");
		if (debugFeature != kDebugFeature)
			throw std::runtime_error("SSPP built-in debug feature did not receive feature zero");

		auto& debugEmission = emissionProfiles.front();
		debugEmission.initialSpeed = {
			{ 20.0F, 80.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F
		};
		debugEmission.horizontalAngleDegrees = {
			{ -30.0F, 30.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F
		};
		debugEmission.verticalAngleDegrees = {
			{ -10.0F, 35.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F
		};
		debugEmission.lifetime = {
			{ 2.0F, 5.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F
		};
		debugEmission.radius = {
			{ 3.0F, 7.0F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F
		};
		debugEmission.opacity = {
			{ 0.7F, 1.0F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F
		};
		debugEmission.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);

		const auto worldSolid = static_cast<std::uint32_t>(CollisionChannel::kWorldSolid);
		const auto water = static_cast<std::uint32_t>(CollisionChannel::kWater);
		const auto player = static_cast<std::uint32_t>(CollisionChannel::kPlayer);
		const auto radial = static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth);
		const auto solidHeight = static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField);
		const auto waterHeight = static_cast<std::uint32_t>(CollisionQueryPolicy::kWaterHeightField);
		const auto actorCapsules = static_cast<std::uint32_t>(CollisionQueryPolicy::kActorCapsules);

		for (std::uint32_t profileID = 0; profileID < simulationProfiles.size(); ++profileID) {
			auto& profile = simulationProfiles[profileID];
			profile.acceleration = float3{ 0.0F, 0.0F, -180.0F };
			profile.drag = 0.12F;
			profile.restitution = 0.42F;
			profile.friction = 0.18F;
			profile.settleSpeed = 20.0F;
			profile.surfaceOffset = 0.15F;
			profile.responseTableOffset = profileID * kCollisionRuleSlots;

			auto& particleTemplate = particleTemplates[profileID];
			particleTemplate.simulationProfile = profileID;
			particleTemplate.renderClass = kDebugRenderClass;
			particleTemplate.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kDynamic);
		}

		simulationProfiles[kDebugNoCollisionProfile].simulationClass =
			static_cast<std::uint32_t>(SimulationClass::kNoCollision);

		auto& worldProfile = simulationProfiles[kDebugWorldProfile];
		worldProfile.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorld);
		worldProfile.collisionMask = worldSolid;
		worldProfile.queryPolicy = radial | solidHeight;

		auto& worldWaterProfile = simulationProfiles[kDebugWorldWaterProfile];
		worldWaterProfile.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorldWater);
		worldWaterProfile.collisionMask = worldSolid | water;
		worldWaterProfile.queryPolicy = radial | solidHeight | waterHeight;

		auto& worldPlayerProfile = simulationProfiles[kDebugWorldPlayerProfile];
		worldPlayerProfile.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorldPlayer);
		worldPlayerProfile.collisionMask = worldSolid | player;
		worldPlayerProfile.queryPolicy = radial | solidHeight | actorCapsules;

		CollisionRuleGPU bounce{};
		bounce.response = static_cast<std::uint32_t>(CollisionResponse::kBounce);
		const auto debugPersistent = RegisterPersistentList(
			{ "SSPP.DebugSettled", debugFeature, 0.25F, 0U,
				BuiltinMaintenancePolicy::kDebugWakeCycle });
		const auto debugEvents = RegisterGPUEventConsumer(
			{ "SSPP.DebugWaterEvents", debugFeature, true });
		CollisionRuleGPU settle = bounce;
		settle.response = static_cast<std::uint32_t>(CollisionResponse::kSettle);
		settle.destinationListID = debugPersistent.index;
		settle.minimumSettleNormalZ = 0.35F;
		settle.nextLifetimeOverride = 3.0F;
		settle.flags = static_cast<std::uint32_t>(CollisionRuleFlags::kResetAge);
		SetCollisionRule(kDebugWorldProfile, CollisionChannel::kWorldSolid, settle);
		SetCollisionRule(kDebugWorldWaterProfile, CollisionChannel::kWorldSolid, settle);
		CollisionRuleGPU waterEvent = bounce;
		waterEvent.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
		waterEvent.eventRoute = debugEvents.index;
		SetCollisionRule(kDebugWorldWaterProfile, CollisionChannel::kWater, waterEvent);
		SetCollisionRule(kDebugWorldPlayerProfile, CollisionChannel::kWorldSolid, settle);
		CollisionRuleGPU playerBounce = bounce;
		playerBounce.restitutionOverride = 0.65F;
		playerBounce.frictionOverride = 0.08F;
		SetCollisionRule(kDebugWorldPlayerProfile, CollisionChannel::kPlayer, playerBounce);
		ResetEmitterRegistry();

		debugRenderer = std::make_unique<DebugParticleRenderer>(*this);
		RenderClassDesc debugDesc{};
		debugDesc.name = "Built-in debug particles";
		debugDesc.drawOrder = 0;
		debugDesc.stage = ParticleRenderStage::kPostComposite;
		debugDesc.vertexCountPerInstance = 4;
		debugDesc.cullRadiusScale = 1.0F;
		debugDesc.cullingFlags = static_cast<std::uint32_t>(RenderCullFlags::kFrustum);
		debugDesc.preparationProfilerName = "SSPP::DebugParticlePrepare";
		debugDesc.drawProfilerName = "SSPP::DebugParticleRender";
		const auto debugClass = RegisterRenderer("SSPP.Debug", debugDesc, debugRenderer.get());
		if (debugClass != kDebugRenderClass)
			throw std::runtime_error("SSPP built-in debug renderer did not receive class zero");
	}

	ParticleRuntime::~ParticleRuntime() = default;

	FeatureID ParticleRuntime::RegisterFeature(std::string_view a_stableKey)
	{
		if (a_stableKey.empty())
			return kInvalidRoute;
		for (FeatureID id = 0; id < featureKeys.size(); ++id) {
			if (featureKeys[id] == a_stableKey)
				return id;
		}
		if (featureKeys.size() >= kMaxParticleFeatures) {
			logger::error(
				"[SSPP 2.0] Feature '{}' rejected: the {}-feature registry is full",
				a_stableKey,
				kMaxParticleFeatures);
			return kInvalidRoute;
		}
		featureKeys.emplace_back(a_stableKey);
		features.emplace_back();
		featureConfigurationGeneration.fetch_add(1, std::memory_order_release);
		const auto id = static_cast<FeatureID>(featureKeys.size() - 1U);
		registeredFeatureCount.store(static_cast<std::uint32_t>(featureKeys.size()), std::memory_order_release);
		return id;
	}

	bool ParticleRuntime::SetFeatureLiveParticleBudget(
		FeatureID a_feature,
		std::uint32_t a_maximumLiveParticles) noexcept
	{
		if (a_feature >= features.size())
			return false;
		const auto maximum = std::min(a_maximumLiveParticles, kMaximumCapacity);
		if (features[a_feature].maximumLiveParticles == maximum)
			return true;
		features[a_feature].maximumLiveParticles = maximum;
		featureConfigurationGeneration.fetch_add(1, std::memory_order_release);
		return true;
	}

	std::vector<FeatureInfo> ParticleRuntime::FeatureInfos() const
	{
		std::vector<FeatureInfo> infos;
		infos.reserve(featureKeys.size());
		for (FeatureID id = 0; id < featureKeys.size(); ++id) {
			const auto configuredMaximum = features[id].maximumLiveParticles;
			FeatureInfo info{};
			info.id = id;
			info.stableKey = featureKeys[id];
			info.maximumLiveParticles = configuredMaximum == 0 ?
			                                capacity :
			                                std::min(configuredMaximum, capacity);
			if (diagnostics.valid && id < diagnostics.registeredFeatures) {
				info.liveParticles = diagnostics.liveByFeature[id];
				info.requestedParticles = diagnostics.requestedByFeature[id];
				info.grantedParticles = diagnostics.grantedByFeature[id];
				info.droppedParticles = diagnostics.droppedByFeature[id];
				info.budgetClampedParticles = diagnostics.budgetClampedByFeature[id];
			}
			infos.push_back(std::move(info));
		}
		return infos;
	}

	PersistentListHandle ParticleRuntime::RegisterPersistentList(
		const PersistentListDesc& a_desc,
		IRestingParticleInputs* a_inputs)
	{
		if (a_desc.name.empty() ||
			a_desc.ownerFeature >= registeredFeatureCount.load(std::memory_order_acquire))
			return {};
		for (std::uint32_t index = 0; index < persistentLists.size(); ++index) {
			auto& slot = persistentLists[index];
			if (slot.registered && slot.desc.name == a_desc.name) {
				slot.desc = a_desc;
				slot.profilerName = "SSPP::PersistentMaintenance::" + slot.desc.name;
				slot.restingInputs = a_inputs;
				persistentListCollisionProviderMasks[index].store(
					a_desc.requiredCollisionProviders & kAllCollisionProviders,
					std::memory_order_release);
				RefreshCollisionProviderConfiguration();
				routeDescriptorConfigurationDirty.store(true, std::memory_order_release);
				return { index, slot.generation };
			}
		}
		if (registeredPersistentListCount >= persistentLists.size())
			return {};
		const auto index = registeredPersistentListCount++;
		auto& slot = persistentLists[index];
		slot = {};
		slot.desc = a_desc;
		slot.profilerName = "SSPP::PersistentMaintenance::" + slot.desc.name;
		slot.restingInputs = a_inputs;
		slot.generation += 1U;
		if (slot.generation == 0)
			slot.generation = 1U;
		slot.registered = true;
		persistentListCollisionProviderMasks[index].store(
			a_desc.requiredCollisionProviders & kAllCollisionProviders,
			std::memory_order_release);
		RefreshCollisionProviderConfiguration();
		routeDescriptorConfigurationDirty.store(true, std::memory_order_release);
		return { index, slot.generation };
	}

	EventRouteHandle ParticleRuntime::RegisterGPUEventConsumer(
		const EventConsumerDesc& a_desc,
		IGPUEventConsumer* a_consumer)
	{
		if (a_desc.name.empty() ||
			a_desc.ownerFeature >= registeredFeatureCount.load(std::memory_order_acquire))
			return {};
		for (std::uint32_t index = 0; index < eventConsumers.size(); ++index) {
			auto& slot = eventConsumers[index];
			if (slot.registered && slot.desc.name == a_desc.name) {
				slot.desc = a_desc;
				slot.consumer = a_consumer;
				return { index, slot.generation };
			}
		}
		if (registeredEventRouteCount >= eventConsumers.size())
			return {};
		const auto index = registeredEventRouteCount++;
		auto& slot = eventConsumers[index];
		slot = {};
		slot.desc = a_desc;
		slot.consumer = a_consumer;
		slot.generation += 1U;
		if (slot.generation == 0)
			slot.generation = 1U;
		slot.registered = true;
		return { index, slot.generation };
	}

	NewbornInitializerID ParticleRuntime::RegisterNewbornInitializer(
		std::string_view a_stableKey,
		const NewbornInitializerDesc& a_desc,
		INewbornParticleInitializer* a_initializer)
	{
		if (a_stableKey.empty() || !a_initializer)
			return kInvalidRoute;
		for (NewbornInitializerID index = 0;
			index < registeredNewbornInitializerCount;
			++index) {
			auto& slot = newbornInitializers[index];
			if (!slot.registered || slot.stableKey != a_stableKey)
				continue;
			const bool changed = slot.initializer != a_initializer;
			slot.desc = a_desc;
			if (slot.desc.name.empty())
				slot.desc.name = slot.stableKey;
			if (slot.desc.profilerName.empty())
				slot.desc.profilerName = "SSPP::NewbornInitialize::" + slot.desc.name;
			slot.initializer = a_initializer;
			slot.setupPending = slot.setupPending || changed;
			initializerConfigurationGeneration.fetch_add(1, std::memory_order_release);
			if (slot.setupPending)
				initializerSetupPending.store(true, std::memory_order_release);
			return index;
		}
		if (registeredNewbornInitializerCount >= newbornInitializers.size()) {
			logger::error(
				"[SSPP 2.0] Newborn initializer '{}' rejected: the {}-initializer registry is full",
				a_stableKey,
				newbornInitializers.size());
			return kInvalidRoute;
		}
		const auto index = registeredNewbornInitializerCount++;
		auto& slot = newbornInitializers[index];
		slot = {};
		slot.stableKey = a_stableKey;
		slot.desc = a_desc;
		if (slot.desc.name.empty())
			slot.desc.name = slot.stableKey;
		if (slot.desc.profilerName.empty())
			slot.desc.profilerName = "SSPP::NewbornInitialize::" + slot.desc.name;
		slot.initializer = a_initializer;
		slot.registered = true;
		slot.setupPending = true;
		initializerConfigurationGeneration.fetch_add(1, std::memory_order_release);
		initializerSetupPending.store(true, std::memory_order_release);
		return index;
	}

	RenderClassID ParticleRuntime::RegisterRenderer(
		std::string_view a_stableKey,
		const RenderClassDesc& a_desc,
		IParticleRenderer* a_renderer)
	{
		if (a_stableKey.empty())
			return kInvalidRoute;
		for (std::uint32_t index = 0; index < registeredRenderClassCount; ++index) {
			auto& slot = renderers[index];
			if (!slot.registered || slot.stableKey != a_stableKey)
				continue;
			const bool rendererChanged = slot.renderer != a_renderer;
			slot.desc = a_desc;
			if (slot.desc.name.empty())
				slot.desc.name = slot.stableKey;
			if (slot.desc.preparationProfilerName.empty())
				slot.desc.preparationProfilerName = "SSPP::RendererPrepare::" + slot.desc.name;
			if (slot.desc.drawProfilerName.empty())
				slot.desc.drawProfilerName = "SSPP::RendererDraw::" + slot.desc.name;
			slot.renderer = a_renderer;
			slot.setupPending = slot.setupPending || rendererChanged;
			rendererConfigurationGeneration.fetch_add(1, std::memory_order_release);
			if (slot.setupPending)
				rendererSetupPending.store(true, std::memory_order_release);
			return index;
		}
		if (registeredRenderClassCount >= renderers.size()) {
			logger::error(
				"[SSPP 2.0] Render class '{}' rejected: the {}-class registry is full",
				a_stableKey,
				renderers.size());
			return kInvalidRoute;
		}
		const auto index = registeredRenderClassCount++;
		auto& slot = renderers[index];
		slot = {};
		slot.stableKey = a_stableKey;
		slot.desc = a_desc;
		if (slot.desc.name.empty())
			slot.desc.name = slot.stableKey;
		if (slot.desc.preparationProfilerName.empty())
			slot.desc.preparationProfilerName = "SSPP::RendererPrepare::" + slot.desc.name;
		if (slot.desc.drawProfilerName.empty())
			slot.desc.drawProfilerName = "SSPP::RendererDraw::" + slot.desc.name;
		slot.renderer = a_renderer;
		slot.registered = true;
		slot.setupPending = true;
		rendererConfigurationGeneration.fetch_add(1, std::memory_order_release);
		rendererSetupPending.store(true, std::memory_order_release);
		return index;
	}

	bool ParticleRuntime::SetRendererEnabled(RenderClassID a_id, bool a_enabled) noexcept
	{
		if (a_id >= registeredRenderClassCount || !renderers[a_id].registered)
			return false;
		if (renderers[a_id].desc.enabled == a_enabled)
			return true;
		renderers[a_id].desc.enabled = a_enabled;
		rendererConfigurationGeneration.fetch_add(1, std::memory_order_release);
		return true;
	}

	std::vector<RendererInfo> ParticleRuntime::RendererInfos() const
	{
		std::vector<RendererInfo> result;
		std::array<IParticleRenderer*, kRenderClassCount> callbacks{};
		result.reserve(registeredRenderClassCount);
		for (std::uint32_t index = 0; index < registeredRenderClassCount; ++index) {
			const auto& slot = renderers[index];
			if (!slot.registered)
				continue;
			RendererInfo info{};
			info.id = index;
			info.stableKey = slot.stableKey;
			info.name = slot.desc.name;
			info.drawOrder = slot.desc.drawOrder;
			info.enabled = slot.desc.enabled;
			info.rendererPresent = slot.renderer != nullptr;
			info.active = activeStages != 0 && std::ranges::any_of(rendererExecutionPlan, [index](const auto& planned) { return planned.enabled && planned.renderClass == index; });
			if (diagnostics.valid)
				info.visibleCount = diagnostics.visibleByRenderClass[index];
			callbacks[result.size()] = slot.renderer;
			result.push_back(std::move(info));
		}
		for (std::size_t index = 0; index < result.size(); ++index)
			result[index].ready = callbacks[index] && callbacks[index]->IsReady();
		return result;
	}

	std::vector<PersistentListInfo> ParticleRuntime::PersistentListInfos() const
	{
		std::vector<PersistentListInfo> result;
		result.reserve(registeredPersistentListCount);
		for (PersistentListID id = 0; id < registeredPersistentListCount; ++id) {
			const auto& slot = persistentLists[id];
			if (!slot.registered)
				continue;
			PersistentListInfo info{};
			info.id = id;
			info.name = slot.desc.name;
			info.ownerFeature = slot.desc.ownerFeature;
			info.capacity = slot.desc.capacity == 0 ? capacity :
			                                          std::min(slot.desc.capacity, capacity);
			info.maintenanceIntervalSeconds = slot.desc.maintenanceIntervalSeconds;
			if (diagnostics.valid)
				info.activeCount = diagnostics.activeByPersistentList[id];
			result.push_back(std::move(info));
		}
		return result;
	}

	std::vector<EventRouteInfo> ParticleRuntime::EventRouteInfos() const
	{
		std::vector<EventRouteInfo> result;
		result.reserve(registeredEventRouteCount);
		for (EventRouteID id = 0; id < registeredEventRouteCount; ++id) {
			const auto& slot = eventConsumers[id];
			if (!slot.registered)
				continue;
			EventRouteInfo info{};
			info.id = id;
			info.name = slot.desc.name;
			info.ownerFeature = slot.desc.ownerFeature;
			if (diagnostics.valid) {
				info.produced = diagnostics.eventsProducedByRoute[id];
				info.consumed = diagnostics.eventsConsumedByRoute[id];
			}
			result.push_back(std::move(info));
		}
		return result;
	}

	std::uint32_t ParticleRuntime::RequestFeatureDrain(std::uint32_t a_ownerFeature) noexcept
	{
		if (a_ownerFeature >= registeredFeatureCount.load(std::memory_order_acquire))
			return 0;
		std::uint32_t requested{};
		const auto pendingEnd = pendingFeatureDrains.begin() + pendingFeatureDrainCount;
		if (std::find(pendingFeatureDrains.begin(), pendingEnd, a_ownerFeature) == pendingEnd) {
			if (pendingFeatureDrainCount < pendingFeatureDrains.size()) {
				pendingFeatureDrains[pendingFeatureDrainCount++] = a_ownerFeature;
				++requested;
			} else {
				logger::warn(
					"[SSPP 2.0] Dynamic feature drain for owner {} rejected: queue is full",
					a_ownerFeature);
			}
		}
		if (requested != 0)
			RecordCollisionProviderActivity(0);
		return requested;
	}

	bool ParticleRuntime::CoreResourcesReady() const noexcept
	{
		return positionAge && velocityLifetime && appearance && metadata &&
		       contactData && particleAuxiliaryState && freeIDs && counters && dynamicArenas[0] &&
		       dynamicArenas[1] && reorderScratch && persistentArenas[0] && persistentArenas[1] && routeArena &&
		       routeDescriptors && eventArena && renderIndexSRV && renderClassBuffer && burstUpload &&
		       frameRequests && emissionChunks && emitterStates &&
		       emitterCommandUpload && activeEmitterUpload && simulationProfileBuffer &&
		       collisionRuleBuffer && particleTemplateBuffer && emissionProfileBuffer && featureBuffer && frameCB &&
		       collisionFrameCB && emitterFrameCB && lifecycleFrameCB && renderFrameCB && simulationDispatchArgs &&
		       emissionDispatchArgs && renderDrawArgs && renderPreparationArgs && routeDispatchArgs && eventDispatchArgs &&
		       persistentDispatchArgs &&
		       debugBlendState && debugDepthState && debugRasterizerState && spawnHeightSampler && rippleSampler;
	}

	void ParticleRuntime::SetupResources(std::uint32_t a_capacity)
	{
		if (!globals::d3d::device || !globals::d3d::context)
			return;
		a_capacity = std::clamp(a_capacity, kMinimumCapacity, kMaximumCapacity);
		if (capacity == a_capacity && CoreResourcesReady()) {
			EnsureShaders();
			UploadRouteDescriptors();
			SetupRegisteredInitializers();
			RefreshInitializerExecutionPlan();
			SetupRegisteredRenderers();
			RefreshRenderClassConfiguration();
			ready = ShadersReady();
			return;
		}

		ready = false;
		capacity = a_capacity;
		currentArena = 0;
		frameCounter = 0;
		postCompositePending = false;
		postWorldPending = false;
		cameraFrameSnapshot = nullptr;
		lateCameraChangeLogged = false;
		diagnosticsReadback.Reset();
		diagnostics = {};
		CreateCoreBuffers();
		CreateIndirectBuffers();
		CreateRenderStates();
		frameCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<FrameConstants>(), "SSPP::CoreFrameCB");
		if (globals::game::isVR) {
			stereoConstants = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<StereoData>(), "SSPP::Stereo");
			stereoConstants->Update(StereoData{});
		}
		collisionFrameCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<CollisionFrameConstants>(), "SSPP::CollisionFrameCB");
		emitterFrameCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<EmitterFrameConstants>(), "SSPP::EmitterFrameCB");
		lifecycleFrameCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<LifecycleFrameConstants>(), "SSPP::LifecycleFrameCB");
		renderFrameCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<RenderFrameConstants>(), "SSPP::RenderFrameCB");
		EnsureShaders();
		SetupRegisteredInitializers();
		RefreshInitializerExecutionPlan();
		SetupRegisteredRenderers();
		RefreshRenderClassConfiguration();
		InitializePool();
		resetPending.store(false, std::memory_order_release);
		configurationDirty = true;
		UploadDirtyConfiguration();
		UploadRouteDescriptors();
		ready = CoreResourcesReady() && ShadersReady();
		logger::info(
			"[SSPP 2.0] Shared stable-slot runtime initialized: capacity={}, ready={}",
			capacity,
			ready);
	}

	void ParticleRuntime::CreateCoreBuffers()
	{
		positionAge = CreateStructuredBuffer<float4>(capacity + kRibbonParticles, "SSPP::PositionAge");
		velocityLifetime = CreateStructuredBuffer<float4>(capacity + kRibbonParticles, "SSPP::VelocityLifetime");
		appearance = CreateStructuredBuffer<float4>(capacity + kRibbonParticles, "SSPP::Appearance");
		metadata = CreateStructuredBuffer<std::array<std::uint32_t, 4>>(capacity + kRibbonParticles, "SSPP::Metadata");
		contactData = CreateStructuredBuffer<float4>(capacity + kRibbonParticles, "SSPP::ContactData");
		particleAuxiliaryState = CreateStructuredBuffer<ParticleAuxStateGPU>(
			capacity + kRibbonParticles, "SSPP::ParticleAuxiliaryState");

		freeIDs = CreateStructuredBuffer<std::uint32_t>(capacity, "SSPP::FreeIDs");
		// Visibility indices share u7 storage so simulation stays within D3D11's eight UAVs.
		counters = CreateStructuredBuffer<std::uint32_t>(
			kCounterCount + capacity * kRenderClassCount + kRibbonWords + SnowTransport::kCounterWords, "SSPP::CountersAndVisibility");
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = kCounterCount;
		counters->srv = nullptr;
		counters->CreateSRV(view);
		view.Buffer.FirstElement = kCounterCount;
		view.Buffer.NumElements = capacity * kRenderClassCount;
		renderIndexSRV = nullptr;
		DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(
			counters->resource.get(), &view, renderIndexSRV.put()));
		Util::SetResourceName(renderIndexSRV.get(), "SSPP::RenderIndices");
		const auto ribbonBase = kCounterCount + capacity * kRenderClassCount;
		if (SnowTransport::available())
			SnowTransport::snowEventView(counters->resource.get(), ribbonBase + kRibbonWords);
		view.Buffer.FirstElement = 0;
		view.Buffer.NumElements = ribbonBase + kRibbonWords;
		ribbonDataSRV = nullptr;
		DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(counters->resource.get(), &view, ribbonDataSRV.put()));
		Util::SetResourceName(ribbonDataSRV.get(), "SSPP::RibbonData SRV");
		ribbonCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<RibbonConstants>(), "SSPP::RibbonConstants");
		ribbonCB->Update(RibbonConstants{ capacity, ribbonBase, ribbonBase + kRibbonCount * 4, ribbonBase + kRibbonWords - 2 });
		ribbonDrawArgs = nullptr;
		ribbonDrawArgs = Util::CreateRawBuffer(28,
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::RibbonDrawArgs");

		for (std::uint32_t arena = 0; arena < 2; ++arena) {
			dynamicArenas[arena] = CreateStructuredBuffer<ParticleReferenceGPU>(
				capacity * kSimulationClassCount,
				arena == 0 ? "SSPP::DynamicArenaA" : "SSPP::DynamicArenaB");
			persistentArenas[arena] = CreateStructuredBuffer<ParticleReferenceGPU>(
				capacity * kPersistentListCount,
				arena == 0 ? "SSPP::PersistentArenaA" : "SSPP::PersistentArenaB");
		}
		reorderScratch = CreateStructuredBuffer<std::uint32_t>(capacity + 14U, "SSPP::ParticleReorderScratch");
		routeArena = CreateStructuredBuffer<ParticleReferenceGPU>(
			capacity * kRouteCount, "SSPP::RouteArena");
		routeDescriptors = CreateStructuredBuffer<RouteDescriptorGPU>(
			kRouteCount, "SSPP::RouteDescriptors", true);
		routeDescriptorConfigurationDirty.store(true, std::memory_order_release);
		publishedPersistentListCount = 0;
		eventArena = CreateStructuredBuffer<ParticleExitEventGPU>(capacity, "SSPP::EventArena");
		renderClassBuffer = CreateStructuredBuffer<RenderClassGPU>(
			kRenderClassCount, "SSPP::RenderClasses", true);
		rendererExecutionCount = 0;
		renderClassGPUDescriptorBytes.fill(std::byte{});
		publishedRendererConfigurationGeneration = 0;
		burstUpload = CreateStructuredBuffer<BurstRequestGPU>(
			kMaxBurstRequests, "SSPP::BurstUpload", true);
		frameRequests = CreateStructuredBuffer<BurstRequestGPU>(
			kMaxFrameRequests, "SSPP::FrameRequests");
		emissionChunks = CreateStructuredBuffer<EmissionChunkGPU>(
			kMaxEmissionChunks, "SSPP::EmissionChunks");
		emitterStates = CreateStructuredBuffer<PersistentEmitterGPU>(
			kMaxPersistentEmitters, "SSPP::EmitterStates");
		emitterCommandUpload = CreateStructuredBuffer<EmitterCommandGPU>(
			kMaxEmitterCommands, "SSPP::EmitterCommands", true);
		activeEmitterUpload = CreateStructuredBuffer<EmitterHandle>(
			kMaxPersistentEmitters, "SSPP::ActiveEmitterHandles", true);
		simulationProfileBuffer = CreateStructuredBuffer<SimulationProfileGPU>(
			kMaxSimulationProfiles, "SSPP::SimulationProfiles", true);
		collisionRuleBuffer = CreateStructuredBuffer<CollisionRuleGPU>(
			kMaxCollisionRules, "SSPP::CollisionRules", true);
		particleTemplateBuffer = CreateStructuredBuffer<ParticleTemplateGPU>(
			kMaxParticleTemplates, "SSPP::ParticleTemplates", true);
		emissionProfileBuffer = CreateStructuredBuffer<EmissionProfileGPU>(
			kMaxEmissionProfiles, "SSPP::EmissionProfiles", true);
		featureBuffer = CreateStructuredBuffer<ParticleFeatureGPU>(
			kMaxParticleFeatures, "SSPP::Features", true);
		uploadedFeatureConfigurationGeneration = 0;
	}

	void ParticleRuntime::CreateReadbackResources()
	{
		D3D11_BUFFER_DESC staging{};
		staging.Usage = D3D11_USAGE_STAGING;
		staging.ByteWidth = sizeof(std::uint32_t) * (kCounterCount + kRibbonCount * 4);
		staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		diagnosticsReadback.Create(globals::d3d::device, staging, "SSPP::CounterReadback%zu");
	}

	void ParticleRuntime::CreateIndirectBuffers()
	{
		simulationDispatchArgs = Util::CreateRawBuffer(kSimulationClassCount * 3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::SimulationDispatchArgs");
		emissionDispatchArgs = Util::CreateRawBuffer(3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::EmissionDispatchArgs");
		renderDrawArgs = Util::CreateRawBuffer(kRenderClassCount * sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::RenderDrawArgs");
		renderPreparationArgs = Util::CreateRawBuffer(kRenderClassCount * 3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::RenderPreparationArgs");
		routeDispatchArgs = Util::CreateRawBuffer(kRouteCount * 3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::RouteDispatchArgs");
		eventDispatchArgs = Util::CreateRawBuffer(3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::EventDispatchArgs");
		persistentDispatchArgs = Util::CreateRawBuffer(2U * kPersistentListCount * 3U * sizeof(std::uint32_t),
			D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, "SSPP::PersistentDispatchArgs");
	}

	void ParticleRuntime::CreateRenderStates()
	{
		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].BlendEnable = true;
		blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blend, debugBlendState.put()));

		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = true;
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		DX::ThrowIfFailed(globals::d3d::device->CreateDepthStencilState(&depth, debugDepthState.put()));

		D3D11_RASTERIZER_DESC raster{};
		raster.FillMode = D3D11_FILL_SOLID;
		raster.CullMode = D3D11_CULL_NONE;
		raster.DepthClipEnable = true;
		DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&raster, debugRasterizerState.put()));
		Util::SetResourceName(debugBlendState.get(), "SSPP::DebugBlendState");
		Util::SetResourceName(debugDepthState.get(), "SSPP::DebugDepthState");
		Util::SetResourceName(debugRasterizerState.get(), "SSPP::DebugRasterizerState");
		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		spawnHeightSampler = nullptr;
		DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&sampler, spawnHeightSampler.put()));
		Util::SetResourceName(spawnHeightSampler.get(), "SSPP::SpawnHeightSampler");
		sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		rippleSampler = nullptr;
		DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&sampler, rippleSampler.put()));
		Util::SetResourceName(rippleSampler.get(), "SSPP::WaterRippleSampler");
	}

	bool ParticleRuntime::ShadersReady() const noexcept
	{
		return resetCountersCS && resetDynamicCountersCS && buildSimulationArgsCS &&
		       emissionPlanCS && emissionCS && reclassifySimulationProfilesCS &&
		       applyEmitterCommandsCS && updateEmittersCS &&
		       simulationCS && indexParticlesCS && reorderParticlesCS && ribbonSimulationCS && ribbonPrepareCS && classifyPersistentCS &&
		       buildRenderArgsCS && buildRouteArgsCS &&
		       transitionCS && freeClaimCS && freeMergeCS && builtinMaintenanceCS &&
		       countEventConsumerCS &&
		       debugVS && debugPS;
	}

	void ParticleRuntime::EnsureShaders()
	{
		const std::wstring core = L"Data\\Shaders\\ScreenSpacePhysicalParticles\\Core\\";
		const auto compile = [&](const wchar_t* a_file,
								 const std::vector<std::pair<const char*, const char*>>& a_defines,
								 const char* a_target,
								 const char* a_entry) {
			const auto path = core + a_file;
			return Util::CompileShader(path.c_str(), a_defines, a_target, a_entry);
		};
		if (!resetCountersCS)
			resetCountersCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleArgsCS.hlsl", {}, "cs_5_0", "ResetAndBuildSimulationArgsMain")));
		if (!resetDynamicCountersCS)
			resetDynamicCountersCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleArgsCS.hlsl", {}, "cs_5_0", "ResetDynamicCountersMain")));
		if (!buildSimulationArgsCS)
			buildSimulationArgsCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleArgsCS.hlsl", {}, "cs_5_0", "BuildSimulationArgsMain")));
		if (!buildRenderArgsCS)
			buildRenderArgsCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleArgsCS.hlsl", {}, "cs_5_0", "FinalizeFrameArgsMain")));
		if (!buildRouteArgsCS)
			buildRouteArgsCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleArgsCS.hlsl", {}, "cs_5_0", "BuildRouteArgsMain")));
		if (!emissionPlanCS)
			emissionPlanCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleEmissionPlanCS.hlsl", {}, "cs_5_0", "PlanMain")));
		if (!emissionCS) {
			std::vector<std::pair<const char*, const char*>> defines;
			if (SnowTransport::available())
				defines.emplace_back("SSPP_SNOW_TRANSPORT", "1");
			emissionCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleEmissionCS.hlsl", defines, "cs_5_0", "EmitMain")));
		}

		if (!applyEmitterCommandsCS)
			applyEmitterCommandsCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleEmitterCommandCS.hlsl", {}, "cs_5_0", "ApplyEmitterCommandsMain")));
		if (!updateEmittersCS)
			updateEmittersCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleEmitterUpdateCS.hlsl", {}, "cs_5_0", "UpdateEmittersMain")));
		if (!simulationCS)
			simulationCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleSimulationCS.hlsl", {}, "cs_5_0", "SimulateMain")));
		if (!indexParticlesCS)
			indexParticlesCS.attach(static_cast<ID3D11ComputeShader*>(compile(L"ParticleReorderCS.hlsl", {}, "cs_5_0", "IndexMain")));
		if (!reorderParticlesCS)
			reorderParticlesCS.attach(static_cast<ID3D11ComputeShader*>(compile(L"ParticleReorderCS.hlsl", {}, "cs_5_0", "ReorderMain")));
		if (!ribbonSimulationCS)
			ribbonSimulationCS.attach(static_cast<ID3D11ComputeShader*>(compile(L"ParticleSimulationCS.hlsl", { { "SSPP_RIBBON_SIMULATION", "1" } }, "cs_5_0", "RibbonMain")));
		if (!ribbonPrepareCS)
			ribbonPrepareCS.attach(static_cast<ID3D11ComputeShader*>(compile(L"ParticleRibbonPrepareCS.hlsl", {}, "cs_5_0", "PrepareMain")));
		if (!reclassifySimulationProfilesCS)
			reclassifySimulationProfilesCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleProfileReclassifyCS.hlsl", {}, "cs_5_0", "ReclassifyMain")));
		if (!classifyPersistentCS)
			classifyPersistentCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleClassifyCS.hlsl", {}, "cs_5_0", "ClassifyPersistentMain")));
		if (!transitionCS)
			transitionCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleTransitionCS.hlsl", {}, "cs_5_0", "TransitionMain")));
		if (!freeClaimCS)
			freeClaimCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleTransitionCS.hlsl", {}, "cs_5_0", "ClaimFreeMain")));
		if (!freeMergeCS)
			freeMergeCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleFreeMergeCS.hlsl", {}, "cs_5_0", "MergeFreeReturnsMain")));
		if (!builtinMaintenanceCS)
			builtinMaintenanceCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleBuiltinMaintenanceCS.hlsl", {}, "cs_5_0", "MaintainMain")));
		if (!countEventConsumerCS)
			countEventConsumerCS.attach(static_cast<ID3D11ComputeShader*>(
				compile(L"ParticleEventConsumerCS.hlsl", {}, "cs_5_0", "CountEventsMain")));
		if (!debugVS)
			debugVS.attach(static_cast<ID3D11VertexShader*>(
				compile(L"ParticleDebug.hlsl", { { "VSHADER", "" } }, "vs_5_0", "VSMain")));
		if (!debugPS)
			debugPS.attach(static_cast<ID3D11PixelShader*>(
				compile(L"ParticleDebug.hlsl", { { "PSHADER", "" } }, "ps_5_0", "PSMain")));
	}

	void ParticleRuntime::InitializePool()
	{
		if (!globals::d3d::context || !counters)
			return;
		std::vector<std::uint32_t> freeData(capacity);
		for (std::uint32_t index = 0; index < capacity; ++index)
			freeData[index] = index;
		globals::d3d::context->UpdateSubresource(freeIDs->resource.get(), 0, nullptr, freeData.data(), 0, 0);

		std::array<std::uint32_t, kCounterCount> initialCounters{};
		initialCounters[kFreeTop] = capacity;
		const D3D11_BOX counterBytes{ 0, 0, 0, sizeof(initialCounters), 1, 1 };
		globals::d3d::context->UpdateSubresource(
			counters->resource.get(), 0, &counterBytes, initialCounters.data(), 0, 0);
		const std::uint32_t clear[4]{};
		std::vector<std::uint32_t> emptyRibbons(kRibbonWords + SnowTransport::kCounterWords);
		const auto ribbonByteBase = (kCounterCount + capacity * kRenderClassCount) * 4u;
		const D3D11_BOX ribbonBytes{ ribbonByteBase, 0, 0, ribbonByteBase + (kRibbonWords + SnowTransport::kCounterWords) * 4u, 1, 1 };
		globals::d3d::context->UpdateSubresource(counters->resource.get(), 0, &ribbonBytes, emptyRibbons.data(), 0, 0);
		globals::d3d::context->ClearUnorderedAccessViewUint(ribbonDrawArgs->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(positionAge->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(velocityLifetime->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(appearance->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(metadata->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(contactData->uav.get(), clear);
		std::vector<ParticleAuxStateGPU> auxiliaryData(capacity + kRibbonParticles);
		globals::d3d::context->UpdateSubresource(
			particleAuxiliaryState->resource.get(), 0, nullptr, auxiliaryData.data(), 0, 0);
		for (auto& arena : dynamicArenas)
			globals::d3d::context->ClearUnorderedAccessViewUint(arena->uav.get(), clear);
		for (auto& arena : persistentArenas)
			globals::d3d::context->ClearUnorderedAccessViewUint(arena->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(routeArena->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(eventArena->uav.get(), clear);
		globals::d3d::context->ClearUnorderedAccessViewUint(emitterStates->uav.get(), clear);
		CreateReadbackResources();
		currentArena = 0;
		simulationProfileReclassificationPending.store(false, std::memory_order_release);
		persistentParityMask = 0;
		persistentDestinationParityMask = 0;
		routeEpoch = 1;
		frameCounter = 0;
		postCompositePending = false;
		postWorldPending = false;
		diagnosticsReadback.Reset();
		rejectedCPUCommands.store(0, std::memory_order_relaxed);
		rejectedCPUParticles.store(0, std::memory_order_relaxed);
		rejectedEmitterCommands.store(0, std::memory_order_relaxed);
		rejectedEmitterHandles.store(0, std::memory_order_relaxed);
		for (auto& requested : rejectedCPURequestedByFeature)
			requested.store(0, std::memory_order_relaxed);
		for (auto& dropped : rejectedCPUDroppedByFeature)
			dropped.store(0, std::memory_order_relaxed);
		collisionProviderActivityState.store(0, std::memory_order_release);
		idleTracker.Reset();
		activity.Reset();
		activeStages = 0;
		submittedActivityEpoch = 0;
		diagnostics = {};
		diagnostics.capacity = capacity;
		ResetBurstQueue();
		ResetEmitterRegistry();
		pendingFeatureDrainCount = 0;
		for (auto& list : persistentLists) {
			if (!list.registered)
				continue;
			list.currentArena = 0;
			list.elapsedSeconds = 0.0F;
			list.drainRequested = false;
			list.drainThisFrame = false;
			list.rebuildThisFrame = false;
		}
		std::array<IParticleRenderer*, kRenderClassCount> rendererCallbacks{};
		std::uint32_t rendererCallbackCount{};
		for (std::uint32_t index = 0; index < registeredRenderClassCount; ++index) {
			if (renderers[index].registered && renderers[index].renderer)
				rendererCallbacks[rendererCallbackCount++] = renderers[index].renderer;
		}
		for (std::uint32_t index = 0; index < rendererCallbackCount; ++index)
			rendererCallbacks[index]->Reset();
		std::array<INewbornParticleInitializer*, kMaxNewbornInitializers> initializerCallbacks{};
		std::uint32_t initializerCallbackCount{};
		for (std::uint32_t index = 0; index < registeredNewbornInitializerCount; ++index) {
			if (newbornInitializers[index].registered && newbornInitializers[index].initializer)
				initializerCallbacks[initializerCallbackCount++] =
					newbornInitializers[index].initializer;
		}
		for (std::uint32_t index = 0; index < initializerCallbackCount; ++index)
			initializerCallbacks[index]->Reset();
	}

	void ParticleRuntime::ResetEmitterRegistry()
	{
		dirtyEmitterCount = 0;
		freeEmitterSlots.clear();
		freeEmitterSlots.reserve(kMaxPersistentEmitters);
		for (std::uint32_t index = kMaxPersistentEmitters; index-- > 0;) {
			liveEmitterCollisionProviderMasks[index].store(0, std::memory_order_release);
			auto& slot = emitterSlots[index];
			slot.desired = {};
			slot.state = CPUSlotState::kFree;
			slot.pending = PendingEmitterOperation::kNone;
			slot.queued = false;
			freeEmitterSlots.push_back(index);
		}
	}

	void ParticleRuntime::ResetBurstQueue() noexcept
	{
		burstReservationCursor.store(0, std::memory_order_relaxed);
		for (auto& slot : burstQueue) {
			auto expected = BurstSlotState::kReady;
			static_cast<void>(slot.state.compare_exchange_strong(
				expected,
				BurstSlotState::kEmpty,
				std::memory_order_acq_rel,
				std::memory_order_relaxed));
		}
		burstQueueGeneration.fetch_add(1U, std::memory_order_acq_rel);
	}

	bool ParticleRuntime::ReserveBurstSlots(std::span<std::uint32_t> a_slots) noexcept
	{
		if (a_slots.empty() || a_slots.size() > burstQueue.size())
			return false;
		const auto first = burstReservationCursor.fetch_add(
			static_cast<std::uint32_t>(a_slots.size()), std::memory_order_relaxed);
		constexpr auto queueCapacity = static_cast<std::uint32_t>(kMaxBurstRequests);
		std::size_t reserved{};
		std::uint32_t cursor = first;
		while (reserved < a_slots.size()) {
			bool found{};
			for (std::uint32_t attempt = 0; attempt < queueCapacity; ++attempt) {
				const auto index = (cursor + attempt) % queueCapacity;
				auto expected = BurstSlotState::kEmpty;
				if (!burstQueue[index].state.compare_exchange_strong(
						expected,
						BurstSlotState::kWriting,
						std::memory_order_acq_rel,
						std::memory_order_relaxed)) {
					continue;
				}
				a_slots[reserved++] = index;
				cursor = index + 1U;
				found = true;
				break;
			}
			if (found)
				continue;
			for (std::size_t index = 0; index < reserved; ++index) {
				burstQueue[a_slots[index]].state.store(
					BurstSlotState::kEmpty, std::memory_order_release);
			}
			return false;
		}
		return true;
	}

	void ParticleRuntime::PublishBurstSlot(
		std::uint32_t a_slot,
		const BurstRequestGPU& a_request,
		std::uint32_t a_generation) noexcept
	{
		auto& slot = burstQueue[a_slot];
		slot.request = a_request;
		slot.generation = a_generation;
		slot.state.store(BurstSlotState::kReady, std::memory_order_release);
	}

	void ParticleRuntime::Reset()
	{
		// GameLoaded may run off-thread; RunFrame owns immediate-context reset work.
		resetPending.store(true, std::memory_order_release);
		for (auto* observer : observers)
			observer->OnRuntimeReset();
	}

	void ParticleRuntime::AddObserver(IParticleRuntimeObserver* a_observer)
	{
		if (a_observer && std::ranges::find(observers, a_observer) == observers.end())
			observers.push_back(a_observer);
	}

	void ParticleRuntime::NotifyStageDrawn(ParticleRenderStage a_stage)
	{
		for (auto* observer : observers)
			observer->OnStageDrawn(a_stage);
	}

	bool ParticleRuntime::HasStageWork(ParticleRenderStage a_stage) const
	{
		return (activeStages & StageBit(a_stage)) != 0 || std::ranges::any_of(observers, [a_stage](const auto* observer) { return observer->HasIdleWork(a_stage); });
	}

	void ParticleRuntime::ClearShaderCache()
	{
		std::array<IParticleRenderer*, kRenderClassCount> rendererCallbacks{};
		std::uint32_t rendererCallbackCount{};
		for (std::uint32_t index = 0; index < registeredRenderClassCount; ++index) {
			if (!renderers[index].registered || !renderers[index].renderer)
				continue;
			rendererCallbacks[rendererCallbackCount++] = renderers[index].renderer;
			renderers[index].setupPending = true;
		}
		rendererSetupPending.store(true, std::memory_order_release);
		for (std::uint32_t index = 0; index < rendererCallbackCount; ++index)
			rendererCallbacks[index]->ClearShaderCache();
		std::array<INewbornParticleInitializer*, kMaxNewbornInitializers> initializerCallbacks{};
		std::uint32_t initializerCallbackCount{};
		for (std::uint32_t index = 0; index < registeredNewbornInitializerCount; ++index) {
			auto& slot = newbornInitializers[index];
			if (!slot.registered || !slot.initializer)
				continue;
			initializerCallbacks[initializerCallbackCount++] = slot.initializer;
			slot.setupPending = true;
		}
		initializerSetupPending.store(true, std::memory_order_release);
		for (std::uint32_t index = 0; index < initializerCallbackCount; ++index)
			initializerCallbacks[index]->ClearShaderCache();
		resetCountersCS = nullptr;
		resetDynamicCountersCS = nullptr;
		buildSimulationArgsCS = nullptr;
		buildRenderArgsCS = nullptr;
		emissionPlanCS = nullptr;
		emissionCS = nullptr;
		applyEmitterCommandsCS = nullptr;
		updateEmittersCS = nullptr;
		buildRouteArgsCS = nullptr;
		simulationCS = nullptr;
		indexParticlesCS = nullptr;
		reorderParticlesCS = nullptr;
		ribbonSimulationCS = nullptr;
		ribbonPrepareCS = nullptr;
		reclassifySimulationProfilesCS = nullptr;
		classifyPersistentCS = nullptr;
		transitionCS = nullptr;
		freeClaimCS = nullptr;
		freeMergeCS = nullptr;
		builtinMaintenanceCS = nullptr;
		countEventConsumerCS = nullptr;
		debugVS = nullptr;
		debugPS = nullptr;
		ready = false;
	}

	void ParticleRuntime::SetSimulationProfile(
		SimulationProfileID a_id,
		const SimulationProfileGPU& a_profile)
	{
		if (a_id >= kMaxSimulationProfiles)
			throw std::out_of_range("SSPP simulation profile ID exceeds GPU capacity");
		if (!IsFinite(a_profile.acceleration) ||
			!IsFinite(a_profile.sphericalCenterStrength[0]) ||
			!IsFinite(a_profile.sphericalCenterStrength[1]) ||
			!IsFinite(a_profile.linearDragDiagonal) ||
			!IsFinite(a_profile.linearDragOffDiagonal) ||
			!AreFinite(
				a_profile.drag,
				a_profile.restitution,
				a_profile.friction,
				a_profile.settleSpeed,
				a_profile.surfaceOffset,
				a_profile.fallSpeed, a_profile.windInfluence, a_profile.aerodynamicDragCoefficient, a_profile.massPerArea, a_profile.materialDensity, a_profile.plateResponse,
				a_profile.flutterStrength, a_profile.flutterFrequency, a_profile.aerodynamicVariation,
				a_profile.turbulenceAcceleration, a_profile.sphericalDecay.x, a_profile.sphericalDecay.y)) {
			throw std::invalid_argument("SSPP simulation profile contains a non-finite value");
		}
		if (a_profile.flutterStrength < 0.0F || a_profile.flutterFrequency < 0.0F ||
			a_profile.aerodynamicVariation < 0.0F || a_profile.aerodynamicVariation > 0.9F ||
			a_profile.plateResponse < 0.0F || (a_profile.plateResponse > 0.0F && a_profile.massPerArea <= 0.0F) ||
			a_profile.fallSpeed < 0.0F || a_profile.windInfluence < 0.0F || a_profile.aerodynamicDragCoefficient < 0.0F || a_profile.massPerArea < 0.0F || a_profile.materialDensity < 0.0F ||
			((a_profile.massPerArea > 0.0F) != (a_profile.materialDensity > 0.0F))) {
			throw std::invalid_argument("SSPP simulation profile contains an out-of-range value");
		}
		const bool simulationClassChanged =
			a_id < simulationProfiles.size() &&
			simulationProfiles[a_id].simulationClass < kSimulationClassCount &&
			a_profile.simulationClass < kSimulationClassCount &&
			simulationProfiles[a_id].simulationClass != a_profile.simulationClass;
		if (simulationProfiles.size() <= a_id) {
			SimulationProfileGPU invalid{};
			invalid.simulationClass = static_cast<std::uint32_t>(SimulationClass::kCount);
			simulationProfiles.resize(a_id + 1U, invalid);
		}
		auto profile = a_profile;
		profile.responseTableOffset = a_id * kCollisionRuleSlots;
		simulationProfiles[a_id] = profile;
		RecordCollisionProviderActivity(profile.queryPolicy);
		if (simulationProfileKeys.size() <= a_id)
			simulationProfileKeys.resize(a_id + 1U);
		if (collisionRules.size() < (a_id + 1U) * kCollisionRuleSlots)
			collisionRules.resize((a_id + 1U) * kCollisionRuleSlots);
		RefreshCollisionProviderConfiguration();
		configurationDirty = true;
		if (simulationClassChanged) {
			simulationProfileReclassificationPending.store(true, std::memory_order_release);
		}
	}

	SimulationProfileID ParticleRuntime::RegisterSimulationProfile(
		std::string_view a_stableKey,
		const SimulationProfileGPU& a_profile)
	{
		if (a_stableKey.empty())
			return kInvalidRoute;
		for (SimulationProfileID id = 0; id < simulationProfileKeys.size(); ++id) {
			if (simulationProfileKeys[id] != a_stableKey)
				continue;
			SetSimulationProfile(id, a_profile);
			return id;
		}
		if (simulationProfiles.size() >= kMaxSimulationProfiles) {
			logger::error(
				"[SSPP 2.0] Simulation profile '{}' rejected: the {}-profile registry is full",
				a_stableKey,
				kMaxSimulationProfiles);
			return kInvalidRoute;
		}
		const auto id = static_cast<SimulationProfileID>(simulationProfiles.size());
		simulationProfileKeys.resize(id);
		simulationProfileKeys.emplace_back(a_stableKey);
		SetSimulationProfile(id, a_profile);
		return id;
	}

	void ParticleRuntime::SetParticleTemplate(
		ParticleTemplateID a_id,
		const ParticleTemplateGPU& a_template)
	{
		if (a_id >= kMaxParticleTemplates)
			throw std::out_of_range("SSPP particle template ID exceeds GPU capacity");
		if (a_template.renderClass >= kRenderClassCount) {
			logger::error("[SSPP] Rejected particle template {}: invalid render class {}", a_id, a_template.renderClass);
			return;
		}
		if (particleTemplates.size() <= a_id) {
			ParticleTemplateGPU invalid{};
			invalid.simulationProfile = kInvalidRoute;
			invalid.renderClass = kInvalidRoute;
			invalid.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kFree);
			invalid.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
			particleTemplates.resize(a_id + 1U, invalid);
		}
		particleTemplates[a_id] = a_template;
		if (particleTemplateKeys.size() <= a_id)
			particleTemplateKeys.resize(a_id + 1U);
		RefreshCollisionProviderConfiguration();
		configurationDirty = true;
	}

	ParticleTemplateID ParticleRuntime::RegisterParticleTemplate(
		std::string_view a_stableKey,
		const ParticleTemplateGPU& a_template)
	{
		if (a_stableKey.empty())
			return kInvalidRoute;
		for (ParticleTemplateID id = 0; id < particleTemplateKeys.size(); ++id) {
			if (particleTemplateKeys[id] != a_stableKey)
				continue;
			SetParticleTemplate(id, a_template);
			return id;
		}
		if (particleTemplates.size() >= kMaxParticleTemplates) {
			logger::error(
				"[SSPP 2.0] Particle template '{}' rejected: the {}-template registry is full",
				a_stableKey,
				kMaxParticleTemplates);
			return kInvalidRoute;
		}
		const auto id = static_cast<ParticleTemplateID>(particleTemplates.size());
		particleTemplateKeys.resize(id);
		particleTemplateKeys.emplace_back(a_stableKey);
		SetParticleTemplate(id, a_template);
		return id;
	}

	void ParticleRuntime::SetEmissionProfile(
		EmissionProfileID a_id,
		const EmissionProfileGPU& a_profile)
	{
		if (a_id >= kMaxEmissionProfiles)
			throw std::out_of_range("SSPP emission profile ID exceeds GPU capacity");
		if (!IsValidEmissionProfile(a_profile))
			throw std::invalid_argument("SSPP emission profile contains invalid data");
		if (emissionProfiles.size() <= a_id) {
			EmissionProfileGPU invalid{};
			invalid.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
			emissionProfiles.resize(a_id + 1U, invalid);
		}
		emissionProfiles[a_id] = a_profile;
		if (emissionProfileKeys.size() <= a_id)
			emissionProfileKeys.resize(a_id + 1U);
		configurationDirty = true;
	}

	EmissionProfileID ParticleRuntime::RegisterEmissionProfile(
		std::string_view a_stableKey,
		const EmissionProfileGPU& a_profile)
	{
		if (a_stableKey.empty())
			return kInvalidRoute;
		for (EmissionProfileID id = 0; id < emissionProfileKeys.size(); ++id) {
			if (emissionProfileKeys[id] != a_stableKey)
				continue;
			SetEmissionProfile(id, a_profile);
			return id;
		}
		if (emissionProfiles.size() >= kMaxEmissionProfiles) {
			logger::error(
				"[SSPP 2.0] Emission profile '{}' rejected: the {}-profile registry is full",
				a_stableKey,
				kMaxEmissionProfiles);
			return kInvalidRoute;
		}
		const auto id = static_cast<EmissionProfileID>(emissionProfiles.size());
		emissionProfileKeys.resize(id);
		emissionProfileKeys.emplace_back(a_stableKey);
		SetEmissionProfile(id, a_profile);
		return id;
	}

	void ParticleRuntime::SetCollisionRule(
		SimulationProfileID a_profileID,
		CollisionChannel a_channel,
		const CollisionRuleGPU& a_rule)
	{
		if (a_profileID >= simulationProfiles.size())
			throw std::out_of_range("SSPP collision rule references an undefined simulation profile");
		if (a_rule.response > static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill))
			throw std::invalid_argument("SSPP collision rule uses an undefined response");
		if (a_rule.response == static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill) &&
			a_rule.eventRoute >= kMaxEventRoutes) {
			throw std::out_of_range("SSPP terminal collision rule exceeds event-route capacity");
		}
		const auto slot = CollisionRuleIndex(a_channel);
		if (slot == kInvalidRoute)
			throw std::invalid_argument("SSPP collision rule requires one semantic channel");
		const auto ruleIndex = simulationProfiles[a_profileID].responseTableOffset + slot;
		if (ruleIndex >= kMaxCollisionRules)
			throw std::out_of_range("SSPP collision response table exceeds GPU capacity");
		if (collisionRules.size() <= ruleIndex)
			collisionRules.resize(ruleIndex + 1U);
		collisionRules[ruleIndex] = a_rule;
		configurationDirty = true;
	}

	void ParticleRuntime::UploadDirtyConfiguration()
	{
		if (!simulationProfileBuffer || !collisionRuleBuffer || !particleTemplateBuffer ||
			!emissionProfileBuffer || !featureBuffer)
			return;
		const auto pendingFeatureGeneration =
			featureConfigurationGeneration.load(std::memory_order_acquire);
		if (!configurationDirty &&
			uploadedFeatureConfigurationGeneration == pendingFeatureGeneration)
			return;
		if (configurationDirty) {
			UploadDynamicBuffer(
				*simulationProfileBuffer,
				simulationProfiles.data(),
				simulationProfiles.size() * sizeof(SimulationProfileGPU),
				true);
			UploadDynamicBuffer(
				*collisionRuleBuffer,
				collisionRules.data(),
				collisionRules.size() * sizeof(CollisionRuleGPU),
				true);
			UploadDynamicBuffer(
				*particleTemplateBuffer,
				particleTemplates.data(),
				particleTemplates.size() * sizeof(ParticleTemplateGPU),
				true);
			UploadDynamicBuffer(
				*emissionProfileBuffer,
				emissionProfiles.data(),
				emissionProfiles.size() * sizeof(EmissionProfileGPU),
				true);
			configurationDirty = false;
		}
		if (uploadedFeatureConfigurationGeneration != pendingFeatureGeneration) {
			UploadDynamicBuffer(
				*featureBuffer,
				features.data(),
				features.size() * sizeof(ParticleFeatureGPU),
				true);
			uploadedFeatureConfigurationGeneration = pendingFeatureGeneration;
		}
	}

	void ParticleRuntime::UploadRouteDescriptors()
	{
		if (!routeDescriptors ||
			!routeDescriptorConfigurationDirty.exchange(false, std::memory_order_acq_rel))
			return;
		std::array<RouteDescriptorGPU, kRouteCount> descriptors{};
		const auto persistentListCount = registeredPersistentListCount;
		for (std::uint32_t route = 0; route < kRouteCount; ++route) {
			auto& descriptor = descriptors[route];
			descriptor.baseOffset = route * capacity;
			descriptor.capacity = capacity;
			descriptor.counterOffset = kRoute + route;
			if (route < kSimulationClassCount) {
				descriptor.destinationKind =
					static_cast<std::uint32_t>(RouteDestinationKind::kDynamic);
				descriptor.destinationIndex = route;
			} else if (route < kPersistentRouteBase + kPersistentListCount) {
				descriptor.destinationKind =
					static_cast<std::uint32_t>(RouteDestinationKind::kPersistent);
				descriptor.destinationIndex = route - kPersistentRouteBase;
				const auto& list = persistentLists[descriptor.destinationIndex];
				if (list.registered) {
					descriptor.capacity = list.desc.capacity == 0 ? capacity :
					                                                std::min(list.desc.capacity, capacity);
					descriptor.ownerFeature = list.desc.ownerFeature;
				} else {
					descriptor.capacity = 0;
				}
			} else if (route == kFreeReturnRoute) {
				descriptor.destinationKind =
					static_cast<std::uint32_t>(RouteDestinationKind::kFreeReturn);
				descriptor.destinationIndex = kInvalidRoute;
			} else {
				descriptor.destinationKind =
					static_cast<std::uint32_t>(RouteDestinationKind::kQuarantine);
				descriptor.destinationIndex = kInvalidRoute;
			}
		}
		try {
			UploadDynamicBuffer(
				*routeDescriptors,
				descriptors.data(),
				sizeof(descriptors),
				false);
			publishedPersistentListCount = persistentListCount;
		} catch (...) {
			routeDescriptorConfigurationDirty.store(true, std::memory_order_release);
			throw;
		}
	}

	void ParticleRuntime::RefreshCollisionProviderConfiguration() noexcept
	{
		std::array<std::uint32_t, kSimulationClassCount> classMasks{};
		for (const auto& profile : simulationProfiles) {
			if (profile.simulationClass >= kSimulationClassCount)
				continue;
			classMasks[profile.simulationClass] |=
				profile.queryPolicy & kAllCollisionProviders;
		}
		for (std::uint32_t index = 0; index < kSimulationClassCount; ++index) {
			simulationClassCollisionProviderMasks[index].store(
				classMasks[index], std::memory_order_release);
		}

		for (ParticleTemplateID templateID = 0;
			templateID < particleTemplateCollisionProviderMasks.size();
			++templateID) {
			std::uint32_t mask{};
			if (templateID < particleTemplates.size()) {
				const auto& particleTemplate = particleTemplates[templateID];
				if (particleTemplate.simulationProfile < simulationProfiles.size()) {
					mask |= simulationProfiles[particleTemplate.simulationProfile].queryPolicy &
					        kAllCollisionProviders;
				}
				if (particleTemplate.spawnPlacement ==
					static_cast<std::uint32_t>(SpawnPlacement::kProjectToWorldSolid)) {
					mask |= static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth) |
					        static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField);
				}
				if (particleTemplate.lifecyclePhase ==
						static_cast<std::uint32_t>(LifecyclePhase::kPersistent) &&
					particleTemplate.persistentListID < kPersistentListCount) {
					mask |= persistentListCollisionProviderMasks[particleTemplate.persistentListID]
					            .load(std::memory_order_acquire);
				}
			}
			particleTemplateCollisionProviderMasks[templateID].store(
				mask & kAllCollisionProviders, std::memory_order_release);
		}
	}

	std::uint32_t ParticleRuntime::CollisionProvidersForTemplate(
		ParticleTemplateID a_template) const noexcept
	{
		if (a_template >= particleTemplateCollisionProviderMasks.size())
			return 0;
		return particleTemplateCollisionProviderMasks[a_template].load(
			std::memory_order_acquire);
	}

	std::uint32_t ParticleRuntime::EmitterCollisionProviderMask(
		const EmitterDesc& a_desc) const noexcept
	{
		return (a_desc.flags & static_cast<std::uint32_t>(EmitterFlags::kEnabled)) != 0 ?
		           CollisionProvidersForTemplate(a_desc.particleTemplate) :
		           0U;
	}

	void ParticleRuntime::RecordCollisionProviderActivity(std::uint32_t a_mask) noexcept
	{
		a_mask &= kAllCollisionProviders;
		auto observed = collisionProviderActivityState.load(std::memory_order_relaxed);
		for (;;) {
			const auto currentMask = static_cast<std::uint32_t>(observed >> 32U);
			const auto currentEpoch = static_cast<std::uint32_t>(observed);
			const auto nextEpoch = currentEpoch + 1U;
			const auto desired =
				(static_cast<std::uint64_t>(currentMask | a_mask) << 32U) | nextEpoch;
			if (collisionProviderActivityState.compare_exchange_weak(
					observed,
					desired,
					std::memory_order_release,
					std::memory_order_relaxed)) {
				return;
			}
		}
	}

	std::uint32_t ParticleRuntime::CollisionProviderActivityEpoch() const noexcept
	{
		return static_cast<std::uint32_t>(
			collisionProviderActivityState.load(std::memory_order_acquire));
	}

	void ParticleRuntime::ReconcileCollisionProviders(
		std::uint32_t a_sampledEpoch,
		std::uint32_t a_requiredMask) noexcept
	{
		a_requiredMask &= kAllCollisionProviders;
		auto observed = collisionProviderActivityState.load(std::memory_order_acquire);
		for (;;) {
			const auto currentEpoch = static_cast<std::uint32_t>(observed);
			const auto currentMask = static_cast<std::uint32_t>(observed >> 32U);
			const auto desiredMask = currentEpoch == a_sampledEpoch ?
			                             a_requiredMask :
			                             (currentMask | a_requiredMask);
			const auto desired =
				(static_cast<std::uint64_t>(desiredMask) << 32U) | currentEpoch;
			if (desired == observed || collisionProviderActivityState.compare_exchange_weak(
										   observed,
										   desired,
										   std::memory_order_acq_rel,
										   std::memory_order_acquire)) {
				return;
			}
		}
	}

	void ParticleRuntime::SetupRegisteredRenderers()
	{
		if (!rendererSetupPending.exchange(false, std::memory_order_acq_rel))
			return;
		struct PendingSetup
		{
			RenderClassID id{};
			IParticleRenderer* renderer{};
		};
		std::array<PendingSetup, kRenderClassCount> pending{};
		std::uint32_t pendingCount{};
		for (RenderClassID id = 0; id < registeredRenderClassCount; ++id) {
			auto& slot = renderers[id];
			if (!slot.registered || !slot.setupPending || !slot.renderer)
				continue;
			pending[pendingCount++] = { id, slot.renderer };
			slot.setupPending = false;
		}

		for (std::uint32_t index = 0; index < pendingCount; ++index) {
			auto* renderer = pending[index].renderer;
			try {
				renderer->SetupResources();
			} catch (...) {
				for (std::uint32_t retry = index; retry < pendingCount; ++retry) {
					const auto& failed = pending[retry];
					if (failed.id < registeredRenderClassCount &&
						renderers[failed.id].renderer == failed.renderer) {
						renderers[failed.id].setupPending = true;
					}
				}
				rendererSetupPending.store(true, std::memory_order_release);
				throw;
			}
		}
	}

	void ParticleRuntime::SetupRegisteredInitializers()
	{
		if (!initializerSetupPending.exchange(false, std::memory_order_acq_rel))
			return;
		struct PendingSetup
		{
			NewbornInitializerID id{};
			INewbornParticleInitializer* initializer{};
		};
		std::array<PendingSetup, kMaxNewbornInitializers> pending{};
		std::uint32_t pendingCount{};
		for (NewbornInitializerID id = 0; id < registeredNewbornInitializerCount; ++id) {
			auto& slot = newbornInitializers[id];
			if (!slot.registered || !slot.setupPending || !slot.initializer)
				continue;
			pending[pendingCount++] = { id, slot.initializer };
			slot.setupPending = false;
		}

		for (std::uint32_t index = 0; index < pendingCount; ++index) {
			auto* initializer = pending[index].initializer;
			try {
				initializer->SetupResources();
			} catch (...) {
				for (std::uint32_t retry = index; retry < pendingCount; ++retry) {
					const auto& failed = pending[retry];
					if (failed.id < registeredNewbornInitializerCount &&
						newbornInitializers[failed.id].initializer == failed.initializer) {
						newbornInitializers[failed.id].setupPending = true;
					}
				}
				initializerSetupPending.store(true, std::memory_order_release);
				throw;
			}
		}
	}

	void ParticleRuntime::RefreshInitializerExecutionPlan()
	{
		const auto pendingGeneration =
			initializerConfigurationGeneration.load(std::memory_order_acquire);
		if (publishedInitializerConfigurationGeneration == pendingGeneration)
			return;

		std::array<InitializerExecutionSlot, kMaxNewbornInitializers> plan{};
		const auto planCount = registeredNewbornInitializerCount;
		const auto snapshotGeneration =
			initializerConfigurationGeneration.load(std::memory_order_relaxed);
		for (NewbornInitializerID id = 0; id < planCount; ++id) {
			const auto& source = newbornInitializers[id];
			auto& destination = plan[id];
			destination.id = id;
			destination.initializer = source.initializer;
			destination.desc = source.desc;
		}
		initializerExecutionPlan = std::move(plan);
		initializerExecutionCount = planCount;
		publishedInitializerConfigurationGeneration = snapshotGeneration;
	}

	void ParticleRuntime::RefreshRenderClassConfiguration()
	{
		if (!renderClassBuffer)
			return;

		const auto pendingGeneration =
			rendererConfigurationGeneration.load(std::memory_order_acquire);
		const bool registryChanged =
			publishedRendererConfigurationGeneration != pendingGeneration;
		if (registryChanged) {
			std::array<RendererExecutionSlot, kRenderClassCount> plan{};
			const auto planCount = registeredRenderClassCount;
			const auto snapshotGeneration =
				rendererConfigurationGeneration.load(std::memory_order_relaxed);
			for (RenderClassID renderClass = 0; renderClass < planCount; ++renderClass) {
				const auto& source = renderers[renderClass];
				auto& destination = plan[renderClass];
				destination.renderClass = renderClass;
				destination.renderer = source.renderer;
				destination.desc = source.desc;
				for (auto* name : { &destination.desc.preparationProfilerName, &destination.desc.drawProfilerName }) {
					if (name->starts_with("SSPP::"))
						name->erase(0, 6);
					name->insert(0, "SSPP::Rendering::");
				}
			}
			std::stable_sort(
				plan.begin(),
				plan.begin() + planCount,
				[](const RendererExecutionSlot& a_left, const RendererExecutionSlot& a_right) {
					if (a_left.desc.drawOrder != a_right.desc.drawOrder)
						return a_left.desc.drawOrder < a_right.desc.drawOrder;
					return a_left.renderClass < a_right.renderClass;
				});
			rendererExecutionPlan = std::move(plan);
			rendererExecutionCount = planCount;
			publishedRendererConfigurationGeneration = snapshotGeneration;
		}

		std::array<RenderClassGPU, kRenderClassCount> gpuDescriptors{};
		bool changed = registryChanged;
		for (std::uint32_t index = 0; index < rendererExecutionCount; ++index) {
			auto& slot = rendererExecutionPlan[index];
			RenderClassGPU gpu{};
			gpu.enabled = slot.desc.enabled && slot.renderer && slot.renderer->IsReady() ? 1U : 0U;
			gpu.vertexCountPerInstance = slot.desc.vertexCountPerInstance;
			gpu.flatDraw = slot.desc.flatDraw ? 1U : 0U;
			gpu.startVertexLocation = slot.desc.startVertexLocation;
			gpu.preparationThreads = std::min(slot.desc.preparationThreads, 1024U);
			gpu.cullRadiusScale = std::isfinite(slot.desc.cullRadiusScale) ?
			                          std::max(slot.desc.cullRadiusScale, 0.0F) :
			                          1.0F;
			gpu.maximumDistance = std::isfinite(slot.desc.maximumDistance) ?
			                          std::max(slot.desc.maximumDistance, 0.0F) :
			                          0.0F;
			gpu.cullingFlags = slot.desc.cullingFlags &
			                   (static_cast<std::uint32_t>(RenderCullFlags::kFrustum) |
								   static_cast<std::uint32_t>(RenderCullFlags::kDistance));
			const auto descriptorOffset = slot.renderClass * sizeof(RenderClassGPU);
			changed = changed ||
			          std::memcmp(
						  renderClassGPUDescriptorBytes.data() + descriptorOffset,
						  &gpu,
						  sizeof(gpu)) != 0;
			gpuDescriptors[slot.renderClass] = gpu;
			slot.enabled = gpu.enabled != 0;
		}
		if (!changed)
			return;

		UploadDynamicBuffer(
			*renderClassBuffer,
			gpuDescriptors.data(),
			sizeof(gpuDescriptors),
			false);
		std::memcpy(
			renderClassGPUDescriptorBytes.data(),
			gpuDescriptors.data(),
			sizeof(gpuDescriptors));
	}

	PersistentEmitterGPU ParticleRuntime::BuildEmitterGPU(
		const EmitterDesc& a_desc,
		std::uint32_t a_generation) noexcept
	{
		PersistentEmitterGPU emitter{};
		emitter.origin = a_desc.origin;
		emitter.strength = std::max(a_desc.strength, 0.0F);
		emitter.forward = NormalizeAxis(a_desc.forward);
		emitter.seed = a_desc.seed;
		emitter.right = NormalizeAxis(a_desc.right);
		emitter.particleTemplate = a_desc.particleTemplate;
		emitter.vertical = NormalizeAxis(a_desc.vertical);
		emitter.emissionProfile = a_desc.emissionProfile;
		emitter.boundsMin = a_desc.boundsMin;
		emitter.particlesPerSecond = std::max(a_desc.particlesPerSecond, 0.0F);
		emitter.boundsMax = a_desc.boundsMax;
		emitter.shapeParameters = a_desc.shapeParameters;
		emitter.generation = a_generation;
		emitter.priority = a_desc.priority;
		emitter.ownerFeature = a_desc.ownerFeature;
		emitter.payloadID = a_desc.payloadID;
		emitter.flags = a_desc.flags;
		emitter.state = static_cast<std::uint32_t>(EmitterState::kActive);
		return emitter;
	}

	EmitterHandle ParticleRuntime::CreateEmitter(const EmitterDesc& a_desc) noexcept
	{
		if (a_desc.particleTemplate >= kMaxParticleTemplates ||
			a_desc.emissionProfile >= kMaxEmissionProfiles ||
			a_desc.ownerFeature >= registeredFeatureCount.load(std::memory_order_acquire) ||
			!IsValidEmitterDesc(a_desc)) {
			rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
			return {};
		}

		if (freeEmitterSlots.empty()) {
			rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
			return {};
		}
		const auto index = freeEmitterSlots.back();
		freeEmitterSlots.pop_back();
		auto& slot = emitterSlots[index];
		slot.generation += 1U;
		if (slot.generation == 0)
			slot.generation = 1U;
		slot.desired = a_desc;
		slot.state = CPUSlotState::kLive;
		slot.pending = PendingEmitterOperation::kCreate;
		if (!slot.queued) {
			if (dirtyEmitterCount >= dirtyEmitterSlots.size()) {
				slot.state = CPUSlotState::kFree;
				slot.pending = PendingEmitterOperation::kNone;
				freeEmitterSlots.push_back(index);
				rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
				return {};
			}
			slot.queued = true;
			dirtyEmitterSlots[dirtyEmitterCount++] = index;
		}
		const auto providerMask = EmitterCollisionProviderMask(a_desc);
		liveEmitterCollisionProviderMasks[index].store(providerMask, std::memory_order_release);
		RecordCollisionProviderActivity(providerMask);
		return { index, slot.generation };
	}

	bool ParticleRuntime::UpdateEmitter(
		EmitterHandle a_handle,
		const EmitterDesc& a_desc) noexcept
	{
		if (!a_handle.Valid() || a_handle.index >= kMaxPersistentEmitters) {
			rejectedEmitterHandles.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (a_desc.particleTemplate >= kMaxParticleTemplates ||
			a_desc.emissionProfile >= kMaxEmissionProfiles ||
			a_desc.ownerFeature >= registeredFeatureCount.load(std::memory_order_acquire) ||
			!IsValidEmitterDesc(a_desc)) {
			rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		auto& slot = emitterSlots[a_handle.index];
		if (slot.state != CPUSlotState::kLive || slot.generation != a_handle.generation) {
			rejectedEmitterHandles.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (!slot.queued) {
			if (dirtyEmitterCount >= dirtyEmitterSlots.size()) {
				rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			slot.queued = true;
			slot.pending = PendingEmitterOperation::kUpdate;
			dirtyEmitterSlots[dirtyEmitterCount++] = a_handle.index;
		} else if (slot.pending != PendingEmitterOperation::kCreate) {
			slot.pending = PendingEmitterOperation::kUpdate;
		}
		slot.desired = a_desc;
		const auto providerMask = EmitterCollisionProviderMask(a_desc);
		liveEmitterCollisionProviderMasks[a_handle.index].store(
			providerMask, std::memory_order_release);
		RecordCollisionProviderActivity(providerMask);
		return true;
	}

	bool ParticleRuntime::DestroyEmitter(EmitterHandle a_handle) noexcept
	{
		if (!a_handle.Valid() || a_handle.index >= kMaxPersistentEmitters) {
			rejectedEmitterHandles.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		auto& slot = emitterSlots[a_handle.index];
		if (slot.state != CPUSlotState::kLive || slot.generation != a_handle.generation) {
			rejectedEmitterHandles.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		slot.state = CPUSlotState::kPendingDestroy;
		if (slot.queued && slot.pending == PendingEmitterOperation::kCreate) {
			slot.pending = PendingEmitterOperation::kCancelCreate;
		} else {
			slot.pending = PendingEmitterOperation::kDestroy;
			if (!slot.queued) {
				if (dirtyEmitterCount >= dirtyEmitterSlots.size()) {
					slot.state = CPUSlotState::kLive;
					slot.pending = PendingEmitterOperation::kNone;
					rejectedEmitterCommands.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				slot.queued = true;
				dirtyEmitterSlots[dirtyEmitterCount++] = a_handle.index;
			}
		}
		liveEmitterCollisionProviderMasks[a_handle.index].store(0, std::memory_order_release);
		RecordCollisionProviderActivity(0);
		return true;
	}

	bool ParticleRuntime::QueueBurst(const BurstRequestGPU& a_request) noexcept
	{
		if (a_request.count == 0)
			return false;
		const auto featureCount = registeredFeatureCount.load(std::memory_order_acquire);
		const bool validFeature = a_request.ownerFeature < featureCount;
		if (!validFeature || a_request.particleTemplate >= kMaxParticleTemplates ||
			!IsValidBurstRequest(a_request)) {
			rejectedCPUCommands.fetch_add(1, std::memory_order_relaxed);
			rejectedCPUParticles.fetch_add(a_request.count, std::memory_order_relaxed);
			if (validFeature) {
				rejectedCPURequestedByFeature[a_request.ownerFeature].fetch_add(
					a_request.count, std::memory_order_relaxed);
				rejectedCPUDroppedByFeature[a_request.ownerFeature].fetch_add(
					a_request.count, std::memory_order_relaxed);
			}
			return false;
		}
		const auto generation = burstQueueGeneration.load(std::memory_order_acquire);
		std::array<std::uint32_t, 1> slots{};
		if (!ReserveBurstSlots(slots)) {
			rejectedCPUCommands.fetch_add(1, std::memory_order_relaxed);
			rejectedCPUParticles.fetch_add(a_request.count, std::memory_order_relaxed);
			rejectedCPURequestedByFeature[a_request.ownerFeature].fetch_add(
				a_request.count, std::memory_order_relaxed);
			rejectedCPUDroppedByFeature[a_request.ownerFeature].fetch_add(
				a_request.count, std::memory_order_relaxed);
			return false;
		}
		RecordCollisionProviderActivity(
			CollisionProvidersForTemplate(a_request.particleTemplate));
		PublishBurstSlot(
			slots.front(),
			a_request,
			generation);
		return true;
	}

	bool ParticleRuntime::QueueDebugBurst(const float3& a_origin, const float3& a_forward) noexcept
	{
		BurstRequestGPU base{};
		base.origin = a_origin;
		base.forward = NormalizeAxis(a_forward);
		const auto referenceUp = std::abs(base.forward.z) > 0.98F ?
		                             float3{ 0.0F, 1.0F, 0.0F } :
		                             float3{ 0.0F, 0.0F, 1.0F };
		base.right = NormalizeAxis(base.forward.Cross(referenceUp));
		base.vertical = NormalizeAxis(base.right.Cross(base.forward));
		base.count = 24;
		base.ownerFeature = kDebugFeature;
		base.initialSpeed = { { 120.0F, 480.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F };
		base.horizontalAngleDegrees = { { -35.0F, 35.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F };
		base.verticalAngleDegrees = { { -20.0F, 35.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F };
		base.lifetime = { { 1.5F, 4.0F }, static_cast<std::uint32_t>(DistributionType::kNormal), 1.0F };
		base.radius = { { 3.0F, 8.0F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
		base.opacity = { { 0.55F, 0.95F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };

		static constexpr std::array<ParticleTemplateID, 4> templates{
			kDebugNoCollisionTemplate,
			kDebugWorldTemplate,
			kDebugWorldWaterTemplate,
			kDebugWorldPlayerTemplate
		};
		std::array<BurstRequestGPU, templates.size()> requests{};
		static constexpr std::array<float, 4> lateralOffsets{ -24.0F, -8.0F, 8.0F, 0.0F };
		for (std::uint32_t index = 0; index < requests.size(); ++index) {
			requests[index] = base;
			requests[index].origin = float3{
				a_origin.x + base.right.x * lateralOffsets[index],
				a_origin.y + base.right.y * lateralOffsets[index],
				a_origin.z + base.right.z * lateralOffsets[index]
			};
			requests[index].seed = static_cast<std::uint32_t>(
				frameCounter * 0x9E3779B9ULL + 0x51A7E123ULL + index * 0x85EBCA6BU);
			requests[index].particleTemplate = templates[index];
		}

		const auto generation = burstQueueGeneration.load(std::memory_order_acquire);
		std::array<std::uint32_t, requests.size()> slots{};
		if (!ReserveBurstSlots(slots)) {
			rejectedCPUCommands.fetch_add(requests.size(), std::memory_order_relaxed);
			rejectedCPUParticles.fetch_add(base.count * requests.size(), std::memory_order_relaxed);
			rejectedCPURequestedByFeature[kDebugFeature].fetch_add(
				base.count * requests.size(), std::memory_order_relaxed);
			rejectedCPUDroppedByFeature[kDebugFeature].fetch_add(
				base.count * requests.size(), std::memory_order_relaxed);
			return false;
		}
		std::uint32_t providerMask{};
		for (const auto particleTemplate : templates)
			providerMask |= CollisionProvidersForTemplate(particleTemplate);
		RecordCollisionProviderActivity(providerMask);
		for (std::size_t index = 0; index < requests.size(); ++index)
			PublishBurstSlot(slots[index], requests[index], generation);
		return true;
	}

	std::uint32_t ParticleRuntime::InitializerMaskForTemplate(ParticleTemplateID a_template) const noexcept
	{
		if (a_template >= particleTemplates.size())
			return 0;
		const auto initializer = particleTemplates[a_template].customInitialization;
		return initializer < kMaxNewbornInitializers ? 1U << initializer : 0U;
	}

	ParticleUses ParticleRuntime::UsesForTemplate(ParticleTemplateID a_template) const noexcept
	{
		ParticleUses uses{};
		if (a_template >= particleTemplates.size())
			return uses;
		const auto& source = particleTemplates[a_template];
		if (source.renderClass < kRenderClassCount)
			uses.renderClasses = 1U << source.renderClass;
		if (source.persistentListID < kPersistentListCount)
			uses.persistentLists = 1U << source.persistentListID;
		AddProfileUses(source.simulationProfile, kMaximumProfileTransitions, uses);
		return uses;
	}

	void ParticleRuntime::AddProfileUses(SimulationProfileID a_profile, std::uint32_t a_transitions, ParticleUses& a_uses) const noexcept
	{
		if (a_profile >= simulationProfiles.size())
			return;
		const auto& profile = simulationProfiles[a_profile];
		a_uses.wind |= SamplesWind(profile);
		for (std::uint32_t slot = 0; slot < kCollisionRuleSlots; ++slot) {
			const auto ruleIndex = profile.responseTableOffset + slot;
			if (ruleIndex >= collisionRules.size())
				break;
			const auto& rule = collisionRules[ruleIndex];
			if (rule.eventRoute < kEventRouteCount)
				a_uses.eventRoutes |= 1U << rule.eventRoute;
			if (rule.destinationListID < kPersistentListCount)
				a_uses.persistentLists |= 1U << rule.destinationListID;
			if (rule.nextSimulationProfileID == kInvalidRoute || rule.nextSimulationProfileID == a_profile)
				continue;
			if (a_transitions != 0)
				AddProfileUses(rule.nextSimulationProfileID, a_transitions - 1U, a_uses);
			else
				a_uses |= { 0U, ~0U, ~0U, true };
		}
	}

	std::uint32_t ParticleRuntime::UploadBurstRequests(std::uint32_t& a_initializerMask)
	{
		a_initializerMask = 0;
		auto& requests = burstUploadScratch;
		std::uint32_t count{};
		std::uint32_t consumedProviderMask{};
		const auto generation = burstQueueGeneration.load(std::memory_order_acquire);
		for (auto& slot : burstQueue) {
			auto expected = BurstSlotState::kReady;
			if (!slot.state.compare_exchange_strong(
					expected,
					BurstSlotState::kReading,
					std::memory_order_acq_rel,
					std::memory_order_relaxed)) {
				continue;
			}
			if (slot.generation == generation && count < requests.size()) {
				requests[count++] = slot.request;
				activity.Request(slot.request.ownerFeature, UsesForTemplate(slot.request.particleTemplate));
				a_initializerMask |= InitializerMaskForTemplate(slot.request.particleTemplate);
				consumedProviderMask |=
					CollisionProvidersForTemplate(slot.request.particleTemplate);
			}
			slot.state.store(BurstSlotState::kEmpty, std::memory_order_release);
		}
		if (consumedProviderMask != 0)
			RecordCollisionProviderActivity(consumedProviderMask);
		if (count == 0)
			return 0;

		UploadDynamicBuffer(
			*burstUpload,
			requests.data(),
			count * sizeof(BurstRequestGPU),
			false);
		return count;
	}

	ParticleRuntime::EmitterUploadCounts ParticleRuntime::UploadEmitterCommands()
	{
		auto& commands = emitterCommandScratch;
		auto& activeEmitterHandles = activeEmitterScratch;
		EmitterUploadCounts result{};
		for (std::uint32_t dirtyIndex = 0; dirtyIndex < dirtyEmitterCount; ++dirtyIndex) {
			const auto emitterIndex = dirtyEmitterSlots[dirtyIndex];
			if (emitterIndex >= emitterSlots.size())
				continue;
			auto& slot = emitterSlots[emitterIndex];
			slot.queued = false;

			EmitterCommandType operation{};
			bool emitCommand = true;
			switch (slot.pending) {
			case PendingEmitterOperation::kCreate:
				operation = EmitterCommandType::kCreate;
				break;
			case PendingEmitterOperation::kUpdate:
				operation = EmitterCommandType::kUpdate;
				break;
			case PendingEmitterOperation::kDestroy:
				operation = EmitterCommandType::kDestroy;
				break;
			case PendingEmitterOperation::kCancelCreate:
			case PendingEmitterOperation::kNone:
			default:
				emitCommand = false;
				break;
			}

			if (emitCommand && result.commands < commands.size()) {
				auto& command = commands[result.commands++];
				command = {};
				command.emitter = BuildEmitterGPU(slot.desired, slot.generation);
				command.emitterIndex = emitterIndex;
				command.operation = static_cast<std::uint32_t>(operation);
			}

			const bool releaseSlot = slot.state == CPUSlotState::kPendingDestroy;
			slot.pending = PendingEmitterOperation::kNone;
			if (releaseSlot) {
				slot.desired = {};
				slot.state = CPUSlotState::kFree;
				freeEmitterSlots.push_back(emitterIndex);
			}
		}
		dirtyEmitterCount = 0;

		for (std::uint32_t emitterIndex = 0; emitterIndex < emitterSlots.size(); ++emitterIndex) {
			if (emitterSlots[emitterIndex].state == CPUSlotState::kLive) {
				const auto& desired = emitterSlots[emitterIndex].desired;
				activity.Request(desired.ownerFeature, UsesForTemplate(desired.particleTemplate));
				result.initializerMask |= InitializerMaskForTemplate(desired.particleTemplate);
				activeEmitterHandles[result.activeEmitters++] = {
					emitterIndex, emitterSlots[emitterIndex].generation
				};
			}
		}

		if (result.commands != 0) {
			UploadDynamicBuffer(
				*emitterCommandUpload,
				commands.data(),
				result.commands * sizeof(EmitterCommandGPU),
				false);
		}
		if (result.activeEmitters != 0) {
			UploadDynamicBuffer(
				*activeEmitterUpload,
				activeEmitterHandles.data(),
				result.activeEmitters * sizeof(EmitterHandle),
				false);
		}
		return result;
	}

	void ParticleRuntime::CopyBurstRequestsToUnifiedArena(std::uint32_t a_requestCount)
	{
		if (a_requestCount == 0)
			return;
		D3D11_BOX sourceBox{};
		sourceBox.right = static_cast<UINT>(a_requestCount * sizeof(BurstRequestGPU));
		sourceBox.bottom = 1;
		sourceBox.back = 1;
		globals::d3d::context->CopySubresourceRegion(
			frameRequests->resource.get(),
			0,
			0,
			0,
			0,
			burstUpload->resource.get(),
			0,
			&sourceBox);
	}

	std::uint32_t ParticleRuntime::CurrentCounterBase() const noexcept
	{
		return currentArena == 0 ? kDynamicA : kDynamicB;
	}

	std::uint32_t ParticleRuntime::OutputCounterBase() const noexcept
	{
		return currentArena == 0 ? kDynamicB : kDynamicA;
	}

	void ParticleRuntime::ResetTransientCounters(
		const FrameConstants& a_constants,
		const EmitterFrameConstants& a_emitterConstants,
		const LifecycleFrameConstants& a_lifecycleConstants)
	{
		CS_GPU_PASS("SSPP::ResetCounters");
		auto resetConstants = a_constants;
		resetConstants.pad[0] = persistentParityMask;
		frameCB->Update(resetConstants);
		emitterFrameCB->Update(a_emitterConstants);
		lifecycleFrameCB->Update(a_lifecycleConstants);
		RenderFrameConstants renderConstants{};
		renderConstants.registeredClassCount = rendererExecutionCount;
		renderFrameCB->Update(renderConstants);
		ID3D11Buffer* cb = frameCB->CB();
		ID3D11Buffer* emitterCB = emitterFrameCB->CB();
		ID3D11Buffer* lifecycleCB = lifecycleFrameCB->CB();
		ID3D11Buffer* renderCB = renderFrameCB->CB();
		ID3D11Buffer* ribbon = ribbonCB->CB();
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = simulationDispatchArgs->uav.get();
		uavs[1] = persistentDispatchArgs->uav.get();
		uavs[7] = counters->uav.get();
		globals::d3d::context->CSSetConstantBuffers(0, 1, &cb);
		globals::d3d::context->CSSetConstantBuffers(2, 1, &emitterCB);
		globals::d3d::context->CSSetConstantBuffers(3, 1, &lifecycleCB);
		globals::d3d::context->CSSetConstantBuffers(5, 1, &renderCB);
		globals::d3d::context->CSSetConstantBuffers(7, 1, &ribbon);
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		globals::d3d::context->CSSetShader(resetCountersCS.get(), nullptr, 0);
		globals::d3d::context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	}

	void ParticleRuntime::ResetDynamicOutputCounters(const FrameConstants& a_constants)
	{
		frameCB->Update(a_constants);
		ID3D11Buffer* frame = frameCB->CB();
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[7] = counters->uav.get();
		auto* context = globals::d3d::context;
		context->CSSetConstantBuffers(0, 1, &frame);
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(resetDynamicCountersCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	}

	void ParticleRuntime::ReclassifyDynamicParticles(FrameConstants& a_constants)
	{
		if (!simulationProfileReclassificationPending.exchange(
				false, std::memory_order_acq_rel))
			return;

		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* srvs[9]{};
		srvs[0] = dynamicArenas[currentArena]->srv.get();
		srvs[1] = simulationProfileBuffer->srv.get();
		srvs[2] = metadata->srv.get();
		srvs[7] = routeDescriptors->srv.get();
		srvs[8] = particleAuxiliaryState->srv.get();
		context->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = dynamicArenas[1U - currentArena]->uav.get();
		uavs[5] = routeArena->uav.get();
		uavs[6] = eventArena->uav.get();
		uavs[7] = counters->uav.get();
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
		context->CSSetConstantBuffers(3, 1, &lifecycle);
		context->CSSetShader(reclassifySimulationProfilesCS.get(), nullptr, 0);

		{
			CS_GPU_PASS("SSPP::ProfileReclassification");
			for (std::uint32_t simulationClass = 0;
				simulationClass < kSimulationClassCount;
				++simulationClass) {
				auto constants = a_constants;
				constants.dispatchClass = simulationClass;
				frameCB->Update(constants);
				ID3D11Buffer* frame = frameCB->CB();
				context->CSSetConstantBuffers(0, 1, &frame);
				context->DispatchIndirect(
					simulationDispatchArgs->resource.get(), simulationClass * 3U * sizeof(std::uint32_t));
			}

			ID3D11UnorderedAccessView* nullUAVs[8]{};
			ID3D11ShaderResourceView* nullSRVs[std::size(srvs)]{};
			context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
			context->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSRVs)), nullSRVs);

			currentArena = 1U - currentArena;
			a_constants.inputCounterBase = CurrentCounterBase();
			a_constants.outputCounterBase = OutputCounterBase();
			ResetDynamicOutputCounters(a_constants);
		}
		BuildSimulationArguments(a_constants);
	}

	void ParticleRuntime::ApplyEmitterCommands(const EmitterFrameConstants& a_constants)
	{
		if (a_constants.emitterCommandCount == 0)
			return;
		ID3D11Buffer* emitterCB = emitterFrameCB->CB();
		ID3D11ShaderResourceView* srvs[]{ emitterCommandUpload->srv.get() };
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = emitterStates->uav.get();
		uavs[7] = counters->uav.get();
		globals::d3d::context->CSSetConstantBuffers(2, 1, &emitterCB);
		globals::d3d::context->CSSetShaderResources(0, 1, srvs);
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		globals::d3d::context->CSSetShader(applyEmitterCommandsCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::EmitterCommands");
			globals::d3d::context->Dispatch(
				(a_constants.emitterCommandCount + kThreads - 1U) / kThreads, 1, 1);
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		ID3D11ShaderResourceView* nullSRVs[1]{};
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		globals::d3d::context->CSSetShaderResources(0, 1, nullSRVs);
	}

	void ParticleRuntime::BuildSimulationArguments(const FrameConstants& a_constants)
	{
		CS_GPU_PASS("SSPP::SimulationArguments");
		frameCB->Update(a_constants);
		LifecycleFrameConstants inputLifecycle{};
		inputLifecycle.eventCapacity = capacity;
		inputLifecycle.routeEpoch = routeEpoch;
		inputLifecycle.persistentDestinationParityMask = persistentParityMask;
		inputLifecycle.persistentListCount = publishedPersistentListCount;
		lifecycleFrameCB->Update(inputLifecycle);
		ID3D11Buffer* cb = frameCB->CB();
		ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = simulationDispatchArgs->uav.get();
		uavs[1] = persistentDispatchArgs->uav.get();
		uavs[7] = counters->uav.get();
		globals::d3d::context->CSSetConstantBuffers(0, 1, &cb);
		globals::d3d::context->CSSetConstantBuffers(3, 1, &lifecycle);
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		globals::d3d::context->CSSetShader(buildSimulationArgsCS.get(), nullptr, 0);
		globals::d3d::context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	}

	ParticleRuntime::CollisionFrameConstants ParticleRuntime::BuildCollisionFrameConstants() const noexcept
	{
		CollisionFrameConstants constants{};
		auto& radialDepth = RadialDepthCubemap::GetSingleton();
		auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		auto& actors = ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton();

		constants.radialOrigin = radialDepth.Origin();
		constants.radialRange = radialDepth.Range();
		constants.radialDepthAvailable = globals::state &&
		                                         radialDepth.Ready() && radialDepth.SRV() ?
		                                     1U :
		                                     0U;
		constants.solidHeightAvailable = heightField.Ready() && heightField.SRV() ? 1U : 0U;
		constants.waterHeightAvailable = heightField.WaterReady() && heightField.WaterSRV() ? 1U : 0U;
		constants.actorCount = actors.Ready() && actors.SRV() ?
		                           std::min(actors.Count(), ActorCollisionProvider::kMaximumActors) :
		                           0U;
		if (auto* player = globals::game::player) {
			const auto p = player->GetPosition();
			constants.actorCollisionSphere = float4{ p.x, p.y, p.z, globals::features::screenSpacePhysicalParticles.settings.actorCoatingRadius };
		}
		constants.solidCenter = heightField.Center();
		constants.solidHalfExtent = heightField.HalfExtent();
		constants.solidTexelSize = heightField.TexelSize();
		constants.waterCenter = heightField.WaterCenter();
		constants.waterHalfExtent = heightField.WaterHalfExtent();
		constants.waterTexelSize = heightField.WaterTexelSize();

		constants.collisionRuleCount = static_cast<std::uint32_t>(collisionRules.size());
		return constants;
	}

	void ParticleRuntime::ReorderDynamicParticles(const FrameConstants& a_constants)
	{
		const auto interval = reorderInterval.load(std::memory_order_relaxed);
		if (interval == 0 || frameCounter % interval != 0U)
			return;
		auto* context = globals::d3d::context;
		{
			CS_GPU_PASS("SSPP::SimulationReordering");
			ID3D11Buffer* camera = cameraFrameSnapshot.get();
			context->CSSetConstantBuffers(12, 1, &camera);
			ID3D11ShaderResourceView* inputs[]{ dynamicArenas[currentArena]->srv.get(), counters->srv.get(), positionAge->srv.get(), contactData->srv.get() };
			ID3D11UnorderedAccessView* scratch = reorderScratch->uav.get();
			ID3D11UnorderedAccessView* outputs[]{ scratch, dynamicArenas[currentArena]->uav.get() };
			ID3D11ShaderResourceView* nullInputs[4]{};
			ID3D11UnorderedAccessView* nullOutputs[2]{};
			constexpr UINT zero[4]{};
			for (std::uint32_t simulationClass = 0; simulationClass < kSimulationClassCount; ++simulationClass) {
				if (diagnostics.valid && diagnostics.activeBySimulationClass[simulationClass] < kReorderMinimumActiveParticles)
					continue;
				auto constants = a_constants;
				constants.dispatchClass = simulationClass;
				frameCB->Update(constants);
				ID3D11Buffer* cb = frameCB->CB();
				context->CSSetConstantBuffers(0, 1, &cb);
				context->ClearUnorderedAccessViewUint(scratch, zero);
				context->CSSetShaderResources(0, 4, inputs);
				context->CSSetUnorderedAccessViews(0, 1, &scratch, nullptr);
				context->CSSetShader(indexParticlesCS.get(), nullptr, 0);
				context->DispatchIndirect(simulationDispatchArgs->resource.get(), simulationClass * 3U * sizeof(std::uint32_t));
				context->CSSetShaderResources(0, 1, nullInputs);
				context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
				context->CSSetShader(reorderParticlesCS.get(), nullptr, 0);
				context->Dispatch((capacity + 255U) / 256U, 1, 1);
				context->CSSetUnorderedAccessViews(0, 2, nullOutputs, nullptr);
			}
			context->CSSetShaderResources(0, 4, nullInputs);
		}
	}

	void ParticleRuntime::Simulate(const FrameConstants& a_constants, const CollisionFrameConstants& collisionConstants)
	{
		auto* context = globals::d3d::context;
		auto* renderer = globals::game::renderer;
		if (!context || !renderer)
			return;
		ReorderDynamicParticles(a_constants);
		BindVisibilityInputs();
		if (SnowTransport::available())
			SnowTransport::bindWind(context);
		ScreenSpacePhysicalParticles::WindField::GetSingleton().BindSimulation(context);
		auto& radialDepth = RadialDepthCubemap::GetSingleton();
		auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		auto& actors = ScreenSpacePhysicalParticles::ActorCollisionProvider::GetSingleton();
		const auto& targets = renderer->GetRuntimeData().renderTargets;
		ID3D11ShaderResourceView* srvs[15]{
			dynamicArenas[currentArena]->srv.get(),
			simulationProfileBuffer->srv.get(),
			collisionRuleBuffer->srv.get(),
			collisionConstants.radialDepthAvailable ? radialDepth.SRV() : nullptr,
			collisionConstants.solidHeightAvailable ? heightField.SRV() : nullptr,
			collisionConstants.waterHeightAvailable ? heightField.WaterSRV() : nullptr,
			collisionConstants.actorCount > 0 ? actors.SRV() : nullptr,
			routeDescriptors->srv.get(),
			particleAuxiliaryState->srv.get(),
			appearance->srv.get(),
			collisionConstants.solidHeightAvailable ? heightField.OcclusionSRV() : nullptr,
			// Current opaque/grass depth; the post-Z copy is refreshed after this callback.
			Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV),
			Util::AsReal(targets[MASKS].SRV),
			Util::AsReal(targets[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV),
			Util::AsReal(targets[NORMALROUGHNESS].SRV)
		};
		context->CSSetShaderResources(0, static_cast<UINT>(std::size(srvs)), srvs);
		ID3D11ShaderResourceView* paintLookup[]{ ActorCoatings::GetSingleton().LookupSRV(), nullptr,
			ActorCoatings::GetSingleton().LookupBindingsSRV(), ActorCoatings::GetSingleton().MeshBindingsSRV() };
		context->CSSetShaderResources(16, 4, paintLookup);
		ID3D11UnorderedAccessView* uavs[8]{
			positionAge->uav.get(),
			velocityLifetime->uav.get(),
			dynamicArenas[1U - currentArena]->uav.get(),
			metadata->uav.get(),
			contactData->uav.get(),
			routeArena->uav.get(),
			eventArena->uav.get(),
			counters->uav.get()
		};
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(simulationCS.get(), nullptr, 0);
		ID3D11Buffer* perFrame = cameraFrameSnapshot.get();
		context->CSSetConstantBuffers(12, 1, &perFrame);
		ID3D11Buffer* collisionFrame = collisionFrameCB->CB();
		context->CSSetConstantBuffers(1, 1, &collisionFrame);
		ID3D11Buffer* lifecycleFrame = lifecycleFrameCB->CB();
		context->CSSetConstantBuffers(3, 1, &lifecycleFrame);
		for (std::uint32_t simulationClass = 0; simulationClass < kSimulationClassCount; ++simulationClass) {
			auto constants = a_constants;
			constants.dispatchClass = simulationClass;
			frameCB->Update(constants);
			ID3D11Buffer* cb = frameCB->CB();
			context->CSSetConstantBuffers(0, 1, &cb);
			{
				CS_GPU_PASS_INDEXED(simulationClass, "SSPP::Simulation::NoCollision", "SSPP::Simulation::World", "SSPP::Simulation::WorldWater", "SSPP::Simulation::WorldPlayer");
				context->DispatchIndirect(
					simulationDispatchArgs->resource.get(), simulationClass * 3U * sizeof(std::uint32_t));
			}
		}
		frameCB->Update(a_constants);
		ID3D11Buffer* ribbonConstants = ribbonCB->CB();
		context->CSSetConstantBuffers(7, 1, &ribbonConstants);
		context->CSSetShader(ribbonSimulationCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::Ribbons::Simulation");
			context->DispatchIndirect(ribbonDrawArgs->resource.get(), 16);
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		ID3D11ShaderResourceView* nullSRVs[std::size(srvs)]{};
		context->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSRVs)), nullSRVs);
		ID3D11ShaderResourceView* nullLookup[4]{};
		context->CSSetShaderResources(16, 4, nullLookup);
		ID3D11ShaderResourceView* nullForceSRVs[WindField::kCascadeCount]{};
		context->CSSetShaderResources(25, WindField::kCascadeCount, nullForceSRVs);
	}

	void ParticleRuntime::UpdatePersistentEmitters(const EmitterFrameConstants& a_emitterConstants)
	{
		if (a_emitterConstants.activeEmitterCount == 0)
			return;
		auto* context = globals::d3d::context;
		ID3D11Buffer* frame = frameCB->CB();
		ID3D11Buffer* emitterFrame = emitterFrameCB->CB();
		ID3D11ShaderResourceView* srvs[]{
			activeEmitterUpload->srv.get(), emissionProfileBuffer->srv.get()
		};
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = emitterStates->uav.get();
		uavs[1] = frameRequests->uav.get();
		uavs[7] = counters->uav.get();
		context->CSSetConstantBuffers(0, 1, &frame);
		context->CSSetConstantBuffers(2, 1, &emitterFrame);
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(updateEmittersCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::EmitterUpdate");
			context->Dispatch(
				(a_emitterConstants.activeEmitterCount + kThreads - 1U) / kThreads, 1, 1);
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		ID3D11ShaderResourceView* nullSRVs[2]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		context->CSSetShaderResources(0, 2, nullSRVs);
	}

	void ParticleRuntime::PlanAndInitialize(const EmitterFrameConstants& a_emitterConstants)
	{
		if (a_emitterConstants.cpuRequestCount == 0 && a_emitterConstants.activeEmitterCount == 0)
			return;
		auto* context = globals::d3d::context;
		ID3D11Buffer* cb = frameCB->CB();
		ID3D11Buffer* emitterFrame = emitterFrameCB->CB();
		context->CSSetConstantBuffers(0, 1, &cb);
		context->CSSetConstantBuffers(2, 1, &emitterFrame);
		ID3D11Buffer* lifecycleFrame = lifecycleFrameCB->CB();
		context->CSSetConstantBuffers(3, 1, &lifecycleFrame);

		ID3D11ShaderResourceView* planningSRVs[]{
			frameRequests->srv.get(),
			particleTemplateBuffer->srv.get(),
			simulationProfileBuffer->srv.get(),
			featureBuffer->srv.get()
		};
		context->CSSetShaderResources(0, static_cast<UINT>(std::size(planningSRVs)), planningSRVs);
		ID3D11UnorderedAccessView* planUAVs[8]{};
		planUAVs[0] = emissionDispatchArgs->uav.get();
		planUAVs[2] = emissionChunks->uav.get();
		planUAVs[7] = counters->uav.get();
		context->CSSetUnorderedAccessViews(0, 8, planUAVs, nullptr);
		{
			CS_GPU_PASS("SSPP::EmissionPlanning");
			context->CSSetShader(emissionPlanCS.get(), nullptr, 0);
			context->Dispatch(1, 1, 1);
		}
		ID3D11UnorderedAccessView* nullPlanUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullPlanUAVs, nullptr);
		ID3D11ShaderResourceView* nullPlanningSRVs[std::size(planningSRVs)]{};
		context->CSSetShaderResources(
			0, static_cast<UINT>(std::size(nullPlanningSRVs)), nullPlanningSRVs);

		auto& heightField = OrthographicHeightField::GetSingleton();
		ID3D11Buffer* collisionFrame = collisionFrameCB->CB();
		context->CSSetConstantBuffers(1, 1, &collisionFrame);
		ID3D11ShaderResourceView* emissionSRVs[8]{
			frameRequests->srv.get(),
			emissionChunks->srv.get(),
			freeIDs->srv.get(),
			particleTemplateBuffer->srv.get(),
			heightField.Ready() ? heightField.SRV() : nullptr,
			heightField.Ready() ? heightField.OcclusionSRV() : nullptr,
			heightField.WaterReady() ? heightField.WaterSRV() : nullptr,
			routeDescriptors->srv.get()
		};
		context->CSSetShaderResources(0, 8, emissionSRVs);
		auto* heightSampler = spawnHeightSampler.get();
		context->CSSetSamplers(0, 1, &heightSampler);
		ID3D11UnorderedAccessView* emissionUAVs[8]{
			positionAge->uav.get(),
			velocityLifetime->uav.get(),
			appearance->uav.get(),
			metadata->uav.get(),
			contactData->uav.get(),
			routeArena->uav.get(),
			particleAuxiliaryState->uav.get(),
			counters->uav.get()
		};
		context->CSSetUnorderedAccessViews(0, 8, emissionUAVs, nullptr);
		if (SnowTransport::available())
			SnowTransport::bind(context);
		context->CSSetShader(emissionCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::ParticleInitialization");
			context->DispatchIndirect(emissionDispatchArgs->resource.get(), 0);
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		constexpr UINT emissionViewSlots = SnowTransport::kViewSlot + SnowTransport::kViewCount;
		ID3D11ShaderResourceView* nullSRVs[emissionViewSlots]{};
		context->CSSetShaderResources(0, emissionViewSlots, nullSRVs);
	}

	void ParticleRuntime::InitializeFeatureNewborns(
		const EmitterFrameConstants& a_emitterConstants,
		const CollisionFrameConstants& collisionConstants)
	{
		if (a_emitterConstants.readyInitializerMask == 0 ||
			(a_emitterConstants.cpuRequestCount == 0 && a_emitterConstants.activeEmitterCount == 0))
			return;

		auto& radialDepth = RadialDepthCubemap::GetSingleton();
		auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
		auto* context = globals::d3d::context;
		ID3D11Buffer* perFrame = cameraFrameSnapshot.get();

		for (std::uint32_t index = 0; index < initializerExecutionCount; ++index) {
			const auto& slot = initializerExecutionPlan[index];
			const auto id = slot.id;
			if ((a_emitterConstants.readyInitializerMask & (1U << id)) == 0 ||
				!slot.initializer)
				continue;
			UnbindComputeResources();
			NewbornInitializationContext initializerContext{};
			initializerContext.context = context;
			initializerContext.frameRequests = frameRequests->srv.get();
			initializerContext.emissionChunks = emissionChunks->srv.get();
			initializerContext.freeIDs = freeIDs->srv.get();
			initializerContext.particleTemplates = particleTemplateBuffer->srv.get();
			initializerContext.radialDepth =
				collisionConstants.radialDepthAvailable ? radialDepth.SRV() : nullptr;
			initializerContext.solidHeight =
				collisionConstants.solidHeightAvailable ? heightField.SRV() : nullptr;
			initializerContext.waterHeight =
				collisionConstants.waterHeightAvailable ? heightField.WaterSRV() : nullptr;
			initializerContext.routeDescriptors = routeDescriptors->srv.get();
			initializerContext.simulationProfiles = simulationProfileBuffer->srv.get();
			initializerContext.positionAge = positionAge->uav.get();
			initializerContext.velocityLifetime = velocityLifetime->uav.get();
			initializerContext.appearance = appearance->uav.get();
			initializerContext.metadata = metadata->uav.get();
			initializerContext.contactData = contactData->uav.get();
			initializerContext.routeArena = routeArena->uav.get();
			initializerContext.auxiliaryState = particleAuxiliaryState->uav.get();
			initializerContext.counters = counters->uav.get();
			initializerContext.frameConstants = frameCB->CB();
			initializerContext.collisionConstants = collisionFrameCB->CB();
			initializerContext.emitterConstants = emitterFrameCB->CB();
			initializerContext.lifecycleConstants = lifecycleFrameCB->CB();
			initializerContext.gamePerFrameConstants = perFrame;
			initializerContext.dispatchArguments = emissionDispatchArgs->resource.get();
			{
				CS_GPU_PASS_DYNAMIC(slot.desc.profilerName);
				ID3D11Buffer* ribbonConstants = ribbonCB->CB();
				context->CSSetConstantBuffers(7, 1, &ribbonConstants);
				slot.initializer->Dispatch(initializerContext);
			}
			UnbindComputeResources();
		}
	}

	void ParticleRuntime::MaintainPersistentLists(
		const FrameConstants& a_constants,
		const LifecycleFrameConstants& a_lifecycleConstants)
	{
		auto* context = globals::d3d::context;
		ID3D11UnorderedAccessView* nullUAVs[8]{};

		const auto listCount =
			std::min(registeredPersistentListCount, publishedPersistentListCount);
		struct ExecutionSlot
		{
			IRestingParticleInputs* restingInputs{};
			std::uint32_t currentArena{};
			std::uint32_t builtinPolicy{};
			float elapsedSeconds{};
			bool registered{};
			bool rebuildThisFrame{};
			bool drainThisFrame{};
		};
		std::array<ExecutionSlot, kPersistentListCount> lists{};
		for (std::uint32_t listID = 0; listID < listCount; ++listID) {
			const auto& source = persistentLists[listID];
			lists[listID] = {
				source.restingInputs,
				source.currentArena,
				static_cast<std::uint32_t>(source.desc.builtinPolicy),
				source.elapsedSeconds,
				source.registered,
				source.rebuildThisFrame,
				source.drainThisFrame
			};
		}
		for (std::uint32_t listID = 0; listID < listCount; ++listID) {
			const auto& slot = lists[listID];
			if (!slot.registered || !slot.rebuildThisFrame)
				continue;
			CS_GPU_PASS_DYNAMIC(persistentLists[listID].profilerName);
			auto listConstants = a_lifecycleConstants;
			listConstants.maintenanceList = listID;
			listConstants.maintenancePolicy = slot.drainThisFrame ? 3U :
			                                                        slot.builtinPolicy;
			listConstants.maintenanceElapsed = slot.elapsedSeconds;
			lifecycleFrameCB->Update(listConstants);
			ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
			context->CSSetConstantBuffers(3, 1, &lifecycle);

			ID3D11ShaderResourceView* srvs[10]{};
			srvs[0] = persistentArenas[slot.currentArena]->srv.get();
			srvs[1] = metadata->srv.get();
			srvs[2] = simulationProfileBuffer->srv.get();
			srvs[3] = appearance->srv.get();
			const bool restingPolicy = !slot.drainThisFrame &&
			                           slot.builtinPolicy == static_cast<std::uint32_t>(BuiltinMaintenancePolicy::kResting);
			const auto ripples = restingPolicy ? GetWaterRipples() : WaterRippleInputs{};
			if (restingPolicy) {
				srvs[4] = OrthographicHeightField::GetSingleton().WaterSRV();
				if (globals::features::unifiedWater.loaded)
					srvs[5] = globals::features::unifiedWater.GetFlowmapSRV();
				srvs[6] = ripples.view;
				srvs[8] = RadialDepthCubemap::GetSingleton().SRV();
			}
			srvs[7] = routeDescriptors->srv.get();
			context->CSSetShaderResources(0, 10, srvs);
			ID3D11UnorderedAccessView* maintenanceUAVs[8]{};
			maintenanceUAVs[0] = positionAge->uav.get();
			maintenanceUAVs[1] = velocityLifetime->uav.get();
			const auto destinationArena =
				(persistentDestinationParityMask >> listID) & 1U;
			maintenanceUAVs[2] = persistentArenas[destinationArena]->uav.get();
			maintenanceUAVs[3] = particleAuxiliaryState->uav.get();
			maintenanceUAVs[4] = contactData->uav.get();
			maintenanceUAVs[5] = routeArena->uav.get();
			maintenanceUAVs[7] = counters->uav.get();
			context->CSSetUnorderedAccessViews(0, 8, maintenanceUAVs, nullptr);
			frameCB->Update(a_constants);
			ID3D11Buffer* frame = frameCB->CB();
			context->CSSetConstantBuffers(0, 1, &frame);
			if (restingPolicy) {
				if (!restingCB)
					restingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<RestingInputs>(), "SSPP::RestingInputs");
				RestingInputs resting{};
				resting.rippleMapping = ripples.mapping;
				if (slot.restingInputs)
					slot.restingInputs->UpdateRestingInputs(resting);
				const auto collision = BuildCollisionFrameConstants();
				resting.waterAvailable = collision.waterHeightAvailable;
				resting.waterMapping = float4{ collision.waterCenter.x, collision.waterCenter.y, collision.waterHalfExtent, collision.waterTexelSize };
				if (globals::features::unifiedWater.loaded)
					globals::features::unifiedWater.GetFlowmapMapping(resting.flowMapping.x, resting.flowMapping.y, resting.flowMapping.z, resting.flowMapping.w);
				restingCB->Update(resting);
				ID3D11Buffer* restingConstants = restingCB->CB();
				context->CSSetConstantBuffers(4, 1, &restingConstants);
				ID3D11Buffer* collisionFrame = collisionFrameCB->CB();
				context->CSSetConstantBuffers(1, 1, &collisionFrame);
				auto* sampler = rippleSampler.get();
				context->CSSetSamplers(1, 1, &sampler);
			}
			context->CSSetShader(builtinMaintenanceCS.get(), nullptr, 0);
			BindVisibilityInputs();
			ScreenSpacePhysicalParticles::WindField::GetSingleton().BindSimulation(context);
			context->DispatchIndirect(
				persistentDispatchArgs->resource.get(), (kPersistentListCount + listID) * 3U * sizeof(std::uint32_t));
			context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
			ID3D11ShaderResourceView* nullSRVs[10]{};
			context->CSSetShaderResources(0, 10, nullSRVs);
		}
		lifecycleFrameCB->Update(a_lifecycleConstants);
	}

	void ParticleRuntime::BuildRouteArguments()
	{
		CS_GPU_PASS("SSPP::RouteArguments");
		ID3D11Buffer* frame = frameCB->CB();
		ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = routeDispatchArgs->uav.get();
		uavs[1] = eventDispatchArgs->uav.get();
		uavs[7] = counters->uav.get();
		auto* context = globals::d3d::context;
		context->CSSetConstantBuffers(0, 1, &frame);
		context->CSSetConstantBuffers(3, 1, &lifecycle);
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(buildRouteArgsCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	}

	void ParticleRuntime::TransitionRoutes(const LifecycleFrameConstants& a_lifecycleConstants)
	{
		auto* context = globals::d3d::context;
		BindVisibilityInputs();
		ID3D11ShaderResourceView* srvs[]{
			nullptr, metadata->srv.get(), routeDescriptors->srv.get(),
			positionAge->srv.get(), appearance->srv.get()
		};
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = dynamicArenas[1U - currentArena]->uav.get();
		uavs[1] = persistentArenas[0]->uav.get();
		uavs[2] = persistentArenas[1]->uav.get();
		uavs[3] = particleAuxiliaryState->uav.get();
		uavs[4] = routeArena->uav.get();
		uavs[7] = counters->uav.get();
		context->CSSetShaderResources(0, 5, srvs);
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(transitionCS.get(), nullptr, 0);
		ID3D11Buffer* frame = frameCB->CB();
		context->CSSetConstantBuffers(0, 1, &frame);
		{
			CS_GPU_PASS("SSPP::TransitionRouting");
			const auto dispatchRoute = [&](std::uint32_t route) {
				auto lifecycleConstants = a_lifecycleConstants;
				lifecycleConstants.dispatchRoute = route;
				lifecycleFrameCB->Update(lifecycleConstants);
				ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
				context->CSSetConstantBuffers(3, 1, &lifecycle);
				context->CSSetShader(
					route == kFreeReturnRoute ? freeClaimCS.get() : transitionCS.get(),
					nullptr,
					0);
				context->DispatchIndirect(
					routeDispatchArgs->resource.get(), route * 3U * sizeof(std::uint32_t));
			};
			dispatchRoute(kQuarantineRoute);
			dispatchRoute(kFreeReturnRoute);
			for (std::uint32_t list = 0; list < a_lifecycleConstants.persistentListCount; ++list)
				dispatchRoute(kPersistentRouteBase + list);
			for (std::uint32_t simulationClass = 0; simulationClass < kSimulationClassCount; ++simulationClass)
				dispatchRoute(kDynamicRouteBase + simulationClass);
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		ID3D11ShaderResourceView* nullSRVs[5]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		context->CSSetShaderResources(0, 5, nullSRVs);
		persistentParityMask = persistentDestinationParityMask;
		for (std::uint32_t listID = 0; listID < publishedPersistentListCount; ++listID) {
			auto& slot = persistentLists[listID];
			if (slot.rebuildThisFrame)
				slot.currentArena = (persistentParityMask >> listID) & 1U;
			slot.elapsedSeconds = slot.rebuildThisFrame ? 0.0F : slot.elapsedSeconds;
			slot.drainThisFrame = false;
			slot.rebuildThisFrame = false;
		}
	}

	void ParticleRuntime::ConsumeEvents(
		const LifecycleFrameConstants& a_lifecycleConstants)
	{
		auto* context = globals::d3d::context;
		ID3D11UnorderedAccessView* nullUAVs[8]{};

		const auto consumerCount = registeredEventRouteCount;
		struct ExecutionSlot
		{
			IGPUEventConsumer* consumer{};
			bool registered{};
			bool countOnly{};
		};
		std::array<ExecutionSlot, kEventRouteCount> consumers{};
		for (std::uint32_t route = 0; route < consumerCount; ++route) {
			const auto& source = eventConsumers[route];
			consumers[route] = {
				source.consumer,
				source.registered && EventRouteActive(route),
				source.desc.countOnly
			};
		}
		for (std::uint32_t route = 0; route < consumerCount; ++route) {
			const auto& slot = consumers[route];
			if (!slot.registered)
				continue;
			auto routeConstants = a_lifecycleConstants;
			routeConstants.dispatchRoute = route;
			lifecycleFrameCB->Update(routeConstants);
			ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
			if (slot.consumer && slot.consumer->IsReady()) {
				UnbindComputeResources();
				GPUEventConsumerContext consumerContext{};
				consumerContext.events = eventArena->srv.get();
				consumerContext.counters = counters->uav.get();
				consumerContext.dispatchArguments = eventDispatchArgs->resource.get();
				consumerContext.lifecycleConstants = lifecycle;
				{
					CS_GPU_PASS("SSPP::EventConsumer");
					slot.consumer->Consume(consumerContext);
				}
				UnbindComputeResources();
			} else if (slot.countOnly) {
				ID3D11ShaderResourceView* srvs[]{ eventArena->srv.get() };
				ID3D11UnorderedAccessView* uavs[8]{};
				uavs[7] = counters->uav.get();
				context->CSSetConstantBuffers(3, 1, &lifecycle);
				context->CSSetShaderResources(0, 1, srvs);
				context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
				context->CSSetShader(countEventConsumerCS.get(), nullptr, 0);
				CS_GPU_PASS("SSPP::EventCounting");
				context->DispatchIndirect(eventDispatchArgs->resource.get(), 0);
				ID3D11ShaderResourceView* nullSRVs[1]{};
				context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
				context->CSSetShaderResources(0, 1, nullSRVs);
			}
		}
	}

	void ParticleRuntime::MergeFreeReturns(const LifecycleFrameConstants& a_lifecycleConstants)
	{
		auto* context = globals::d3d::context;
		lifecycleFrameCB->Update(a_lifecycleConstants);
		ID3D11Buffer* frame = frameCB->CB();
		ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
		context->CSSetConstantBuffers(0, 1, &frame);
		context->CSSetConstantBuffers(3, 1, &lifecycle);
		ID3D11ShaderResourceView* srvs[]{ routeArena->srv.get(), routeDescriptors->srv.get() };
		context->CSSetShaderResources(0, 2, srvs);
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = freeIDs->uav.get();
		uavs[1] = metadata->uav.get();
		uavs[2] = particleAuxiliaryState->uav.get();
		uavs[7] = counters->uav.get();
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(freeMergeCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::FreeReturnMerge");
			context->DispatchIndirect(
				routeDispatchArgs->resource.get(), kFreeReturnRoute * 3U * sizeof(std::uint32_t));
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		ID3D11ShaderResourceView* nullSRVs[2]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		context->CSSetShaderResources(0, 2, nullSRVs);
	}

	void ParticleRuntime::BindVisibilityInputs()
	{
		auto* context = globals::d3d::context;
		ID3D11Buffer* render = renderFrameCB->CB();
		ID3D11Buffer* camera = cameraFrameSnapshot.get();
		ID3D11ShaderResourceView* classes = renderClassBuffer->srv.get();
		context->CSSetConstantBuffers(5, 1, &render);
		context->CSSetConstantBuffers(12, 1, &camera);
		context->CSSetShaderResources(15, 1, &classes);
	}

	void ParticleRuntime::ClassifyUnmaintained(const FrameConstants& a_constants)
	{
		auto* context = globals::d3d::context;
		BindVisibilityInputs();
		auto classifyConstants = a_constants;
		LifecycleFrameConstants lifecycleConstants{};
		lifecycleConstants.persistentListCount = publishedPersistentListCount;
		ID3D11ShaderResourceView* classifySRVs[]{
			nullptr,
			positionAge->srv.get(),
			appearance->srv.get(),
			metadata->srv.get(),
			particleAuxiliaryState->srv.get()
		};
		ID3D11UnorderedAccessView* classifyUAVs[8]{};
		classifyUAVs[7] = counters->uav.get();
		context->CSSetUnorderedAccessViews(0, 8, classifyUAVs, nullptr);
		context->CSSetShader(classifyPersistentCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("SSPP::RestingVisibility");
			for (std::uint32_t listID = 0; listID < publishedPersistentListCount; ++listID) {
				if (!persistentLists[listID].registered || !persistentLists[listID].occupied || persistentLists[listID].rebuildThisFrame)
					continue;
				const auto parity = persistentLists[listID].currentArena;
				classifyConstants.inputCounterBase = parity != 0 ? kPersistentB : kPersistentA;
				frameCB->Update(classifyConstants);
				ID3D11Buffer* cb = frameCB->CB();
				context->CSSetConstantBuffers(0, 1, &cb);
				lifecycleConstants.maintenanceList = listID;
				lifecycleFrameCB->Update(lifecycleConstants);
				ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
				context->CSSetConstantBuffers(3, 1, &lifecycle);
				classifySRVs[0] = persistentArenas[parity]->srv.get();
				context->CSSetShaderResources(0, 5, classifySRVs);
				context->DispatchIndirect(
					persistentDispatchArgs->resource.get(), listID * 3U * sizeof(std::uint32_t));
			}
		}
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		ID3D11ShaderResourceView* nullSRVs[5]{};
		context->CSSetShaderResources(0, 5, nullSRVs);
	}

	void ParticleRuntime::PrepareRibbons()
	{
		CS_GPU_PASS("SSPP::Ribbons::Prepare");
		auto* context = globals::d3d::context;
		UnbindComputeResources();
		ID3D11Buffer* cb = ribbonCB->CB();
		context->CSSetConstantBuffers(7, 1, &cb);
		BindVisibilityInputs();
		ID3D11ShaderResourceView* srvs[]{ positionAge->srv.get(), appearance->srv.get(), metadata->srv.get(), contactData->srv.get() };
		context->CSSetShaderResources(0, 4, srvs);
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[7] = counters->uav.get();
		context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		context->CSSetShader(ribbonPrepareCS.get(), nullptr, 0);
		context->Dispatch(kRibbonCount, 1, 1);
		UnbindComputeResources();
	}

	void ParticleRuntime::BuildRenderArguments(const FrameConstants& a_constants)
	{
		CS_GPU_PASS("SSPP::FrameArguments");
		frameCB->Update(a_constants);
		LifecycleFrameConstants lifecycleConstants{};
		lifecycleConstants.eventCapacity = capacity;
		lifecycleConstants.routeEpoch = routeEpoch;
		lifecycleConstants.persistentDestinationParityMask = persistentParityMask;
		lifecycleConstants.persistentListCount = publishedPersistentListCount;
		lifecycleFrameCB->Update(lifecycleConstants);
		ID3D11Buffer* cb = frameCB->CB();
		ID3D11Buffer* renderCB = renderFrameCB->CB();
		ID3D11Buffer* lifecycle = lifecycleFrameCB->CB();
		ID3D11Buffer* ribbon = ribbonCB->CB();
		ID3D11UnorderedAccessView* uavs[8]{};
		uavs[0] = renderDrawArgs->uav.get();
		uavs[1] = renderPreparationArgs->uav.get();
		uavs[2] = routeDispatchArgs->uav.get();
		uavs[3] = ribbonDrawArgs->uav.get();
		uavs[7] = counters->uav.get();
		globals::d3d::context->CSSetConstantBuffers(0, 1, &cb);
		globals::d3d::context->CSSetConstantBuffers(3, 1, &lifecycle);
		globals::d3d::context->CSSetConstantBuffers(5, 1, &renderCB);
		globals::d3d::context->CSSetConstantBuffers(7, 1, &ribbon);
		ID3D11ShaderResourceView* renderClassSRV = renderClassBuffer->srv.get();
		globals::d3d::context->CSSetShaderResources(0, 1, &renderClassSRV);
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
		globals::d3d::context->CSSetShader(buildRenderArgsCS.get(), nullptr, 0);
		globals::d3d::context->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		ID3D11ShaderResourceView* nullSRV{};
		globals::d3d::context->CSSetShaderResources(0, 1, &nullSRV);
	}

	double ParticleRuntime::UpdateIdle(float a_deltaTime, bool a_demand)
	{
		// Only RunFrame finishes these, so each one must keep it running.
		const bool busy = a_demand || !ready || resetPending.load(std::memory_order_acquire) ||
		                  rendererSetupPending.load(std::memory_order_acquire) ||
		                  initializerSetupPending.load(std::memory_order_acquire) ||
		                  pendingFeatureDrainCount != 0 || freeEmitterSlots.size() != emitterSlots.size() ||
		                  std::ranges::any_of(burstQueue, [](const auto& slot) {
							  return slot.state.load(std::memory_order_acquire) != BurstSlotState::kEmpty;
						  });
		return idleTracker.Advance(CollisionProviderActivityEpoch(), busy, ClampFrameDelta(a_deltaTime));
	}

	bool ParticleRuntime::AnyEventRouteActive() const noexcept
	{
		for (EventRouteID id = 0; id < registeredEventRouteCount; ++id)
			if (EventRouteActive(id))
				return true;
		return false;
	}

	bool ParticleRuntime::EventRouteActive(EventRouteID a_id) const noexcept
	{
		if (a_id >= registeredEventRouteCount)
			return false;
		const auto* consumer = eventConsumers[a_id].consumer;
		return activity.EmptySeconds(&ParticleUses::eventRoutes, a_id) <= (consumer ? consumer->LingerSeconds() : 0.0F);
	}

	void ParticleRuntime::RefreshActiveRenderers()
	{
		for (std::uint32_t index = 0; index < rendererExecutionCount; ++index) {
			auto& slot = rendererExecutionPlan[index];
			slot.enabled = slot.enabled &&
			               (activity.EmptySeconds(&ParticleUses::renderClasses, slot.renderClass) <= 0.0 || slot.renderer->HasIdleWork());
			if (slot.enabled)
				activeStages |= StageBit(slot.desc.stage) | (slot.desc.additionalStage ? StageBit(*slot.desc.additionalStage) : 0U);
		}
	}

	void ParticleRuntime::SkipFrame(float a_deltaTime) noexcept
	{
		activeStages = 0;
		postCompositePending = false;
		postWorldPending = false;
		// Resource leases expire on simulation time.
		simulatedSeconds += ClampFrameDelta(a_deltaTime);
	}

	bool ParticleRuntime::RunFrame(float a_deltaTime)
	{
		activeStages = 0;
		postCompositePending = false;
		postWorldPending = false;
		if (!ready) {
			if (!CoreResourcesReady())
				return false;
			EnsureShaders();
			ready = ShadersReady();
			if (!ready)
				return false;
		}
		if (resetPending.exchange(false, std::memory_order_acq_rel))
			InitializePool();
		auto* cameraSource = *globals::game::perFrame;
		if (!cameraSource)
			return false;
		FrameConstants constants{};
		EmitterFrameConstants emitterConstants{};
		LifecycleFrameConstants lifecycleConstants{};
		CollisionFrameConstants collisionConstants{};
		{
			CS_GPU_PASS("SSPP::RuntimePreparation");
			if (!cameraFrameSnapshot) {
				D3D11_BUFFER_DESC desc{};
				cameraSource->GetDesc(&desc);
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.CPUAccessFlags = 0;
				DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, cameraFrameSnapshot.put()));
				Util::SetResourceName(cameraFrameSnapshot.get(), "SSPP::CameraFrameSnapshot");
			}
			globals::d3d::context->CopyResource(cameraFrameSnapshot.get(), cameraSource);
			std::memcpy(classifiedViewProjection.data(),
				&globals::game::frameBufferCached.GetCameraViewProj(), sizeof(classifiedViewProjection));
			SetupRegisteredInitializers();
			RefreshInitializerExecutionPlan();
			SetupRegisteredRenderers();
			RefreshRenderClassConfiguration();
			UploadDirtyConfiguration();
			UploadRouteDescriptors();
			submittedActivityEpoch = CollisionProviderActivityEpoch();
			std::uint32_t requestedInitializers{};
			const auto requestCount = UploadBurstRequests(requestedInitializers);
			const auto emitterUploads = UploadEmitterCommands();
			requestedInitializers |= emitterUploads.initializerMask;
			CopyBurstRequestsToUnifiedArena(requestCount);
			constants.capacity = capacity;
			constants.listSegmentCapacity = capacity;
			constants.inputCounterBase = CurrentCounterBase();
			constants.outputCounterBase = OutputCounterBase();
			constants.simulationProfileCount = static_cast<std::uint32_t>(simulationProfiles.size());
			constants.particleTemplateCount = static_cast<std::uint32_t>(particleTemplates.size());
			constants.renderClassCount = rendererExecutionCount;
			constants.pad[1] = SnowTransport::available() ? kCounterCount + capacity * kRenderClassCount + kRibbonWords : 0u;
			constants.registeredFeatureCount =
				registeredFeatureCount.load(std::memory_order_acquire);
			constants.deltaTime = ClampFrameDelta(a_deltaTime);
			emitterConstants.activeEmitterCount = emitterUploads.activeEmitters;
			emitterConstants.cpuRequestCount = requestCount;
			emitterConstants.emitterCommandCount = emitterUploads.commands;
			emitterConstants.emissionProfileCount = static_cast<std::uint32_t>(emissionProfiles.size());
			emitterConstants.deltaTime = constants.deltaTime;
			activity.Advance(constants.deltaTime);
			RefreshActiveRenderers();
			if (const auto* player = globals::game::player) {
				const auto position = player->GetPosition();
				if (Util::IsFinite(position)) {
					emitterConstants.playerPosition = Util::ToFloat3(position);
					const auto distance = globals::features::screenSpacePhysicalParticles.settings.maximumEmitterDistanceMeters * Util::Units::METERS_TO_GAME_UNIT;
					emitterConstants.maximumEmitterDistanceSquared = distance * distance;
				}
			}
			emitterConstants.planningFeature = constants.registeredFeatureCount == 0 ?
			                                       0U :
			                                       static_cast<std::uint32_t>(
													   frameCounter % constants.registeredFeatureCount);
			for (std::uint32_t index = 0; index < initializerExecutionCount; ++index) {
				const auto& initializer = initializerExecutionPlan[index];
				// Run initializers even with zero GPU grants because native imports release resource leases there.
				if ((requestedInitializers & (1U << initializer.id)) != 0 &&
					initializer.initializer && initializer.initializer->IsReady())
					emitterConstants.readyInitializerMask |= 1U << initializer.id;
			}
			routeEpoch += 1U;
			if (routeEpoch == 0)
				routeEpoch = 1U;
			lifecycleConstants.eventCapacity = capacity;
			lifecycleConstants.routeEpoch = routeEpoch;
			lifecycleConstants.persistentDestinationParityMask = persistentParityMask;
			if (pendingFeatureDrainCount != 0) {
				lifecycleConstants.retiringOwnerFeature = pendingFeatureDrains.front();
				std::move(
					pendingFeatureDrains.begin() + 1,
					pendingFeatureDrains.begin() + pendingFeatureDrainCount,
					pendingFeatureDrains.begin());
				--pendingFeatureDrainCount;
				for (auto& list : persistentLists) {
					if (!list.registered ||
						list.desc.ownerFeature != lifecycleConstants.retiringOwnerFeature)
						continue;
					list.drainRequested = true;
				}
			}
			lifecycleConstants.persistentListCount = publishedPersistentListCount;
			for (std::uint32_t listID = 0; listID < publishedPersistentListCount; ++listID) {
				auto& list = persistentLists[listID];
				list.elapsedSeconds += constants.deltaTime;
				const auto interval = std::max(list.desc.maintenanceIntervalSeconds, 0.0F);
				const bool drainRequested = list.drainRequested;
				list.drainRequested = false;
				list.occupied = activity.EmptySeconds(&ParticleUses::persistentLists, listID) <= 0.0;
				const bool cadenceDue = constants.deltaTime > 0.0F && list.occupied &&
				                        (interval <= 0.0F || list.elapsedSeconds >= interval);
				const bool due = drainRequested || cadenceDue;
				list.rebuildThisFrame = due;
				list.drainThisFrame = drainRequested;
				if (!due)
					continue;
				if (list.registered)
					constants.persistentRebuildMask |= 1U << listID;
				const auto destination = 1U - list.currentArena;
				if (destination != 0)
					lifecycleConstants.persistentDestinationParityMask |= 1U << listID;
				else
					lifecycleConstants.persistentDestinationParityMask &= ~(1U << listID);
			}
			persistentDestinationParityMask = lifecycleConstants.persistentDestinationParityMask;
			collisionConstants = BuildCollisionFrameConstants();
			collisionFrameCB->Update(collisionConstants);
		}
		ResetTransientCounters(constants, emitterConstants, lifecycleConstants);
		ApplyEmitterCommands(emitterConstants);
		ReclassifyDynamicParticles(constants);
		ClassifyUnmaintained(constants);
		MaintainPersistentLists(constants, lifecycleConstants);
		Simulate(constants, collisionConstants);
		UpdatePersistentEmitters(emitterConstants);
		PlanAndInitialize(emitterConstants);
		InitializeFeatureNewborns(emitterConstants, collisionConstants);
		BuildRouteArguments();
		TransitionRoutes(lifecycleConstants);
		ConsumeEvents(lifecycleConstants);
		PrepareRibbons();
		BuildRenderArguments(constants);
		MergeFreeReturns(lifecycleConstants);
		UnbindComputeResources();
		postCompositePending = true;
		postWorldPending = true;
		currentArena = 1U - currentArena;
		++frameCounter;
		simulatedSeconds += constants.deltaTime;
		QueueDiagnosticsReadback();
		return true;
	}

	void ParticleRuntime::DrawPreDecals()
	{
		PrepareAndDrawRenderers(ParticleRenderStage::kPreDecal);
	}

	void ParticleRuntime::DrawDeferred()
	{
		PrepareAndDrawRenderers(ParticleRenderStage::kDeferred);
	}

	void ParticleRuntime::DrawPostComposite()
	{
		if (std::exchange(postCompositePending, false) && !resetPending.load(std::memory_order_acquire))
			PrepareAndDrawRenderers(ParticleRenderStage::kPostComposite);
	}

	void ParticleRuntime::DrawPostWorld()
	{
		if (!std::exchange(postWorldPending, false) || resetPending.load(std::memory_order_acquire))
			return;
		if (!lateCameraChangeLogged && std::memcmp(classifiedViewProjection.data(),
										   &globals::game::frameBufferCached.GetCameraViewProj(), sizeof(classifiedViewProjection)) != 0) {
			logger::info("[SSPP] Late camera matrix changed after classification; transparent particles use the captured main-view constants");
			lateCameraChangeLogged = true;
		}
		PrepareAndDrawRenderers(ParticleRenderStage::kPostWorld);
	}

	void ParticleRuntime::PrepareAndDrawRenderers(ParticleRenderStage a_stage)
	{
		if (!ready || !renderDrawArgs || !renderPreparationArgs || !renderIndexSRV || (activeStages & StageBit(a_stage)) == 0)
			return;
		auto* context = globals::d3d::context;
		ID3D11Buffer* perFrame = cameraFrameSnapshot.get();
		ParticleRenderContext renderContext{
			context,
			positionAge->srv.get(),
			velocityLifetime->srv.get(),
			appearance->srv.get(),
			metadata->srv.get(),
			contactData->srv.get(),
			renderIndexSRV.get(),
			counters->srv.get(),
			frameCB->CB(),
			perFrame,
			renderPreparationArgs->resource.get(),
			renderDrawArgs->resource.get(),
			0,
			capacity,
			0,
			0,
			0
		};
		renderContext.auxiliaryState = particleAuxiliaryState->srv.get();
		renderContext.ribbonData = ribbonDataSRV.get();
		renderContext.ribbonConstants = ribbonCB->CB();
		renderContext.ribbonDrawArguments = ribbonDrawArgs->resource.get();
		renderContext.sceneGammaTarget = globals::state && (globals::state->permutationData.ExtraShaderDescriptor &
															   static_cast<std::uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget)) != 0;

		for (std::uint32_t index = 0; index < rendererExecutionCount; ++index) {
			const auto& invocation = rendererExecutionPlan[index];
			if (invocation.desc.stage != a_stage || !invocation.enabled || invocation.desc.preparationThreads == 0)
				continue;
			{
				CS_GPU_PASS_DYNAMIC(invocation.desc.preparationProfilerName);
				ID3D11ShaderResourceView* srvs[]{
					renderContext.positionAge,
					renderContext.velocityLifetime,
					renderContext.appearance,
					renderContext.metadata,
					renderContext.contactData,
					renderContext.visibleParticleIDs,
					renderContext.counters
				};
				context->CSSetShaderResources(0, 7, srvs);
				context->CSSetConstantBuffers(0, 1, &renderContext.frameConstants);
				context->CSSetConstantBuffers(12, 1, &renderContext.gamePerFrameConstants);
				renderContext.renderClass = invocation.renderClass;
				renderContext.visibleSegmentBase = invocation.renderClass * capacity;
				renderContext.preparationArgumentOffset =
					invocation.renderClass * 3U * sizeof(std::uint32_t);
				renderContext.drawArgumentOffset =
					invocation.renderClass * sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS);
				invocation.renderer->Prepare(renderContext);
			}
			UnbindComputeResources();
		}

		renderContext.stage = a_stage;
		for (std::uint32_t index = 0; index < rendererExecutionCount; ++index) {
			const auto& invocation = rendererExecutionPlan[index];
			if ((invocation.desc.stage != a_stage && invocation.desc.additionalStage != a_stage) || !invocation.enabled)
				continue;
			{
				CS_GPU_PASS_DYNAMIC(invocation.desc.drawProfilerName);
				ID3D11ShaderResourceView* srvs[]{
					renderContext.positionAge,
					renderContext.velocityLifetime,
					renderContext.appearance,
					renderContext.metadata,
					renderContext.contactData,
					renderContext.visibleParticleIDs
				};
				context->VSSetShaderResources(0, 6, srvs);
				context->VSSetConstantBuffers(12, 1, &renderContext.gamePerFrameConstants);
				renderContext.renderClass = invocation.renderClass;
				renderContext.visibleSegmentBase = invocation.renderClass * capacity;
				renderContext.preparationArgumentOffset =
					invocation.renderClass * 3U * sizeof(std::uint32_t);
				renderContext.drawArgumentOffset =
					invocation.renderClass * sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS);
				if (stereoConstants) {
					ID3D11Buffer* stereo = stereoConstants->CB();
					renderContext.stereoConstants = stereo;
					context->VSSetConstantBuffers(13, 1, &stereo);
					context->PSSetConstantBuffers(13, 1, &stereo);
				}
				invocation.renderer->Draw(renderContext);
			}
			ID3D11ShaderResourceView* nullSRVs[6]{};
			context->VSSetShaderResources(0, 6, nullSRVs);
		}
	}

	void ParticleRuntime::DrawBuiltinDebug(const ParticleRenderContext& a_context)
	{
		auto* renderer = globals::game::renderer;
		if (!renderer || !globals::deferred || !globals::state || !a_context.context)
			return;
		const auto mainTarget = globals::deferred->forwardRenderTargets[0];
		auto& main = renderer->GetRuntimeData().renderTargets[mainTarget];
		auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		ID3D11RenderTargetView* rtv = Util::AsReal(main.RTV);
		ID3D11DepthStencilView* dsv = Util::AsReal(depth.readOnlyViews[0] ? depth.readOnlyViews[0] : depth.views[0]);
		if (!rtv)
			return;

		auto* context = a_context.context;
		context->OMSetRenderTargets(1, &rtv, dsv);
		auto resolution = globals::state->screenSize;
		resolution = Util::ConvertToDynamic(resolution, true);
		const D3D11_VIEWPORT viewport{ 0.0F, 0.0F, resolution.x, resolution.y, 0.0F, 1.0F };
		context->RSSetViewports(1, &viewport);
		context->RSSetState(debugRasterizerState.get());
		context->OMSetBlendState(debugBlendState.get(), nullptr, 0xFFFFFFFFU);
		context->OMSetDepthStencilState(debugDepthState.get(), 0);
		ID3D11Buffer* nullVB{};
		UINT stride{};
		UINT offset{};
		context->IASetInputLayout(nullptr);
		context->IASetVertexBuffers(0, 1, &nullVB, &stride, &offset);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		context->VSSetShader(debugVS.get(), nullptr, 0);
		context->PSSetShader(debugPS.get(), nullptr, 0);
		a_context.DrawInstancedIndirect();
	}

	void ParticleRuntime::QueueDiagnosticsReadback()
	{
		CS_GPU_PASS("SSPP::DiagnosticsReadback");
		if (!counters)
			return;

		diagnosticsReadback.Poll(globals::d3d::context, [this](const auto& a_slot, auto a_mapped) {
			ReadDiagnostics(a_mapped[0], a_slot.meta);
		});

		if (frameCounter % kReadbackCadence != 0)
			return;

		auto* slot = diagnosticsReadback.Acquire();
		if (!slot)
			return;

		const D3D11_BOX counterBytes{ 0, 0, 0, sizeof(std::uint32_t) * kCounterCount, 1, 1 };
		globals::d3d::context->CopySubresourceRegion(
			slot->resources[0].get(), 0, 0, 0, 0, counters->resource.get(), 0, &counterBytes);
		const auto ribbonByteBase = (kCounterCount + capacity * kRenderClassCount) * 4u;
		const D3D11_BOX ribbonBytes{ ribbonByteBase, 0, 0, ribbonByteBase + kRibbonCount * 16u, 1, 1 };
		globals::d3d::context->CopySubresourceRegion(slot->resources[0].get(), 0,
			kCounterCount * 4u, 0, 0, counters->resource.get(), 0, &ribbonBytes);
		slot->meta.arena = currentArena;
		slot->meta.persistentParity = persistentParityMask;
		slot->meta.renderClassCount = rendererExecutionCount;
		slot->meta.featureCount =
			registeredFeatureCount.load(std::memory_order_acquire);
		slot->meta.frame = frameCounter;
		slot->meta.rejectedCPUCommands = rejectedCPUCommands.load(std::memory_order_relaxed);
		slot->meta.rejectedCPUParticles = rejectedCPUParticles.load(std::memory_order_relaxed);
		slot->meta.rejectedEmitterCommands =
			rejectedEmitterCommands.load(std::memory_order_relaxed);
		slot->meta.rejectedEmitterHandles =
			rejectedEmitterHandles.load(std::memory_order_relaxed);
		slot->meta.activityEpoch = submittedActivityEpoch;
		slot->meta.featureEpochs = activity.Epochs();
		for (FeatureID feature = 0; feature < kMaxParticleFeatures; ++feature) {
			slot->meta.rejectedCPURequestedByFeature[feature] =
				rejectedCPURequestedByFeature[feature].load(std::memory_order_relaxed);
			slot->meta.rejectedCPUDroppedByFeature[feature] =
				rejectedCPUDroppedByFeature[feature].load(std::memory_order_relaxed);
		}
		diagnosticsReadback.Submit(*slot, frameCounter);
	}

	void ParticleRuntime::ReadDiagnostics(const D3D11_MAPPED_SUBRESOURCE& a_mapped, const DiagnosticsReadbackMeta& a_meta)
	{
		const auto* values = static_cast<const std::uint32_t*>(a_mapped.pData);
		DiagnosticsSnapshot snapshot{};
		snapshot.sampledFrame = a_meta.frame;
		snapshot.capacity = capacity;
		snapshot.freeCount = values[kFreeTop];
		snapshot.allocatedCount = values[kAllocated];
		for (std::uint32_t i = 0; i < kRibbonCount; ++i) {
			const auto alive = values[kCounterCount + i * 4];
			const auto links = alive & (alive >> 1u) & ~values[kCounterCount + i * 4 + 1];
			snapshot.ribbonParticles += std::popcount(alive);
			snapshot.ribbonBlocks += alive != 0;
			snapshot.ribbonLinks += std::popcount(links);
			snapshot.ribbonSingletons += std::popcount(alive & ~(links | (links << 1u)));
		}
		snapshot.highWaterMark = values[kHighWater];
		const auto dynamicBase = a_meta.arena == 0 ? kDynamicA : kDynamicB;
		for (std::uint32_t index = 0; index < kSimulationClassCount; ++index) {
			snapshot.activeBySimulationClass[index] = values[dynamicBase + index];
			snapshot.dynamicCount += snapshot.activeBySimulationClass[index];
		}
		for (std::uint32_t index = 0; index < kPersistentListCount; ++index) {
			const auto counterBase = ((a_meta.persistentParity >> index) & 1U) != 0 ?
			                             kPersistentB :
			                             kPersistentA;
			snapshot.activeByPersistentList[index] = values[counterBase + index];
			snapshot.persistentCount += snapshot.activeByPersistentList[index];
			snapshot.persistentTransitions[index] = values[kPersistentTransitions + index];
		}
		for (std::uint32_t index = 0; index < kSimulationClassCount; ++index)
			snapshot.dynamicTransitions[index] = values[kDynamicTransitions + index];
		for (std::uint32_t index = 0; index < kRenderClassCount; ++index) {
			snapshot.visibleByRenderClass[index] = values[kRender + index];
			snapshot.visibleCount += snapshot.visibleByRenderClass[index];
		}
		snapshot.registeredFeatures =
			std::min(a_meta.featureCount, kMaxParticleFeatures);
		for (FeatureID feature = 0; feature < snapshot.registeredFeatures; ++feature) {
			snapshot.liveByFeature[feature] = values[kFeatureLive + feature];
			snapshot.requestedByFeature[feature] = values[kFeatureRequested + feature] +
			                                       a_meta.rejectedCPURequestedByFeature[feature];
			snapshot.grantedByFeature[feature] = values[kFeatureGranted + feature];
			snapshot.droppedByFeature[feature] = values[kFeatureDropped + feature] +
			                                     a_meta.rejectedCPUDroppedByFeature[feature];
			snapshot.budgetClampedByFeature[feature] =
				values[kFeatureBudgetClamped + feature];
		}
		snapshot.registeredRenderClasses = a_meta.renderClassCount;
		snapshot.culledCount = values[kFrameCulled];
		snapshot.renderCandidates = values[kRenderCandidates];
		snapshot.frustumCulled = values[kRenderFrustumCulled];
		snapshot.distanceCulled = values[kRenderDistanceCulled];
		snapshot.disabledOrMissingRenderers = values[kRenderDisabledOrMissing];
		snapshot.invalidRenderClasses = values[kRenderInvalidClass];
		snapshot.renderStaleReferences = values[kRenderStaleReferences];
		snapshot.renderBinOverflows = values[kRenderBinOverflows];
		snapshot.burstRequests = values[kBurstRequests] + a_meta.rejectedCPUCommands;
		snapshot.requestedParticles = values[kRequestedParticles] + a_meta.rejectedCPUParticles;
		snapshot.grantedParticles = values[kGrantedParticles];
		snapshot.droppedParticles = values[kDroppedParticles] + a_meta.rejectedCPUParticles;
		snapshot.recycledParticles = values[kRecycledParticles];
		snapshot.invalidProfiles = values[kInvalidProfiles];
		snapshot.listOverflows = values[kListOverflows];
		snapshot.eventOverflows = values[kEventOverflows];
		for (std::uint32_t index = 0; index < std::size(snapshot.collisionQueries); ++index) {
			snapshot.collisionQueries[index] = values[kCollisionQueries + index];
			snapshot.collisionHits[index] = values[kCollisionHits + index];
		}
		for (std::uint32_t index = 0; index < std::size(snapshot.collisionResponses); ++index)
			snapshot.collisionResponses[index] = values[kCollisionResponses + index];
		snapshot.invalidCollisionRules = values[kInvalidCollisionRules];
		snapshot.activeEmitters = values[kFrameActiveEmitterCount];
		snapshot.emitterCreatesApplied = values[kEmitterCreatesApplied];
		snapshot.emitterUpdatesApplied = values[kEmitterUpdatesApplied];
		snapshot.emitterDestroysApplied = values[kEmitterDestroysApplied];
		snapshot.persistentRequests = values[kPersistentRequests];
		snapshot.persistentParticlesRequested = values[kPersistentParticlesRequested];
		snapshot.persistentParticlesGranted = values[kPersistentParticlesGranted];
		snapshot.persistentParticlesDropped = values[kPersistentParticlesDropped];
		snapshot.invalidEmitterCommands = values[kInvalidEmitterCommands];
		snapshot.requestArenaOverflows = values[kRequestArenaOverflows];
		snapshot.emissionChunkOverflows = values[kEmissionChunkOverflows];
		snapshot.staleReferences = values[kStaleReferences];
		snapshot.duplicateRoutes = values[kDuplicateRoutes];
		snapshot.invalidDestinations = values[kInvalidDestinations];
		snapshot.quarantinedParticles = values[kQuarantinedParticles];
		snapshot.freeReturns = values[kFreeReturns];
		snapshot.maintenanceRuns = values[kMaintenanceRuns];
		for (std::uint32_t index = 0; index < kEventRouteCount; ++index) {
			snapshot.eventsProducedByRoute[index] = values[kEventsProducedByRoute + index];
			snapshot.eventsConsumedByRoute[index] = values[kEventsConsumedByRoute + index];
			snapshot.eventsProduced += snapshot.eventsProducedByRoute[index];
			snapshot.eventsConsumed += snapshot.eventsConsumedByRoute[index];
		}
		snapshot.rejectedEmitterCommands = a_meta.rejectedEmitterCommands;
		snapshot.rejectedEmitterHandles = a_meta.rejectedEmitterHandles;
		snapshot.valid = true;
		if (!diagnostics.valid || snapshot.sampledFrame > diagnostics.sampledFrame) {
			diagnostics = snapshot;
			const bool unlistedLiveParticles = snapshot.allocatedCount > snapshot.dynamicCount + snapshot.persistentCount;
			std::uint32_t requiredProviders{};
			for (std::uint32_t simulationClass = 0;
				simulationClass < kSimulationClassCount;
				++simulationClass) {
				if (snapshot.activeBySimulationClass[simulationClass] != 0 || unlistedLiveParticles) {
					requiredProviders |= simulationClassCollisionProviderMasks[simulationClass].load(
						std::memory_order_acquire);
				}
			}
			for (PersistentListID id = 0; id < publishedPersistentListCount; ++id) {
				if (snapshot.activeByPersistentList[id] != 0) {
					requiredProviders |=
						persistentListCollisionProviderMasks[id].load(std::memory_order_acquire);
				}
			}
			for (const auto& providerMask : liveEmitterCollisionProviderMasks)
				requiredProviders |= providerMask.load(std::memory_order_acquire);
			const auto sampledEpoch = static_cast<std::uint32_t>(a_meta.activityEpoch);
			ReconcileCollisionProviders(sampledEpoch, requiredProviders);
			idleTracker.Observe(sampledEpoch, snapshot.allocatedCount == 0 && snapshot.ribbonParticles == 0);
			activity.Observe(a_meta.featureEpochs, snapshot.liveByFeature);
		}
	}

	void ParticleRuntime::UnbindComputeResources() const
	{
		ID3D11ShaderResourceView* nullSRVs[21]{};
		ID3D11UnorderedAccessView* nullUAVs[8]{};
		globals::d3d::context->CSSetShaderResources(0, 21, nullSRVs);
		globals::d3d::context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
		globals::d3d::context->CSSetShader(nullptr, nullptr, 0);
	}

}
