#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneShadowBindings.h"
#include "GpuPass.h"
#include "PhysicalBlood.h"
#include "Utils/MathUtils.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#if defined(ENABLE_EFFECTS11)
#	include "Features/Effects11.h"
#endif
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/Skylighting.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

namespace
{
	using namespace ScreenSpacePhysicalParticles::Core;
	constexpr std::uint64_t kInvalidSharedBurstRouting =
		(static_cast<std::uint64_t>(kInvalidRoute) << 32U) | kInvalidRoute;

	bool IsExteriorSplatContext() noexcept
	{
		auto* player = globals::game::player;
		auto* cell = player ? player->GetParentCell() : nullptr;
		auto* sky = globals::game::sky;
		return cell && !cell->IsInteriorCell() && sky && sky->mode.get() == RE::Sky::Mode::kFull;
	}

	constexpr std::uint64_t PackSharedBurstRouting(
		FeatureID a_ownerFeature,
		ParticleTemplateID a_particleTemplate) noexcept
	{
		return (static_cast<std::uint64_t>(a_ownerFeature) << 32U) | a_particleTemplate;
	}

	DXGI_FORMAT GetDepthViewFormat(DXGI_FORMAT a_format) noexcept
	{
		switch (a_format) {
		case DXGI_FORMAT_R24G8_TYPELESS:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_UNORM;
		default:
			return a_format;
		}
	}
}

bool PhysicalBlood::EnsureSceneTextureCopy(
	ID3D11Device* a_device,
	ID3D11Texture2D* a_source,
	SceneCopyTarget& a_target,
	const char* a_name,
	bool a_depthCopy)
{
	if (!a_device || !a_source)
		return false;
	D3D11_TEXTURE2D_DESC srcDesc{};
	a_source->GetDesc(&srcDesc);
	if (a_target.texture && a_target.srv &&
		a_target.width == srcDesc.Width &&
		a_target.height == srcDesc.Height &&
		a_target.sourceFormat == srcDesc.Format) {
		return true;
	}
	const DXGI_FORMAT viewFormat = a_depthCopy ? GetDepthViewFormat(srcDesc.Format) : srcDesc.Format;
	if (viewFormat == DXGI_FORMAT_UNKNOWN)
		return false;

	a_target = {};
	D3D11_TEXTURE2D_DESC copyDesc = srcDesc;
	copyDesc.MipLevels = 1;
	copyDesc.ArraySize = 1;
	copyDesc.Usage = D3D11_USAGE_DEFAULT;
	copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	copyDesc.CPUAccessFlags = 0;
	copyDesc.MiscFlags = 0;
	DX::ThrowIfFailed(a_device->CreateTexture2D(&copyDesc, nullptr, a_target.texture.put()));
	Util::SetResourceName(a_target.texture.get(), "%s", a_name);

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = viewFormat;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;
	DX::ThrowIfFailed(a_device->CreateShaderResourceView(a_target.texture.get(), &srvDesc, a_target.srv.put()));
	Util::SetResourceName(a_target.srv.get(), "%s SRV", a_name);

	a_target.sourceFormat = srcDesc.Format;
	a_target.width = srcDesc.Width;
	a_target.height = srcDesc.Height;
	return true;
}

namespace
{

}

class PhysicalBlood::SharedRenderer final :
    public ScreenSpacePhysicalParticles::Core::IParticleRenderer
{
public:
	SharedRenderer(PhysicalBlood& a_owner, bool a_splat) :
		owner(a_owner), splat(a_splat)
	{}

	[[nodiscard]] bool IsReady() const noexcept override
	{
		return owner.SharedRendererReady(splat);
	}

	void Prepare(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context) override
	{
		owner.PrepareSharedRenderer(splat, a_context);
	}

	void Draw(
		const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context) override
	{
		owner.DrawSharedRenderer(splat, a_context);
	}

private:
	PhysicalBlood& owner;
	bool splat{};
};

class PhysicalBlood::SharedTerminalEventConsumer final :
    public ScreenSpacePhysicalParticles::Core::IGPUEventConsumer
{
public:
	explicit SharedTerminalEventConsumer(PhysicalBlood& a_owner) :
		owner(a_owner) {}

	[[nodiscard]] bool IsReady() const noexcept override
	{
		return owner.SharedTerminalEventConsumerReady();
	}

	void Consume(
		const ScreenSpacePhysicalParticles::Core::GPUEventConsumerContext& a_context) override
	{
		owner.ConsumeSharedTerminalEvents(a_context);
	}

private:
	PhysicalBlood& owner;
};

class PhysicalBlood::SharedTrailNewbornInitializer final :
    public ScreenSpacePhysicalParticles::Core::INewbornParticleInitializer
{
public:
	explicit SharedTrailNewbornInitializer(PhysicalBlood& a_owner) :
		owner(a_owner) {}

	[[nodiscard]] bool IsReady() const noexcept override
	{
		return owner.TrailNewbornReady();
	}

	void Dispatch(
		const ScreenSpacePhysicalParticles::Core::NewbornInitializationContext& a_context) override
	{
		owner.DispatchTrailNewborn(a_context);
	}

private:
	PhysicalBlood& owner;
};

PhysicalBlood::PhysicalBlood()
{
	ResetBloodMeshProfiles(settings.defaultEmission);
}

PhysicalBlood::~PhysicalBlood() = default;

ScreenSpacePhysicalParticles::Core::ScalarDistributionGPU PhysicalBlood::MakeSharedDistribution(
	const DistributionRange& a_range)
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto minimum = std::isfinite(a_range.minimum) ? a_range.minimum : 0.0F;
	auto maximum = std::isfinite(a_range.maximum) ? a_range.maximum : minimum;
	if (minimum > maximum)
		std::swap(minimum, maximum);
	ScalarDistributionGPU result{};
	result.range = float2{ minimum, maximum };
	switch (a_range.distribution) {
	case DistributionMode::kUniform:
		result.type = static_cast<std::uint32_t>(DistributionType::kUniform);
		break;
	case DistributionMode::kNormal:
		result.type = static_cast<std::uint32_t>(DistributionType::kNormal);
		break;
	case DistributionMode::kBiasLow:
		result.type = static_cast<std::uint32_t>(DistributionType::kBiasLow);
		break;
	case DistributionMode::kBiasHigh:
		result.type = static_cast<std::uint32_t>(DistributionType::kBiasHigh);
		break;
	}
	result.shape = 1.0F;
	return result;
}

RE::NiPoint3 PhysicalBlood::NormalizeDirection(const RE::NiPoint3& a_value) noexcept
{
	if (!Util::IsFinite(a_value) || a_value.SqrLength() <= Util::kZeroVectorEpsilon) {
		RE::NiPoint3 fallback{ 0.0F, 1.0F, 0.25F };
		fallback.Unitize();
		return fallback;
	}
	auto normalized = a_value;
	normalized.Unitize();
	return normalized;
}

void PhysicalBlood::RecreateOwnedSplatResources(std::uint32_t a_capacity)
{
	a_capacity = std::clamp(
		a_capacity,
		static_cast<std::uint32_t>(kMinimumOwnedSplatCapacity),
		static_cast<std::uint32_t>(kMaximumOwnedSplatCapacity));
	auto* device = globals::d3d::device;

	const auto splatDesc = StructuredBufferDesc<OwnedSplatGPU>(a_capacity, true, false);
	auto replacementSplats = std::make_unique<Buffer>(
		splatDesc, nullptr, "PhysicalBlood::OwnedSplats");
	D3D11_SHADER_RESOURCE_VIEW_DESC splatSRV{};
	splatSRV.Format = DXGI_FORMAT_UNKNOWN;
	splatSRV.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	splatSRV.Buffer.NumElements = a_capacity;
	replacementSplats->CreateSRV(splatSRV);
	D3D11_UNORDERED_ACCESS_VIEW_DESC splatUAV{};
	splatUAV.Format = DXGI_FORMAT_UNKNOWN;
	splatUAV.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	splatUAV.Buffer.NumElements = a_capacity;
	replacementSplats->CreateUAV(splatUAV);

	const std::uint32_t initialState[kOwnedSplatStateWords]{};
	D3D11_SUBRESOURCE_DATA stateData{};
	stateData.pSysMem = initialState;
	const auto stateDesc = StructuredBufferDesc<std::uint32_t>(
		kOwnedSplatStateWords, true, false);
	auto replacementState = std::make_unique<Buffer>(
		stateDesc, &stateData, "PhysicalBlood::OwnedSplatState");
	D3D11_SHADER_RESOURCE_VIEW_DESC stateSRV{};
	stateSRV.Format = DXGI_FORMAT_UNKNOWN;
	stateSRV.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	stateSRV.Buffer.NumElements = kOwnedSplatStateWords;
	replacementState->CreateSRV(stateSRV);
	D3D11_UNORDERED_ACCESS_VIEW_DESC stateUAV{};
	stateUAV.Format = DXGI_FORMAT_UNKNOWN;
	stateUAV.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	stateUAV.Buffer.NumElements = kOwnedSplatStateWords;
	replacementState->CreateUAV(stateUAV);
	D3D11_UNORDERED_ACCESS_VIEW_DESC frameCounterUAVDesc = stateUAV;
	frameCounterUAVDesc.Buffer.FirstElement = 4U;
	frameCounterUAVDesc.Buffer.NumElements = 1U;
	winrt::com_ptr<ID3D11UnorderedAccessView> replacementFrameCounterUAV;
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(
		replacementState->resource.get(),
		&frameCounterUAVDesc,
		replacementFrameCounterUAV.put()));
	Util::SetResourceName(
		replacementFrameCounterUAV.get(), "PhysicalBlood::OwnedSplatFrameCounter UAV");

	const OwnedSplatArguments emptyArguments{};
	D3D11_SUBRESOURCE_DATA drawArgsData{};
	drawArgsData.pSysMem = &emptyArguments;
	D3D11_BUFFER_DESC drawArgsDesc{};
	drawArgsDesc.ByteWidth = sizeof(emptyArguments);
	drawArgsDesc.Usage = D3D11_USAGE_DEFAULT;
	drawArgsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	drawArgsDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS |
	                         D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	winrt::com_ptr<ID3D11Buffer> replacementDrawArguments;
	DX::ThrowIfFailed(device->CreateBuffer(
		&drawArgsDesc, &drawArgsData, replacementDrawArguments.put()));
	Util::SetResourceName(
		replacementDrawArguments.get(), "PhysicalBlood::OwnedSplatDrawArguments");
	D3D11_UNORDERED_ACCESS_VIEW_DESC drawArgsUAV{};
	drawArgsUAV.Format = DXGI_FORMAT_R32_TYPELESS;
	drawArgsUAV.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	drawArgsUAV.Buffer.NumElements = drawArgsDesc.ByteWidth / sizeof(std::uint32_t);
	drawArgsUAV.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	winrt::com_ptr<ID3D11UnorderedAccessView> replacementDrawArgumentsUAV;
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(
		replacementDrawArguments.get(),
		&drawArgsUAV,
		replacementDrawArgumentsUAV.put()));
	Util::SetResourceName(
		replacementDrawArgumentsUAV.get(), "PhysicalBlood::OwnedSplatDrawArguments UAV");

	ownedSplats = std::move(replacementSplats);
	ownedSplatState = std::move(replacementState);
	ownedSplatFrameCounterUAV = std::move(replacementFrameCounterUAV);
	ownedSplatDrawArguments = std::move(replacementDrawArguments);
	ownedSplatDrawArgumentsUAV = std::move(replacementDrawArgumentsUAV);
	allocatedOwnedSplatCapacity = a_capacity;
}

void PhysicalBlood::UpdateSplatWeather(float a_deltaTime)
{
	if (!std::isfinite(a_deltaTime) || a_deltaTime <= 0.0F ||
		!std::isfinite(settings.rainWashMultiplier) || settings.rainWashMultiplier <= 1.0F ||
		!IsExteriorSplatContext() ||
		(globals::game::ui && globals::game::ui->GameIsPaused()))
		return;
	auto* sky = globals::game::sky;
	if (!sky->IsRaining() || !std::isfinite(sky->currentWeatherPct))
		return;
	const float transition = std::clamp(sky->currentWeatherPct, 0.0F, 1.0F);
	float intensity = 0.0F;
	if (auto* weather = sky->currentWeather;
		weather && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
		const float start = weather->data.precipitationBeginFadeIn / 255.0F;
		intensity += std::clamp((transition - start) / std::max(1.0F - start, Util::kCoarsestDivisionEpsilon), 0.0F, 1.0F);
	}
	if (auto* weather = sky->lastWeather;
		weather && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
		const float end = weather->data.precipitationEndFadeOut / 255.0F;
		intensity += 1.0F - std::clamp(transition / std::max(end, Util::kCoarsestDivisionEpsilon), 0.0F, 1.0F);
	}
	splatRainAge += static_cast<double>(a_deltaTime) * std::clamp(intensity, 0.0F, 1.0F) *
	                std::max(settings.rainWashMultiplier - 1.0F, 0.0F);
}

void PhysicalBlood::SetupSharedResources()
{
	sharedBurstRouting.store(kInvalidSharedBurstRouting, std::memory_order_release);
	terminalEventCB = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<TerminalEventCB>(), "PhysicalBlood::TerminalEventCB");
	sharedRenderCB = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<SharedRenderCB>(), "PhysicalBlood::SharedRenderCB");
	settings.maximumSplats = std::clamp(
		settings.maximumSplats,
		kMinimumOwnedSplatCapacity,
		kMaximumOwnedSplatCapacity);
	maximumSplatsDraft = settings.maximumSplats;
	RecreateOwnedSplatResources(static_cast<std::uint32_t>(settings.maximumSplats));

	if (!sharedSplatRenderer)
		sharedSplatRenderer = std::make_unique<SharedRenderer>(*this, true);
	if (!sharedAirborneRenderer)
		sharedAirborneRenderer = std::make_unique<SharedRenderer>(*this, false);
	if (!sharedTerminalEventConsumer)
		sharedTerminalEventConsumer = std::make_unique<SharedTerminalEventConsumer>(*this);
	if (!sharedTrailNewbornInitializer) {
		sharedTrailNewbornInitializer =
			std::make_unique<SharedTrailNewbornInitializer>(*this);
	}
	sharedOwnerFeature = ScreenSpacePhysicalParticles::Core::kInvalidRoute;
	sharedTrailNewbornInitializerID = ScreenSpacePhysicalParticles::Core::kInvalidRoute;
	sharedTrailFlyingTemplate = ScreenSpacePhysicalParticles::Core::kInvalidRoute;
	trailRegistrationFailureLogged = false;
	sharedRegistrationReady = false;
}

void PhysicalBlood::RegisterSharedRuntime()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	if (!runtime.Ready() || !sharedSplatRenderer || !sharedAirborneRenderer ||
		!sharedTerminalEventConsumer)
		return;

	sharedOwnerFeature = runtime.RegisterFeature("PhysicalBlood");
	if (sharedOwnerFeature == kInvalidRoute)
		return;

	EventConsumerDesc terminalEventDesc{};
	terminalEventDesc.name = "PhysicalBlood.Terminal";
	terminalEventDesc.ownerFeature = sharedOwnerFeature;
	sharedTerminalEventRoute = runtime.RegisterGPUEventConsumer(
		terminalEventDesc, sharedTerminalEventConsumer.get());

	RenderClassDesc splatRendererDesc{};
	splatRendererDesc.name = "Physical Blood splats";
	splatRendererDesc.stage = ParticleRenderStage::kDeferred;
	splatRendererDesc.drawOrder = 100U;
	splatRendererDesc.preparationThreads = 1U;
	splatRendererDesc.cullingFlags = 0U;
	splatRendererDesc.preparationProfilerName = "PhysicalBlood::SplatPrepare";
	splatRendererDesc.drawProfilerName = "PhysicalBlood::ParticleRender";
	sharedSplatRenderClass = runtime.RegisterRenderer(
		"PhysicalBlood.BloodSplat", splatRendererDesc, sharedSplatRenderer.get());

	RenderClassDesc airborneRendererDesc{};
	airborneRendererDesc.name = "Physical Blood airborne";
	airborneRendererDesc.stage = ParticleRenderStage::kDeferred;
	airborneRendererDesc.drawOrder = 110U;
	airborneRendererDesc.cullRadiusScale = 4.0F;
	airborneRendererDesc.cullingFlags =
		static_cast<std::uint32_t>(RenderCullFlags::kFrustum);
	airborneRendererDesc.preparationProfilerName = "PhysicalBlood::AirbornePrepare";
	airborneRendererDesc.drawProfilerName = "PhysicalBlood::ParticleRender";
	sharedAirborneRenderClass = runtime.RegisterRenderer(
		"PhysicalBlood.BloodAirborne",
		airborneRendererDesc,
		sharedAirborneRenderer.get());

	const auto configurationReady = ConfigureSharedSimulation();

	sharedRegistrationReady = sharedTerminalEventRoute.Valid() && configurationReady &&
	                          sharedFlyingTemplate != kInvalidRoute &&
	                          sharedSplatRenderClass != kInvalidRoute &&
	                          sharedAirborneRenderClass != kInvalidRoute;
	sharedBurstRouting.store(
		sharedRegistrationReady ?
			PackSharedBurstRouting(sharedOwnerFeature, sharedTrailFlyingTemplate != kInvalidRoute ? sharedTrailFlyingTemplate : sharedFlyingTemplate) :
			kInvalidSharedBurstRouting,
		std::memory_order_release);
	sharedConfiguredGravity = settings.gravity;
	sharedConfiguredDrag = settings.drag;
	sharedConfiguredEnabled = settings.enabled;
	static_cast<void>(runtime.SetRendererEnabled(sharedSplatRenderClass, settings.enabled));
	static_cast<void>(runtime.SetRendererEnabled(sharedAirborneRenderClass, settings.enabled));
}

bool PhysicalBlood::ConfigureSharedSimulation()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!sharedTerminalEventRoute.Valid() ||
		sharedSplatRenderClass == kInvalidRoute || sharedAirborneRenderClass == kInvalidRoute) {
		return false;
	}

	auto& runtime = ParticleRuntime::GetSingleton();
	static_cast<void>(runtime.SetFeatureLiveParticleBudget(sharedOwnerFeature, settings.maximumParticles));
	SimulationProfileGPU profile{};
	profile.acceleration = float3{ 0.0F, 0.0F, -settings.gravity };
	profile.drag = settings.drag;
	profile.collisionMask =
		static_cast<std::uint32_t>(CollisionChannel::kWorldSolid) |
		static_cast<std::uint32_t>(CollisionChannel::kWater) | static_cast<std::uint32_t>(CollisionChannel::kPlayer);
	profile.queryPolicy =
		static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kWaterHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kActorCapsules);
	profile.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorldWater);
	sharedFlyingProfile = runtime.RegisterSimulationProfile("PhysicalBlood.Flying", profile);
	if (sharedFlyingProfile == kInvalidRoute)
		return false;

	CollisionRuleGPU solidRule{};
	solidRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	solidRule.eventRoute = sharedTerminalEventRoute.index;
	solidRule.eventPayloadID = kInvalidRoute;
	solidRule.minimumParticleAge = 0.0F;
	solidRule.collisionRadiusScale = 0.0F;
	solidRule.separationOffset = 0.15F;
	runtime.SetCollisionRule(sharedFlyingProfile, CollisionChannel::kWorldSolid, solidRule);

	CollisionRuleGPU waterRule{};
	waterRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	waterRule.eventRoute = sharedTerminalEventRoute.index;
	waterRule.eventPayloadID = kInvalidRoute;
	waterRule.collisionRadiusScale = 0.0F;
	runtime.SetCollisionRule(sharedFlyingProfile, CollisionChannel::kWater, waterRule);
	CollisionRuleGPU actorRule{};
	actorRule.response = static_cast<std::uint32_t>(CollisionResponse::kEmitEventAndKill);
	actorRule.eventRoute = ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().Register().index;
	actorRule.eventPayloadID = 0;
	actorRule.restitutionOverride = .3F;
	actorRule.frictionOverride = .2F;
	runtime.SetCollisionRule(sharedFlyingProfile, CollisionChannel::kPlayer, actorRule);

	ParticleTemplateGPU particleTemplate{};
	particleTemplate.simulationProfile = sharedFlyingProfile;
	particleTemplate.renderClass = sharedAirborneRenderClass;
	particleTemplate.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kDynamic);
	particleTemplate.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);
	sharedFlyingTemplate = runtime.RegisterParticleTemplate(
		"PhysicalBlood.Flying", particleTemplate);
	if (sharedFlyingTemplate == kInvalidRoute)
		return false;
	static_cast<void>(ConfigureTrailRuntime());
	return true;
}

ScreenSpacePhysicalParticles::Core::BurstRequestGPU PhysicalBlood::BuildTrailBurst() const
{
	using namespace ScreenSpacePhysicalParticles::Core;
	BurstRequestGPU request{};
	const auto zero = MakeSharedDistribution({ 0, 0, DistributionMode::kUniform });
	request.initialSpeed = request.horizontalAngleDegrees = request.verticalAngleDegrees = zero;
	request.lifetime = MakeSharedDistribution(settings.weaponTrailParticleLifetime);
	request.radius = MakeSharedDistribution(settings.weaponTrailParticleSize);
	const auto opacity = std::clamp(hookOpacity.load(std::memory_order_acquire), 0.0F, 1.0F);
	request.opacity.range = float2{ opacity, opacity };
	request.opacity.type = static_cast<std::uint32_t>(DistributionType::kConstant);
	request.opacity.shape = 1.0F;
	request.generalScalar = 1.0F;
	request.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
	request.trajectoryPolicy = static_cast<std::uint32_t>(EmissionTrajectoryPolicy::kBoundedIndependent);
	return request;
}

bool PhysicalBlood::ConfigureTrailRuntime()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!sharedTrailNewbornInitializer || sharedFlyingProfile == kInvalidRoute ||
		sharedAirborneRenderClass == kInvalidRoute) {
		return false;
	}
	auto& runtime = ParticleRuntime::GetSingleton();
	sharedTrailNewbornInitializerID = runtime.RegisterNewbornInitializer(
		"PhysicalBlood.WeaponEmitter",
		{ "Physical Blood weapon emitter",
			"PhysicalBlood::WeaponEmitterNewborn" },
		sharedTrailNewbornInitializer.get());
	if (sharedTrailNewbornInitializerID == kInvalidRoute)
		return false;

	ParticleTemplateGPU particleTemplate{};
	particleTemplate.simulationProfile = sharedFlyingProfile;
	particleTemplate.renderClass = sharedAirborneRenderClass;
	particleTemplate.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kDynamic);
	particleTemplate.customInitialization = sharedTrailNewbornInitializerID;
	particleTemplate.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
	sharedTrailFlyingTemplate = runtime.RegisterParticleTemplate(
		"PhysicalBlood.WeaponEmitter", particleTemplate);
	if (sharedTrailFlyingTemplate != kInvalidRoute)
		trailRegistrationFailureLogged = false;
	return sharedTrailFlyingTemplate != kInvalidRoute;
}

void PhysicalBlood::RefreshSharedRuntimeConfiguration()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	if (!sharedRegistrationReady) {
		RegisterSharedRuntime();
		return;
	}
	static_cast<void>(runtime.SetFeatureLiveParticleBudget(sharedOwnerFeature, settings.maximumParticles));
	if (sharedConfiguredEnabled != settings.enabled) {
		static_cast<void>(runtime.SetRendererEnabled(sharedSplatRenderClass, settings.enabled));
		static_cast<void>(runtime.SetRendererEnabled(sharedAirborneRenderClass, settings.enabled));
		sharedConfiguredEnabled = settings.enabled;
	}
	if (sharedTrailNewbornInitializerID == kInvalidRoute ||
		sharedTrailFlyingTemplate == kInvalidRoute) {
		if (!ConfigureTrailRuntime() && !trailRegistrationFailureLogged) {
			logger::error(
				"[Physical Blood] Weapon-emitter registration failed; ordinary blood remains available and registration will retry");
			trailRegistrationFailureLogged = true;
		}
	}
	if (sharedConfiguredGravity == settings.gravity &&
		sharedConfiguredDrag == settings.drag)
		return;

	if (!ConfigureSharedSimulation()) {
		sharedRegistrationReady = false;
		sharedBurstRouting.store(kInvalidSharedBurstRouting, std::memory_order_release);
		return;
	}
	sharedBurstRouting.store(
		PackSharedBurstRouting(sharedOwnerFeature, sharedTrailFlyingTemplate != kInvalidRoute ? sharedTrailFlyingTemplate : sharedFlyingTemplate),
		std::memory_order_release);

	sharedConfiguredGravity = settings.gravity;
	sharedConfiguredDrag = settings.drag;
}

void PhysicalBlood::InitializeWaterFieldCenter()
{
	if (waterFieldCenterInitialized)
		return;
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	constexpr float texelSize =
		kWaterFieldExtent / static_cast<float>(kWaterFieldSize);
	waterFieldCenter = float2{
		std::round(camera.x / texelSize) * texelSize,
		std::round(camera.y / texelSize) * texelSize
	};
	waterFieldCenterInitialized = true;
}

void PhysicalBlood::EnsureSharedShaders()
{
	std::vector<std::pair<const char*, const char*>> lightingDefines;
#if defined(ENABLE_EFFECTS11)
	if (globals::features::effects11.loaded)
		lightingDefines.emplace_back("EFFECTS11", "");
#endif
	if (globals::features::ibl.loaded)
		lightingDefines.emplace_back("IBL", "");
	if (globals::features::skylighting.loaded)
		lightingDefines.emplace_back("SKYLIGHTING", "");
	if (globals::features::exponentialHeightFog.loaded)
		lightingDefines.emplace_back("EXP_HEIGHT_FOG", "");
	if (globals::features::physicalSky.loaded)
		lightingDefines.emplace_back("PHYSICAL_SKY", "");
	if (globals::features::volumetricShadows.loaded)
		lightingDefines.emplace_back("VOLUMETRIC_SHADOWS", "");
	if (globals::features::terrainShadows.loaded)
		lightingDefines.emplace_back("TERRAIN_SHADOWS", "");
	if (globals::features::cloudShadows.loaded)
		lightingDefines.emplace_back("CLOUD_SHADOWS", "");

	if (!ownedSplatDrawArgsCS) {
		ownedSplatDrawArgsCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodSplatStorageCS.hlsl",
			{},
			"cs_5_0",
			"BuildDrawArgumentsMain")));
	}
	if (!sharedTerminalEventCS) {
		sharedTerminalEventCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodWaterEventCS.hlsl",
			{},
			"cs_5_0",
			"ConsumeTerminalEventsMain")));
	}
	if (!sharedAirborneVS) {
		auto defines = lightingDefines;
		defines.emplace_back("VSHADER", "");
		defines.emplace_back("AIRBORNE_PASS", "");
		sharedAirborneVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl",
			defines,
			"vs_5_0",
			"VSMain")));
	}
	if (!ribbonVS) {
		auto defines = lightingDefines;
		defines.emplace_back("VSHADER", "");
		defines.emplace_back("AIRBORNE_PASS", "");
		defines.emplace_back("RIBBON_PASS", "");
		ribbonVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl",
			defines, "vs_5_0", "RibbonVSMain")));
	}
	if (!ribbonPS) {
		auto defines = lightingDefines;
		defines.emplace_back("PSHADER", "");
		defines.emplace_back("AIRBORNE_PASS", "");
		defines.emplace_back("RIBBON_PASS", "");
		ribbonPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl", defines, "ps_5_0", "PSMain")));
	}
	if (!sharedSplatVS) {
		auto defines = lightingDefines;
		defines.emplace_back("VSHADER", "");
		defines.emplace_back("SPLAT_PASS", "");
		defines.emplace_back("OWNED_SPLAT_STORAGE", "");
		sharedSplatVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl",
			defines,
			"vs_5_0",
			"VSMain")));
	}
	if (!sharedAirbornePS) {
		auto defines = lightingDefines;
		defines.emplace_back("PSHADER", "");
		defines.emplace_back("AIRBORNE_PASS", "");
		sharedAirbornePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl",
			defines,
			"ps_5_0",
			"PSMain")));
	}
	if (!sharedSplatPS) {
		auto defines = lightingDefines;
		defines.emplace_back("PSHADER", "");
		defines.emplace_back("SPLAT_PASS", "");
		defines.emplace_back("OWNED_SPLAT_STORAGE", "");
		sharedSplatPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodShared.hlsl",
			defines,
			"ps_5_0",
			"PSMain")));
	}
	if (!deferredDepthSyncCS) {
		deferredDepthSyncCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodDepthSyncCS.hlsl", {}, "cs_5_0", "Main")));
	}
}

bool PhysicalBlood::QueueSharedBurst(
	const RE::NiPoint3& a_origin,
	const RE::NiPoint3& a_direction,
	std::uint32_t a_seed,
	std::uint32_t a_payloadID,
	const EmissionSettings& a_emission)
{
	if (!IsEnabled())
		return false;
	using namespace ScreenSpacePhysicalParticles::Core;
	if (!sharedEmissionReady.load(std::memory_order_acquire))
		return false;
	auto& runtime = ParticleRuntime::GetSingleton();
	const auto routing = sharedBurstRouting.load(std::memory_order_acquire);
	const auto ownerFeature = static_cast<FeatureID>(routing >> 32U);
	const auto particleTemplate = static_cast<ParticleTemplateID>(routing);
	if (ownerFeature == kInvalidRoute || particleTemplate == kInvalidRoute)
		return false;

	const auto forward = NormalizeDirection(a_direction);
	const RE::NiPoint3 referenceUp = std::abs(forward.z) > 0.98F ?
	                                     RE::NiPoint3{ 0.0F, 1.0F, 0.0F } :
	                                     RE::NiPoint3{ 0.0F, 0.0F, 1.0F };
	const auto right = forward.UnitCross(referenceUp);
	const auto vertical = right.UnitCross(forward);

	BurstRequestGPU request{};
	request.origin = float3{ a_origin.x, a_origin.y, a_origin.z };
	request.strength = 1.0F;
	request.forward = float3{ forward.x, forward.y, forward.z };
	request.seed = a_seed;
	request.right = float3{ right.x, right.y, right.z };
	request.count = static_cast<std::uint32_t>(std::clamp(
		a_emission.particlesPerHit,
		0,
		static_cast<int>(ParticleRuntime::kMaximumCapacity)));
	request.vertical = float3{ vertical.x, vertical.y, vertical.z };
	request.particleTemplate = particleTemplate;
	request.initialSpeed = MakeSharedDistribution(a_emission.initialSpeed);
	request.horizontalAngleDegrees =
		MakeSharedDistribution(a_emission.horizontalAngleDegrees);
	request.verticalAngleDegrees =
		MakeSharedDistribution(a_emission.verticalAngleDegrees);
	request.lifetime = MakeSharedDistribution(a_emission.particleLifetime);
	request.radius = MakeSharedDistribution(a_emission.particleSize);
	const auto opacity = std::clamp(
		hookOpacity.load(std::memory_order_acquire), 0.0F, 1.0F);
	request.opacity.range = float2{
		opacity,
		opacity
	};
	request.opacity.type = static_cast<std::uint32_t>(DistributionType::kConstant);
	request.opacity.shape = 1.0F;
	request.generalScalar = 1.0F;
	request.payloadID = a_payloadID | 0x80000000U;  // High bit marks a NIF pulse without blade-curve lookup.
	request.ownerFeature = ownerFeature;
	request.trajectoryPolicy = static_cast<std::uint32_t>(
		EmissionTrajectoryPolicy::kPercentileHeavyTailCoupled);
	request.spawnShape = static_cast<std::uint32_t>(EmitterShape::kPoint);
	request.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kFeatureCustom);
	const bool queued = request.count && runtime.QueueBurst(request);
	if (!queued)
		return false;
	waterActivityEpoch.fetch_add(1, std::memory_order_release);
	return true;
}

bool PhysicalBlood::EmitDiagnosticBurst(std::uint32_t a_count, bool a_towardPlayer, const RE::NiPoint3* a_origin, const RE::NiPoint3* a_direction)
{
	auto* player = globals::game::player;
	if (!player || !player->Is3DLoaded() || !IsEnabled() || a_count == 0 || a_count > 4096)
		return false;
	const float heading = player->GetAngleZ();
	const RE::NiPoint3 forward{ std::sin(heading), std::cos(heading), 0.0F };
	auto origin = player->GetPosition() + forward * (a_towardPlayer ? -100.0F : 24.0F);
	origin.z += player->GetHeight() * 0.8F;
	auto emission = settings.defaultEmission;
	emission.particlesPerHit = static_cast<int>(a_count);
	return QueueSharedBurst(a_origin ? *a_origin : origin, a_direction ? *a_direction : (a_origin ? RE::NiPoint3{ 0, 0, -1 } : forward),
		globals::state->frameCountAtomic.load(std::memory_order_relaxed), 0, emission);
}

bool PhysicalBlood::SharedRendererReady(bool a_splat) const noexcept
{
	if (!IsEnabled())
		return false;
	if (!sharedRegistrationReady || !bloodDiffuseSRV || !bloodNormalSRV ||
		!blendState || !depthState ||
		!rasterizerState || !bloodAtlasSampler || !deferredDepthSyncCS)
		return false;
	if (a_splat)
		return ownedSplatDrawArgsCS && sharedSplatVS && sharedSplatPS &&
		       splatBlendState && splatDepthState && splatRasterizerState &&
		       ownedSplats && ownedSplatState && ownedSplatState->srv &&
		       ownedSplatFrameCounterUAV && ownedSplatDrawArguments &&
		       ownedSplatDrawArgumentsUAV && sharedRenderCB;
	return sharedAirborneVS && sharedAirbornePS && sharedRenderCB;
}

void PhysicalBlood::PrepareSharedRenderer(
	bool a_splat,
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context)
{
	if (!a_splat || !SharedRendererReady(true) || !a_context.context)
		return;

	SharedRenderCB constants{};
	constants.ownedSplatCapacity = allocatedOwnedSplatCapacity;
	constants.currentTime = globals::state ? globals::state->timer : 0.0F;
	constants.splatLifetime = std::max(settings.splatLifetime, Util::kSplatLifetimeEpsilon);
	constants.rainAge = static_cast<float>(splatRainAge);
	constants.airborneRenderClass = sharedAirborneRenderClass;
	const auto& terrain = globals::features::terrainBlending;
	if (terrain.blendedDepthTexture) {
		constants.depthSyncGroupsX = (terrain.blendedDepthTexture->desc.Width + 15U) / 16U;
		constants.depthSyncGroupsY = (terrain.blendedDepthTexture->desc.Height + 7U) / 8U;
	}
	sharedRenderCB->Update(constants);
	ID3D11Buffer* renderCB = sharedRenderCB->CB();
	a_context.context->CSSetConstantBuffers(1, 1, &renderCB);
	a_context.context->CSSetConstantBuffers(7, 1, &a_context.ribbonConstants);
	ID3D11ShaderResourceView* splats = ownedSplats->srv.get();
	ID3D11UnorderedAccessView* outputs[]{
		ownedSplatState->uav.get(), ownedSplatDrawArgumentsUAV.get()
	};
	a_context.context->CSSetShaderResources(0, 1, &splats);
	a_context.context->CSSetShaderResources(6, 1, &a_context.ribbonData);
	a_context.context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
	a_context.context->CSSetShader(ownedSplatDrawArgsCS.get(), nullptr, 0);
	a_context.context->Dispatch(1, 1, 1);
	deferredDepthArgumentsReady = true;
	ID3D11ShaderResourceView* nullSRV{};
	ID3D11UnorderedAccessView* nullUAVs[2]{};
	a_context.context->CSSetShaderResources(0, 1, &nullSRV);
	a_context.context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
}

void PhysicalBlood::DrawSharedRenderer(
	bool a_splat,
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context)
{
	if (!SharedRendererReady(a_splat) || !a_context.context || !globals::game::renderer ||
		!globals::deferred)
		return;

	auto* context = a_context.context;
	auto* renderer = globals::game::renderer;
	auto& targets = renderer->GetRuntimeData().renderTargets;
	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	ID3D11RenderTargetView* rtvs[]{
		Util::AsReal(targets[RE::RENDER_TARGETS::kMAIN].RTV),
		Util::AsReal(targets[RE::RENDER_TARGETS::kMOTION_VECTOR].RTV),
		Util::AsReal(targets[NORMALROUGHNESS].RTV), Util::AsReal(targets[ALBEDO].RTV),
		Util::AsReal(targets[SPECULAR].RTV), Util::AsReal(targets[REFLECTANCE].RTV),
		Util::AsReal(targets[MASKS].RTV), Util::AsReal(targets[MASKS2].RTV)
	};
	if (!depth.views[0] || !depth.texture || !targets[NORMALROUGHNESS].texture ||
		std::ranges::any_of(rtvs, [](auto* target) { return target == nullptr; }))
		return;
	if (a_splat) {
		auto* device = globals::d3d::device;
		if (!EnsureSceneTextureCopy(
				device, Util::AsReal(depth.texture), splatDepthCopy, "PhysicalBlood::SplatDepthCopy", true) ||
			!EnsureSceneTextureCopy(
				device, Util::AsReal(targets[NORMALROUGHNESS].texture), splatNormalRoughnessCopy, "PhysicalBlood::SplatNormalRoughnessCopy", false))
			return;
		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->CopySubresourceRegion(splatDepthCopy.texture.get(), 0, 0, 0, 0, Util::AsReal(depth.texture), 0, nullptr);
		context->CopySubresourceRegion(splatNormalRoughnessCopy.texture.get(), 0, 0, 0, 0, Util::AsReal(targets[NORMALROUGHNESS].texture), 0, nullptr);
		context->OMSetRenderTargets(static_cast<UINT>(std::size(rtvs)), rtvs, nullptr);
	} else {
		context->OMSetRenderTargets(static_cast<UINT>(std::size(rtvs)), rtvs, Util::AsReal(depth.views[0]));
	}

	auto resolution = globals::state->screenSize;
	resolution = Util::ConvertToDynamic(resolution, true);
	const D3D11_VIEWPORT viewport{
		0.0F, 0.0F, resolution.x, resolution.y, 0.0F, 1.0F
	};
	context->RSSetViewports(1, &viewport);
	context->RSSetState(a_splat ? splatRasterizerState.get() : rasterizerState.get());
	context->OMSetBlendState(a_splat ? splatBlendState.get() : blendState.get(), nullptr, 0xFFFFFFFFU);
	context->OMSetDepthStencilState(a_splat ? splatDepthState.get() : depthState.get(), 0);
	ID3D11Buffer* nullVB{};
	UINT stride{};
	UINT offset{};
	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(0, 1, &nullVB, &stride, &offset);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	SharedRenderCB constants{};
	constants.visibleSegmentBase = a_context.visibleSegmentBase;
	constants.particleCapacity = a_context.particleCapacity;
	constants.renderClass = a_context.renderClass;
	constants.ownedSplatCapacity = allocatedOwnedSplatCapacity;
	constants.currentTime = globals::state ? globals::state->timer : 0.0F;
	constants.splatLifetime = std::max(settings.splatLifetime, Util::kSplatLifetimeEpsilon);
	constants.rainAge = static_cast<float>(splatRainAge);
	constants.deltaTime = globals::game::ui->GameIsPaused() ? 0.0F :
	                                                          std::clamp(*globals::game::deltaTime, 0.0F, 1.0F / 20.0F);
	constants.velocityStretch = settings.velocityStretch;
	constants.sceneGammaTarget = a_context.sceneGammaTarget ? 1U : 0U;
	sharedRenderCB->Update(constants);
	ID3D11Buffer* renderCB = sharedRenderCB->CB();
	context->VSSetConstantBuffers(1, 1, &renderCB);
	context->PSSetConstantBuffers(1, 1, &renderCB);
	context->VSSetConstantBuffers(12, 1, &a_context.gamePerFrameConstants);
	context->PSSetConstantBuffers(12, 1, &a_context.gamePerFrameConstants);
	ID3D11Buffer* sharedDataBuffers[]{
		globals::state->sharedDataCB ? globals::state->sharedDataCB->CB() : nullptr,
		globals::state->featureDataCB ? globals::state->featureDataCB->CB() : nullptr
	};
	context->PSSetConstantBuffers(5, 2, sharedDataBuffers);
	context->VSSetConstantBuffers(5, 2, sharedDataBuffers);
	ID3D11SamplerState* samplers[]{
		waterLinearSampler.get(), bloodAtlasSampler.get()
	};
	context->PSSetSamplers(0, static_cast<UINT>(std::size(samplers)), samplers);
	ID3D11ShaderResourceView* bloodTextures[]{
		bloodDiffuseSRV.get(),
		bloodNormalSRV.get()
	};
	context->PSSetShaderResources(
		1, static_cast<UINT>(std::size(bloodTextures)), bloodTextures);

	{
		if (globals::features::ibl.loaded) {
			auto& ibl = globals::features::ibl;
			ID3D11ShaderResourceView* textures[]{ ibl.envIBLTexture->srv.get(), ibl.skyIBLTexture->srv.get() };
			context->VSSetShaderResources(76, 2, textures);
		}
		if (globals::features::skylighting.loaded) {
			ID3D11ShaderResourceView* probes = globals::features::skylighting.texProbeArray->srv.get();
			context->VSSetShaderResources(50, 1, &probes);
		}
		ScreenSpacePhysicalParticles::BindSceneShadowResources(context);
	}

	if (a_splat) {
		ID3D11ShaderResourceView* splatResources[]{
			ownedSplats->srv.get(), ownedSplatState->srv.get()
		};
		context->VSSetShaderResources(
			0, static_cast<UINT>(std::size(splatResources)), splatResources);
		ID3D11ShaderResourceView* sceneDepthSRV = splatDepthCopy.srv.get();
		ID3D11ShaderResourceView* sceneNormalSRV = splatNormalRoughnessCopy.srv.get();
		context->PSSetShaderResources(3, 1, &sceneDepthSRV);
		context->PSSetShaderResources(5, 1, &sceneNormalSRV);
		context->VSSetShader(sharedSplatVS.get(), nullptr, 0);
		context->PSSetShader(sharedSplatPS.get(), nullptr, 0);
		context->DrawInstancedIndirect(ownedSplatDrawArguments.get(), 0);
		constants.ownedSplatSegment = 1U;
		sharedRenderCB->Update(constants);
		context->VSSetConstantBuffers(1, 1, &renderCB);
		context->PSSetConstantBuffers(1, 1, &renderCB);
		context->DrawInstancedIndirect(
			ownedSplatDrawArguments.get(), sizeof(D3D11_DRAW_INSTANCED_INDIRECT_ARGS));
	} else {
		context->VSSetShader(sharedAirborneVS.get(), nullptr, 0);
		context->PSSetShader(sharedAirbornePS.get(), nullptr, 0);
		a_context.DrawInstancedIndirect();
		if (ribbonVS && ribbonPS && ribbonTextureSRV && a_context.ribbonDrawArguments) {
			CS_GPU_PASS("SSPP::Rendering::PhysicalBlood::Ribbons::Draw");
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShaderResources(6, 1, &a_context.ribbonData);
			context->VSSetConstantBuffers(7, 1, &a_context.ribbonConstants);
			ID3D11ShaderResourceView* texture = ribbonTextureSRV.get();
			context->PSSetShaderResources(4, 1, &texture);
			context->VSSetShader(ribbonVS.get(), nullptr, 0);
			context->PSSetShader(ribbonPS.get(), nullptr, 0);
			context->DrawInstancedIndirect(a_context.ribbonDrawArguments, 0);
			ID3D11ShaderResourceView* empty{};
			context->VSSetShaderResources(6, 1, &empty);
			context->PSSetShaderResources(4, 1, &empty);
		}
		deferredDepthWritten = true;
	}

	if (a_splat) {
		ID3D11ShaderResourceView* nullSRVs[2]{};
		context->VSSetShaderResources(0, 2, nullSRVs);
		ID3D11ShaderResourceView* nullSceneSRV{};
		context->PSSetShaderResources(3, 1, &nullSceneSRV);
		context->PSSetShaderResources(5, 1, &nullSceneSRV);
	}
	ID3D11ShaderResourceView* nullBloodTextures[std::size(bloodTextures)]{};
	context->PSSetShaderResources(
		1, static_cast<UINT>(std::size(nullBloodTextures)), nullBloodTextures);
}

bool PhysicalBlood::SharedTerminalEventConsumerReady() const noexcept
{
	if (!IsEnabled())
		return false;
	return sharedRegistrationReady && sharedTerminalEventCS && waterMixedSourceUAV &&
	       waterCoherentSourceUAV && waterActivityUAV && terminalEventCB &&
	       ownedSplats && ownedSplatState &&
	       ownedSplatFrameCounterUAV && waterLinearSampler &&
	       waterFieldCenterInitialized;
}

void PhysicalBlood::ConsumeSharedTerminalEvents(
	const ScreenSpacePhysicalParticles::Core::GPUEventConsumerContext& a_context)
{
	if (!SharedTerminalEventConsumerReady() || !a_context.events || !a_context.counters ||
		!a_context.dispatchArguments)
		return;

	TerminalEventCB constants{};
	constants.center = waterFieldCenter;
	constants.extent = kWaterFieldExtent;
	constants.impactSizeMultiplier = settings.waterImpactSizeMultiplier;
	constants.impactStrength = settings.waterImpactStrength;
	constants.currentTime = globals::state ? globals::state->timer : 0.0F;
	constants.splatCapacity = allocatedOwnedSplatCapacity;
	constants.rainAge = std::copysign(static_cast<float>(splatRainAge), IsExteriorSplatContext() ? 1.0F : -1.0F);
	auto& heightField = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	ID3D11ShaderResourceView* rainOcclusion = heightField.Ready() ? heightField.OcclusionSRV() : nullptr;
	if (rainOcclusion) {
		const auto center = heightField.Center();
		constants.rainCapture = float4{ center.x, center.y, heightField.HalfExtent(), heightField.TexelSize() };
	}
	terminalEventCB->Update(constants);

	ID3D11Buffer* lifecycle = a_context.lifecycleConstants;
	ID3D11Buffer* terminal = terminalEventCB->CB();
	auto* context = globals::d3d::context;
	context->CSSetConstantBuffers(3, 1, &lifecycle);
	context->CSSetConstantBuffers(7, 1, &terminal);
	context->CSSetShaderResources(0, 1, &a_context.events);
	context->CSSetShaderResources(1, 1, &rainOcclusion);
	ID3D11UnorderedAccessView* uavs[8]{};
	uavs[0] = waterMixedSourceUAV.get();
	uavs[1] = waterActivityUAV.get();
	uavs[2] = ownedSplats->uav.get();
	uavs[3] = ownedSplatState->uav.get();
	uavs[4] = waterCoherentSourceUAV.get();
	uavs[5] = waterTileUAV[currentWaterDensity].get();
	uavs[7] = a_context.counters;
	const std::uint32_t clear[4]{};
	context->ClearUnorderedAccessViewUint(ownedSplatFrameCounterUAV.get(), clear);
	context->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
	context->CSSetShader(sharedTerminalEventCS.get(), nullptr, 0);
	{
		CS_GPU_PASS("PhysicalBlood::TerminalTransfer");
		context->DispatchIndirect(
			a_context.dispatchArguments,
			a_context.dispatchArgumentOffset);
	}
	ID3D11UnorderedAccessView* nullUAVs[8]{};
	context->CSSetUnorderedAccessViews(0, 8, nullUAVs, nullptr);
	ID3D11ShaderResourceView* nullRainOcclusion{};
	context->CSSetShaderResources(1, 1, &nullRainOcclusion);
	QueueWaterActivityReadback(waterActivityEpoch.load(std::memory_order_acquire));
}

void PhysicalBlood::SyncDeferredDepth()
{
	if (!IsEnabled())
		return;
	const bool argumentsReady = std::exchange(deferredDepthArgumentsReady, false);
	if (!std::exchange(deferredDepthWritten, false))
		return;
	auto* context = globals::d3d::context;
	auto& depths = globals::game::renderer->GetDepthStencilData().depthStencils;
	auto& main = depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& terrain = globals::features::terrainBlending;
	context->OMSetRenderTargets(0, nullptr, nullptr);
	{
		CS_GPU_PASS("SSPP::Rendering::PhysicalBlood::DeferredDepthSync");
		if (terrain.loaded && terrain.settings.Enabled) {
			ID3D11ShaderResourceView* source = terrain.depthSRVBackup;
			ID3D11UnorderedAccessView* destinations[]{
				terrain.blendedDepthTexture->uav.get(), terrain.blendedDepthTexture16->uav.get()
			};
			context->CSSetShaderResources(0, 1, &source);
			context->CSSetUnorderedAccessViews(0, 2, destinations, nullptr);
			context->CSSetShader(deferredDepthSyncCS.get(), nullptr, 0);
			const auto& desc = terrain.blendedDepthTexture->desc;
			if (argumentsReady)
				context->DispatchIndirect(ownedSplatDrawArguments.get(), offsetof(OwnedSplatArguments, depthSync));
			else
				context->Dispatch((desc.Width + 15U) / 16U, (desc.Height + 7U) / 8U, 1);
			ID3D11ShaderResourceView* nullSRV{};
			ID3D11UnorderedAccessView* nullUAVs[2]{};
			context->CSSetShaderResources(0, 1, &nullSRV);
			context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
		} else {
			context->CopyResource(Util::AsReal(depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].texture), Util::AsReal(main.texture));
		}
	}
}
