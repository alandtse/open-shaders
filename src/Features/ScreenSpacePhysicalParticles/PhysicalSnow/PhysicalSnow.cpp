#include "PhysicalSnow.h"
#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/WindField.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneShadowBindings.h"
#include "Features/SnowCover.h"
#include "Features/SnowTransport.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpacePhysicalParticles/ParticlePointLights.h"
#include "Features/ScreenSpacePhysicalParticles/PhysicalSnow/SnowfallRate.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/DevBenchArgs.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/WorldCamera.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr float kLaunchAngleDegrees = 7.0F;
	constexpr float kSectorMarginRadians = 0.52F;
	constexpr float kSectorBackground = 0.25F;
	constexpr float kPlayerMarginMeters = 3.0F;
	constexpr float kMinimumInnerMeters = 4.0F;
	constexpr float kSectorUpdateRadians = 0.035F;
	constexpr float kSectorFractionUpdateThreshold = 0.02F;
	constexpr float kSteepAngleThreshold = 0.5F;
	constexpr float kSteepAngleSpan = 0.4F;
	constexpr float kFallbackHalfFovRadians = 0.8F;
	constexpr float kMaximumCameraDeltaSeconds = 0.1F;
	constexpr float kCullRadiusScale = 8.0F;
	constexpr std::uint32_t kFlakeVerticesPerInstance = 6U;
	constexpr std::uint32_t kTerminalPoolCount = 2U;
	constexpr float kCollisionSurfaceOffsetUnits = 0.10F;
	constexpr float kCollisionSeparationOffsetUnits = 0.05F;
	constexpr std::uint32_t kEmitterSeed = 0x5A0F411U;
	constexpr std::uint32_t kEmitterPriority = 50U;
	constexpr std::uint32_t kDiagnosticBurstCount = 256U;
	constexpr std::uint32_t kDiagnosticBurstPriority = 100U;
	constexpr float kDiagnosticBurstHeightUnits = 50.0F;
	constexpr float kDiagnosticBurstHalfExtentUnits = 30.0F;
	constexpr float kDiagnosticBurstSpeed = 35.0F;
	constexpr float kDiagnosticBurstLifetimeSeconds = 8.0F;
	constexpr float kDiagnosticBurstRadius = 3.0F;
}

class PhysicalSnow::Renderer final : public ScreenSpacePhysicalParticles::Core::IParticleRenderer
{
public:
	explicit Renderer(PhysicalSnow& a_owner) noexcept :
		owner(a_owner) {}

	void SetupResources() override
	{
		// The runtime is shared, so an exception here would take blood and leaves down with the snow.
		try {
			owner.SetupGraphicsResources();
		} catch (const std::exception& error) {
			owner.setupFailed = true;
			logger::error("[PhysicalSnow] Renderer setup failed: {}", error.what());
		}
	}
	void Reset() override { owner.ResetClientState(); }
	void ClearShaderCache() override
	{
		owner.ClearShaderCache();
	}
	[[nodiscard]] bool IsReady() const noexcept override { return owner.RendererReady(); }
	void Prepare(const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context) override
	{
		owner.PreparePointLights(a_context);
	}
	void Draw(const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context) override
	{
		owner.DrawParticles(a_context);
	}
	[[nodiscard]] bool HasIdleWork() const override
	{
		return ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().EventRouteActive(owner.terminalRoute.index) || SnowTransport::needed();
	}

private:
	PhysicalSnow& owner;
};

PhysicalSnow::PhysicalSnow() = default;
PhysicalSnow::~PhysicalSnow() = default;

std::pair<std::string, std::vector<std::string>> PhysicalSnow::GetFeatureSummary()
{
	return {
		T("feature.physical_snow.description", "Replaces weather snowfall with colliding GPU flakes that follow the weather."),
		{ T("feature.physical_snow.key_feature_1", "View-weighted emission around the camera and player"),
			T("feature.physical_snow.key_feature_2", "Normal-aware solid bounce and fade"),
			T("feature.physical_snow.key_feature_3", "Water-surface melting without CPU readback") }
	};
}

void PhysicalSnow::SetupResources()
{
	setupFailed = false;
	if (!globals::features::screenSpacePhysicalParticles.loaded) {
		loaded = false;
		failedLoadedMessage = T("feature.physical_snow.physical_particles_required", "Physical Snow requires Physical Particles");
		logger::error("[PhysicalSnow] Physical Particles is not loaded");
		return;
	}
	try {
		SetupRuntime();
		EnsureShaders();
		ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().AddObserver(this);
		ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().SetChannelProvider(
			ScreenSpacePhysicalParticles::CoatingChannel::kSnow, this);
	} catch (const std::exception& error) {
		setupFailed = true;
		logger::error("[PhysicalSnow] Setup failed: {}", error.what());
	}
}

ScreenSpacePhysicalParticles::CoatingChannelState PhysicalSnow::CoatingState() const noexcept
{
	return {
		.enabled = loaded && settings.enabled,
		.lifetime = activeSettings.actorMeltDuration,
		.skinMeltwaterDuration = activeSettings.skinMeltwaterDuration,
		.depositScale = activeSettings.actorSnowSize,
		.roughness = activeSettings.roughness,
		.brightness = activeSettings.coatingBrightness,
	};
}

void PhysicalSnow::SetupRuntime()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	if (!renderer)
		renderer = std::make_unique<Renderer>(*this);
	if (!terminalStorage)
		terminalStorage = std::make_unique<TerminalStorage>(*this);

	ownerFeature = runtime.RegisterFeature("PhysicalSnow");
	if (ownerFeature == kInvalidRoute)
		return;

	EventConsumerDesc terminalDesc{};
	terminalDesc.name = "PhysicalSnow.Terminal";
	terminalDesc.ownerFeature = ownerFeature;
	terminalRoute = runtime.RegisterGPUEventConsumer(terminalDesc, terminalStorage.get());

	RenderClassDesc renderDesc{};
	renderDesc.name = "Physical Snow";
	renderDesc.drawOrder = 320U;
	renderDesc.stage = ParticleRenderStage::kPostWorld;
	renderDesc.enabled = settings.enabled;
	renderDesc.vertexCountPerInstance = kFlakeVerticesPerInstance;
	renderDesc.flatDraw = true;
	renderDesc.cullRadiusScale = kCullRadiusScale;
	renderDesc.cullingFlags = static_cast<std::uint32_t>(RenderCullFlags::kFrustum);
	renderDesc.preparationThreads = ScreenSpacePhysicalParticles::ParticlePointLights::kThreadGroupSize;
	renderDesc.preparationProfilerName = "PhysicalSnow::PointLights";
	renderDesc.drawProfilerName = "PhysicalSnow::ParticleRender";
	renderClass = runtime.RegisterRenderer("PhysicalSnow.Flake", renderDesc, renderer.get());

	ConfigureRuntime();
	if (SnowTransport::available())
		SnowTransport::setup(renderClass);
	SetupGraphicsResources();
	logger::debug(
		"[PhysicalSnow] SSPP adapter registered: owner={:08X}, flight={}, terminalRoute={}, template={}, renderClass={}",
		ownerFeature,
		flightProfile,
		terminalRoute.index,
		particleTemplate,
		renderClass);
}

void PhysicalSnow::ConfigureRuntime()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	configured = false;
	if (ownerFeature == kInvalidRoute || !terminalRoute.Valid() ||
		renderClass == kInvalidRoute) {
		return;
	}

	auto& runtime = ParticleRuntime::GetSingleton();

	SimulationProfileGPU simulation{};
	simulation.fallSpeed = activeSettings.fallSpeedMeters * Util::Units::METERS_TO_GAME_UNIT;
	simulation.windInfluence = activeSettings.windInfluence;
	simulation.flutterStrength = activeSettings.flutterStrength;
	simulation.flutterFrequency = activeSettings.flutterFrequency;
	simulation.aerodynamicVariation = activeSettings.aerodynamicVariation;
	static_cast<void>(runtime.SetFeatureLiveParticleBudget(ownerFeature, settings.maximumParticles));
	simulation.surfaceOffset = kCollisionSurfaceOffsetUnits;
	simulation.collisionMask = static_cast<std::uint32_t>(CollisionChannel::kWorldSolid) |
	                           static_cast<std::uint32_t>(CollisionChannel::kWater) | static_cast<std::uint32_t>(CollisionChannel::kPlayer) |
	                           static_cast<std::uint32_t>(CollisionChannel::kVegetation);
	simulation.queryPolicy =
		static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kOverheadHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kWaterHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kActorCapsules);
	simulation.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorldWater);
	flightProfile = runtime.RegisterSimulationProfile("PhysicalSnow.Flight", simulation);
	if (flightProfile == kInvalidRoute)
		return;

	CollisionRuleGPU solidRule{};
	solidRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	solidRule.eventRoute = terminalRoute.index;
	solidRule.collisionRadiusScale = 0.0F;
	solidRule.separationOffset = kCollisionSeparationOffsetUnits;
	runtime.SetCollisionRule(flightProfile, CollisionChannel::kWorldSolid, solidRule);

	CollisionRuleGPU waterRule{};
	waterRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	waterRule.eventRoute = terminalRoute.index;
	waterRule.restitutionOverride = 0.0F;
	waterRule.frictionOverride = 1.0F;
	waterRule.collisionRadiusScale = 0.0F;
	waterRule.separationOffset = kCollisionSeparationOffsetUnits;
	runtime.SetCollisionRule(flightProfile, CollisionChannel::kWater, waterRule);
	CollisionRuleGPU actorRule{};
	actorRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	actorRule.eventRoute = ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().Register().index;
	actorRule.eventPayloadID = 1;
	actorRule.flags = static_cast<std::uint32_t>(CollisionRuleFlags::kBounceUnpaintable);
	actorRule.restitutionOverride = 0.3F;
	actorRule.frictionOverride = 0.15F;
	runtime.SetCollisionRule(flightProfile, CollisionChannel::kPlayer, actorRule);

	ParticleTemplateGPU particle{};
	particle.simulationProfile = flightProfile;
	particle.renderClass = renderClass;
	particle.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kDynamic);
	particle.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);
	particleTemplate = runtime.RegisterParticleTemplate("PhysicalSnow.Flake", particle);
	if (particleTemplate == kInvalidRoute)
		return;

	const auto fallSpeed = activeSettings.fallSpeedMeters * Util::Units::METERS_TO_GAME_UNIT;
	const auto minimumSize = std::min(activeSettings.minimumSize, activeSettings.maximumSize);
	const auto maximumSize = std::max(activeSettings.minimumSize, activeSettings.maximumSize);
	EmissionProfileGPU emission{};
	emission.initialSpeed = {
		{ fallSpeed, fallSpeed }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F
	};
	emission.horizontalAngleDegrees = {
		{ -kLaunchAngleDegrees, kLaunchAngleDegrees },
		static_cast<std::uint32_t>(DistributionType::kNormal),
		1.0F
	};
	emission.verticalAngleDegrees = emission.horizontalAngleDegrees;
	emission.lifetime = {
		{ activeSettings.lifetime, activeSettings.lifetime },
		static_cast<std::uint32_t>(DistributionType::kConstant),
		1.0F
	};
	emission.radius = {
		{ minimumSize, maximumSize }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F
	};
	emission.opacity = {
		{ 1.0F, 1.0F }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F
	};
	emission.spawnShape = static_cast<std::uint32_t>(EmitterShape::kViewSector);
	emission.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);
	emission.trajectoryPolicy = static_cast<std::uint32_t>(
		EmissionTrajectoryPolicy::kBoundedIndependent);
	emissionProfile = runtime.RegisterEmissionProfile("PhysicalSnow.Fall", emission);
	if (emissionProfile == kInvalidRoute)
		return;

	configured = true;
	emitterDirty = true;
}

void PhysicalSnow::SetupGraphicsResources()
{
	auto* device = globals::d3d::device;
	if (!device || !globals::d3d::context)
		return;
	if (!renderCB) {
		renderCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<RenderCB>(), "PhysicalSnow::RenderCB");
	}
	if (!flakeTextureSRV) {
		const auto result = Util::LoadTextureFromFile(
			device, L"Data\\Shaders\\PhysicalSnow\\fxsnowsoftsub.dds",
			flakeTexture.put(), flakeTextureSRV.put());
		if (FAILED(result)) {
			logger::error("[PhysicalSnow] Failed to load fxsnowsoftsub.dds ({:#010x})", static_cast<std::uint32_t>(result));
			DX::ThrowIfFailed(result);
		}
		Util::SetResourceName(flakeTexture.get(), "PhysicalSnow::FlakeAtlas");
	}
	if (!flakeSampler || !lightingSampler) {
		D3D11_SAMPLER_DESC desc{};
		desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		desc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&desc, lightingSampler.put()));
		Util::SetResourceName(lightingSampler.get(), "PhysicalSnow::LightingSampler");
		// Each 32-pixel atlas cell retains one independent BC block at mip three.
		desc.MaxLOD = 3.0F;
		DX::ThrowIfFailed(device->CreateSamplerState(&desc, flakeSampler.put()));
		Util::SetResourceName(flakeSampler.get(), "PhysicalSnow::FlakeSampler");
	}
	if (!blendState) {
		D3D11_BLEND_DESC desc{};
		desc.RenderTarget[0].BlendEnable = true;
		desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(device->CreateBlendState(&desc, blendState.put()));
		Util::SetResourceName(blendState.get(), "PhysicalSnow::BlendState");
	}
	if (!depthState) {
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = true;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&desc, depthState.put()));
		Util::SetResourceName(depthState.get(), "PhysicalSnow::DepthState");
	}
	if (!rasterizerState) {
		D3D11_RASTERIZER_DESC desc{};
		desc.FillMode = D3D11_FILL_SOLID;
		desc.CullMode = D3D11_CULL_NONE;
		desc.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&desc, rasterizerState.put()));
		Util::SetResourceName(rasterizerState.get(), "PhysicalSnow::RasterizerState");
	}
	if (terminalStorage)
		static_cast<void>(terminalStorage->EnsureResources());
}

void PhysicalSnow::EnsureShaders()
{
	shaders.Update([this](Util::AsyncShaderSet& a_set) {
		if (terminalStorage)
			terminalStorage->QueueShaders(a_set);
		a_set.Add<ID3D11VertexShader>(terminalVertexShader, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowShared.hlsl", { { "VSHADER", "" }, { "TERMINAL_SNOW", "" } }, "VSMain");
		a_set.Add<ID3D11VertexShader>(vertexShader, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowShared.hlsl", { { "VSHADER", "" } }, "VSMain");
		Util::AsyncShaderSet::Defines defines{ { "PSHADER", "" } };
		if (globals::features::ibl.loaded)
			defines.emplace_back("IBL", "");
		if (globals::features::skylighting.loaded)
			defines.emplace_back("SKYLIGHTING", "");
		if (globals::features::exponentialHeightFog.loaded)
			defines.emplace_back("EXP_HEIGHT_FOG", "");
		if (globals::features::physicalSky.loaded)
			defines.emplace_back("PHYSICAL_SKY", "");
		if (globals::features::volumetricShadows.loaded)
			defines.emplace_back("VOLUMETRIC_SHADOWS", "");
		if (globals::features::terrainShadows.loaded)
			defines.emplace_back("TERRAIN_SHADOWS", "");
		if (globals::features::cloudShadows.loaded)
			defines.emplace_back("CLOUD_SHADOWS", "");
		a_set.Add<ID3D11PixelShader>(pixelShader, L"Data\\Shaders\\PhysicalSnow\\PhysicalSnowShared.hlsl", std::move(defines), "PSMain");
	});
}

bool PhysicalSnow::RendererReady() const noexcept
{
	if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !settings.enabled)
		return false;
	return renderCB && vertexShader && terminalVertexShader && pixelShader && blendState && depthState &&
	       rasterizerState && flakeTextureSRV && flakeSampler && lightingSampler;
}

void PhysicalSnow::DrawParticles(
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context)
{
	if (!RendererReady() || !a_context.context)
		return;
	auto* gameRenderer = globals::game::renderer;
	if (!gameRenderer || !globals::deferred || !globals::game::graphicsState)
		return;
	const auto mainTarget = globals::deferred->forwardRenderTargets[0];
	auto& main = gameRenderer->GetRuntimeData().renderTargets[mainTarget];
	auto& depth = gameRenderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	ID3D11RenderTargetView* target = Util::AsReal(main.RTV);
	ID3D11DepthStencilView* depthView =
		Util::AsReal(depth.readOnlyViews[0] ? depth.readOnlyViews[0] : depth.views[0]);
	if (!target)
		return;

	auto* context = a_context.context;
	context->OMSetRenderTargets(1, &target, depthView);
	auto resolution = globals::state->screenSize;
	resolution = Util::ConvertToDynamic(resolution, true);
	const D3D11_VIEWPORT viewport{
		0.0F, 0.0F, resolution.x, resolution.y, 0.0F, 1.0F
	};
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterizerState.get());
	context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFFU);
	context->OMSetDepthStencilState(depthState.get(), 0U);
	ID3D11Buffer* nullVertexBuffer{};
	UINT stride{};
	UINT offset{};
	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(0, 1, &nullVertexBuffer, &stride, &offset);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	RenderCB constants{};
	constants.currentTime = globals::state->timer;
	constants.visibleSegmentBase = a_context.visibleSegmentBase;
	constants.particleCapacity = a_context.particleCapacity;
	constants.meltExpansion = activeSettings.meltExpansion;
	constants.stretch = activeSettings.stretch;
	constants.opacity = activeSettings.opacity;
	constants.roughness = activeSettings.roughness;
	constants.transmission = activeSettings.transmission;
	constants.brightness = activeSettings.brightness;
	constants.density = activeSettings.coverage;
	constants.sparkle = activeSettings.sparkle;
	constants.cameraDelta = globals::game::ui->GameIsPaused() ? 0.0F : std::clamp(*globals::game::deltaTime, 0.0F, kMaximumCameraDeltaSeconds);
	constants.sceneGammaTarget = a_context.sceneGammaTarget;
	constants.viewportHeight = resolution.y;
	SnowTransport::renderParams(constants.pad0, activeSettings.minimumSize, activeSettings.maximumSize);
	renderCB->Update(constants);
	ID3D11Buffer* constantBuffer = renderCB->CB();
	context->VSSetConstantBuffers(0, 1, &constantBuffer);
	context->PSSetConstantBuffers(0, 1, &constantBuffer);
	context->PSSetConstantBuffers(12, 1, &a_context.gamePerFrameConstants);
	ID3D11Buffer* lightingBuffers[]{
		globals::state->sharedDataCB ? globals::state->sharedDataCB->CB() : nullptr,
		globals::state->featureDataCB ? globals::state->featureDataCB->CB() : nullptr
	};
	context->PSSetConstantBuffers(5, 2, lightingBuffers);
	ID3D11ShaderResourceView* flake = flakeTextureSRV.get();
	context->PSSetShaderResources(0, 1, &flake);
	ID3D11SamplerState* samplers[]{ lightingSampler.get(), flakeSampler.get() };
	context->PSSetSamplers(0, 2, samplers);
	if (globals::features::ibl.loaded)
		globals::features::ibl.BindDynamicTextures(context);
	if (globals::features::skylighting.loaded)
		globals::features::skylighting.BindProbeResources(context);
	ScreenSpacePhysicalParticles::BindSceneShadowResources(context);
	auto& pointLights = ScreenSpacePhysicalParticles::ParticlePointLights::GetSingleton();
	ID3D11ShaderResourceView* lightView = pointLights.VisibleSRV();
	context->VSSetShaderResources(8, 1, &lightView);
	context->VSSetShader(vertexShader.get(), nullptr, 0);
	context->PSSetShader(pixelShader.get(), nullptr, 0);
	a_context.DrawInstancedIndirect();
	if (terminalStorage && terminalStorage->IsReady()) {
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		context->VSSetShader(terminalVertexShader.get(), nullptr, 0);
		for (std::uint32_t kind = 0; kind < kTerminalPoolCount; ++kind) {
			lightView = pointLights.SettledSRV(kind);
			context->VSSetShaderResources(8, 1, &lightView);
			constants.waterPass = kind;
			renderCB->Update(constants);
			terminalStorage->Draw(context, kind);
		}
	}
	lightView = nullptr;
	context->VSSetShaderResources(8, 1, &lightView);
	ID3D11ShaderResourceView* nullTexture{};
	context->PSSetShaderResources(0, 1, &nullTexture);
	// Still inside the isolated SSPP post-world pass, with read-only depth and alpha blending.
	if (SnowTransport::available())
		SnowTransport::surveyDraw(context, a_context.gamePerFrameConstants, resolution.x, resolution.y);
}

void PhysicalSnow::PreparePointLights(
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context)
{
	if (!RendererReady())
		return;
	auto& pointLights = ScreenSpacePhysicalParticles::ParticlePointLights::GetSingleton();
	pointLights.DispatchVisible(a_context, false);
	if (!terminalStorage || !terminalStorage->IsReady())
		return;
	for (std::uint32_t kind = 0; kind < kTerminalPoolCount; ++kind) {
		const auto pool = terminalStorage->CurrentPool(kind);
		pointLights.DispatchSettled(a_context, pool.records, pool.arguments, pool.capacity, kind);
	}
}

void PhysicalSnow::ResetClientState() noexcept
{
	suppressNativeSnow.store(false, std::memory_order_release);
	if (terminalStorage)
		terminalStorage->Reset();
	emitter = {};
	configured = false;
	emitterDirty = true;
	emitterCenterInitialized = false;
	lastWorldspaceKey = 0U;
}

void PhysicalSnow::StopSnowfall(bool a_drainParticles) noexcept
{
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	if (emitter.Valid())
		static_cast<void>(runtime.DestroyEmitter(emitter));
	emitter = {};
	emitterCenterInitialized = false;
	emitterDirty = true;
	if (a_drainParticles && ownerFeature != ScreenSpacePhysicalParticles::Core::kInvalidRoute)
		static_cast<void>(runtime.RequestFeatureDrain(ownerFeature));
	if (a_drainParticles && terminalStorage)
		terminalStorage->Reset();
}

float PhysicalSnow::SnowfallRate() const noexcept
{
	return ScreenSpacePhysicalParticles::SnowfallRate(activeSettings.emissionDensity, settings.spawnRadiusMeters,
		settings.spawnHeightMeters, viewSector.y, viewSector.z, viewSector.w);
}

void PhysicalSnow::UpdateEmitter()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!settings.enabled || !configured || particleTemplate == kInvalidRoute ||
		emissionProfile == kInvalidRoute) {
		return;
	}
	if (!terminalStorage || !terminalStorage->EnsureResources()) {
		StopSnowfall(false);
		return;
	}
	const auto* player = globals::game::player;
	if (!player)
		return;
	const auto position = player->GetPosition();
	if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
		return;

	// The cached PerFrame data may belong to a shadow or cubemap camera at this point in the frame.
	Util::WorldCameraData worldCamera{};
	const bool hasWorldCamera = Util::GetWorldCameraData(worldCamera);
	const auto& cameraPosition = worldCamera.eyes[0].posAdjust;
	const bool cameraValid = hasWorldCamera && std::isfinite(cameraPosition.x) && std::isfinite(cameraPosition.y);
	const float2 camera = cameraValid ? float2{ cameraPosition.x, cameraPosition.y } : float2{ position.x, position.y };
	const auto radius = settings.spawnRadiusMeters * Util::Units::METERS_TO_GAME_UNIT;
	const float3 targetCenter{
		camera.x,
		camera.y,
		position.z + settings.spawnHeightMeters * Util::Units::METERS_TO_GAME_UNIT
	};

	const auto& viewProjection = worldCamera.eyes[0].viewProj;
	const float3 depthAxis{ viewProjection._41, viewProjection._42, viewProjection._43 };
	const float depthScale = depthAxis.Length();
	const bool perspective = cameraValid && depthScale > Util::kDivisionEpsilon && std::isfinite(depthScale);
	const float3 forward = perspective ? depthAxis / depthScale : float3{};
	const float horizontal = std::hypot(forward.x, forward.y);
	const float xScale = perspective ? float3{ viewProjection._11, viewProjection._12, viewProjection._13 }.Length() / depthScale : 0.0F;
	const float halfFov = xScale > 0.0F && std::isfinite(xScale) ? std::atan(1.0F / xScale) : kFallbackHalfFovRadians;
	const float steep = std::clamp((std::abs(forward.z) - kSteepAngleThreshold) / kSteepAngleSpan, 0.0F, 1.0F);
	const float playerDistance = std::hypot(position.x - camera.x, position.y - camera.y);
	float4 sector{
		std::isfinite(horizontal) && horizontal > Util::kMinimumHorizontalComponent ? std::atan2(forward.y, forward.x) : viewSector.x,
		std::lerp(std::min(halfFov + kSectorMarginRadians, RE::NI_PI), RE::NI_PI, steep),
		std::min(std::max(playerDistance + kPlayerMarginMeters * Util::Units::METERS_TO_GAME_UNIT, kMinimumInnerMeters * Util::Units::METERS_TO_GAME_UNIT) / radius, 1.0F),
		kSectorBackground
	};
	if (!std::isfinite(sector.y) || !std::isfinite(sector.z))
		sector = float4{ 0.0F, RE::NI_PI, 1.0F, 1.0F };
	const float yawChange = std::abs(std::remainder(sector.x - viewSector.x, 2.0F * RE::NI_PI));
	const bool turned = yawChange > kSectorUpdateRadians || std::abs(sector.y - viewSector.y) > kSectorUpdateRadians ||
	                    std::abs(sector.z - viewSector.z) > kSectorFractionUpdateThreshold;
	const bool moved = !emitterCenterInitialized ||
	                   targetCenter.x != emitterCenter.x || targetCenter.y != emitterCenter.y ||
	                   targetCenter.z != emitterCenter.z;
	if (emitter.Valid() && !emitterDirty && !moved && !turned)
		return;
	if (turned)
		viewSector = sector;

	EmitterDesc desc{};
	desc.origin = targetCenter;
	desc.forward = float3{ 0.0F, 0.0F, -1.0F };
	desc.right = float3{ 1.0F, 0.0F, 0.0F };
	desc.vertical = float3{ 0.0F, 1.0F, 0.0F };
	desc.seed = kEmitterSeed;
	desc.particleTemplate = particleTemplate;
	desc.emissionProfile = emissionProfile;
	desc.boundsMin = float3{
		targetCenter.x - radius,
		targetCenter.y - radius,
		position.z
	};
	desc.boundsMax = float3{
		targetCenter.x + radius,
		targetCenter.y + radius,
		targetCenter.z
	};
	desc.shapeParameters = viewSector;
	desc.particlesPerSecond = SnowfallRate();
	desc.priority = kEmitterPriority;
	desc.ownerFeature = ownerFeature;
	desc.flags = static_cast<std::uint32_t>(EmitterFlags::kEnabled);

	auto& runtime = ParticleRuntime::GetSingleton();
	if (emitter.Valid() && !runtime.UpdateEmitter(emitter, desc))
		emitter = {};
	if (!emitter.Valid())
		emitter = runtime.CreateEmitter(desc);
	if (!emitter.Valid())
		return;
	emitterCenter = targetCenter;
	emitterCenterInitialized = true;
	emitterDirty = false;
}

void PhysicalSnow::EarlyPrepass()
{
	SnowTransport::configure(settings.accumulation);
	SnowTransport::renderer(false);
	suppressNativeSnow.store(false, std::memory_order_release);
	if (setupFailed)
		return;
	if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !settings.enabled) {
		if (configured || emitter.Valid()) {
			StopSnowfall(true);
			configured = false;
		}
		return;
	}
	if (resetPending.exchange(false, std::memory_order_acq_rel)) {
		SnowTransport::resetElevated();
		StopSnowfall(true);
		configured = false;
	}
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	if (!runtime.Ready())
		return;
	static_cast<void>(runtime.SetRendererEnabled(renderClass, settings.enabled));
	EnsureShaders();
	try {
		if (!RendererReady())
			SetupGraphicsResources();
		UpdateWeather();
		if (!configured)
			ConfigureRuntime();
	} catch (const std::exception& error) {
		setupFailed = true;
		logger::error("[PhysicalSnow] Setup failed: {}", error.what());
		return;
	}

	auto* player = globals::game::player;
	const auto* cell = player ? player->GetParentCell() : nullptr;
	if (!player || !cell) {
		if (emitter.Valid())
			StopSnowfall(true);
		return;
	}
	SnowTransport::setSnowing(weatherSnowy);
	SnowTransport::renderer(configured && RendererReady() && !cell->IsInteriorCell());
	std::optional<RE::NiPoint3> burstOrigin;
	bool burstRequested = false;
	if (configured && RendererReady() && terminalStorage && terminalStorage->IsReady()) {
		std::lock_guard lock(diagnosticMutex);
		burstRequested = diagnosticBurst.exchange(false);
		if (burstRequested)
			burstOrigin = diagnosticOrigin;
	}
	if (burstRequested) {
		using namespace ScreenSpacePhysicalParticles::Core;
		BurstRequestGPU request{};
		const auto position = burstOrigin.value_or(player->GetPosition() + RE::NiPoint3{ 0, 0, player->GetHeight() + kDiagnosticBurstHeightUnits });
		request.origin = float3{ position.x, position.y, position.z };
		request.forward = float3{ 0, 0, -1 };
		request.right = float3{ 1, 0, 0 };
		request.vertical = float3{ 0, 1, 0 };
		request.count = kDiagnosticBurstCount;
		request.particleTemplate = particleTemplate;
		request.ownerFeature = ownerFeature;
		request.priority = kDiagnosticBurstPriority;
		request.seed = globals::state->frameCountAtomic.load();
		request.initialSpeed = { { kDiagnosticBurstSpeed, kDiagnosticBurstSpeed }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
		request.lifetime = { { kDiagnosticBurstLifetimeSeconds, kDiagnosticBurstLifetimeSeconds }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
		request.radius = { { kDiagnosticBurstRadius, kDiagnosticBurstRadius }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
		request.opacity = { { 1.0F, 1.0F }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
		request.spawnShape = static_cast<std::uint32_t>(EmitterShape::kBox);
		request.spawnBoundsMin = float3{ position.x - kDiagnosticBurstHalfExtentUnits, position.y - kDiagnosticBurstHalfExtentUnits, request.origin.z };
		request.spawnBoundsMax = float3{ position.x + kDiagnosticBurstHalfExtentUnits, position.y + kDiagnosticBurstHalfExtentUnits, request.origin.z };
		static_cast<void>(runtime.QueueBurst(request));
	}
	const auto* worldspace = cell ? cell->GetRuntimeData().worldSpace : nullptr;
	const auto worldspaceKey = worldspace ?
	                               worldspace->GetFormID() :
	                               (cell ? cell->GetFormID() | 0x80000000U : 0U);
	if (lastWorldspaceKey != 0U && worldspaceKey != lastWorldspaceKey)
		StopSnowfall(true);
	lastWorldspaceKey = worldspaceKey;

	if (settings.enabled && !cell->IsInteriorCell() && activeSettings.emissionDensity > 0.0F)
		UpdateEmitter();
	else if (emitter.Valid())
		StopSnowfall(!settings.enabled || cell->IsInteriorCell());
	suppressNativeSnow.store(settings.enabled && weatherSnowy && !cell->IsInteriorCell() && configured &&
								 RendererReady() && terminalStorage && terminalStorage->IsReady() &&
								 (activeSettings.emissionDensity <= 0.0F || emitter.Valid()),
		std::memory_order_release);
}

void PhysicalSnow::ClearShaderCache()
{
	SnowTransport::surveyClear();
	shaders.Cancel();
	vertexShader = nullptr;
	terminalVertexShader = nullptr;
	pixelShader = nullptr;
	setupFailed = false;
	if (terminalStorage)
		terminalStorage->ClearShaders();
}

void PhysicalSnow::OnRuntimeReset()
{
	diagnosticBurst.store(false);
	suppressNativeSnow.store(false, std::memory_order_release);
	resetPending.store(true, std::memory_order_release);
}

void PhysicalSnow::RegisterUxActions()
{
	FEATURE_COMMAND("spawnDiagnosticBurst",
		"Drop 256 diagnostic snowflakes from 50 units above the player's head. Args: origin ([x, y, z] world units) overrides the start point.",
		[](Feature* feature, const json& args) {
			std::optional<RE::NiPoint3> origin;
			if (!ScreenSpacePhysicalParticles::ReadOrigin(args, "origin", origin)) {
				logger::warn("[PhysicalSnow] spawnDiagnosticBurst needs a finite [x, y, z] origin");
				return;
			}
			static_cast<PhysicalSnow*>(feature)->RequestDiagnosticBurst(origin);
		});
	FEATURE_QUERY("snowAccumulation",
		"Return the saved snowbank simulation speed and the three Physical Snow accumulation switches.",
		[](const Feature* feature, const json&) -> json {
			return static_cast<const PhysicalSnow*>(feature)->settings.accumulation.Save();
		});
	const auto emitterState = [](const Feature* feature, const json&) -> json {
		const auto& snow = *static_cast<const PhysicalSnow*>(feature);
		const auto* player = globals::game::player;
		const auto position = player ? player->GetPosition() : RE::NiPoint3{};
		Util::WorldCameraData worldCamera{};
		const auto camera = Util::GetWorldCameraData(worldCamera) ? worldCamera.eyes[0].posAdjust : RE::NiPoint3{};
		const auto& sector = snow.viewSector;
		const auto& center = snow.emitterCenter;
		json state;
		state["active"] = snow.emitter.Valid();
		state["center"] = std::array{ center.x, center.y, center.z };
		state["sector"] = std::array{ sector.x, sector.y, sector.z, sector.w };
		state["flakesPerSecond"] = snow.SnowfallRate();
		state["player"] = std::array{ position.x, position.y, position.z };
		state["camera"] = std::array{ camera.x, camera.y, camera.z };
		return state;
	};
	FEATURE_QUERY("emitterState",
		"Snowfall emitter placement: centre and view sector (yaw, half angle, inner radius fraction, background weight), requested flakes/s, player and world-camera positions.",
		emitterState);
}

#include "Features/SnowTransport.inl"
