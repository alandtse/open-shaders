#include "PhysicalLeaves.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneShadowBindings.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpacePhysicalParticles/Fields/WindField.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Features/VolumetricShadows.h"
#include "Globals.h"
#include "State.h"
#include "Utils/D3D.h"

#include "../OrthographicHeightField.h"
#include "../Utils/DeferredTargets.h"
#include "../Utils/SettingsUI.h"
#include "Utils/DevBenchUx.h"
#include "Utils/MathUtils.h"
#include <algorithm>

namespace UI = ScreenSpacePhysicalParticles::SettingsUI;

namespace
{
	constexpr float kSkyrimUnitsPerMeter = Util::Units::METERS_TO_GAME_UNIT;
	constexpr float kDebugLeafFieldHalfExtent = 10.0F * kSkyrimUnitsPerMeter;
	constexpr float kLeafFadeStartFraction = 0.8F;
	constexpr std::uint32_t kDebugLeafFieldCount = 1024;
	constexpr float kLeafDefaultRoughness = 0.65F;
	constexpr float kRestitutionScale = 0.62F;
	constexpr float kGroundFriction = 0.38F;
	constexpr std::uint8_t kLeafDefaultNormalPixel[4]{ 128, 128, 255, 255 };
	constexpr std::uint8_t kLeafDefaultRoughnessPixel[4]{
		static_cast<std::uint8_t>(kLeafDefaultRoughness * 255.0F + 0.5F), 0, 0, 255
	};

	namespace Limits
	{
		using Util::IntegerRange;
		using Util::Range;

		constexpr Range kParticleSize{ 2.0F, 32.0F };
		constexpr Range kParticleLifetime{ 1.0F, 120.0F };
		constexpr Range kMassPerArea{ 0.01F, 0.5F };
		constexpr Range kGravity{ 0.0F, 980.0F };
		constexpr Range kDragCoefficient{ 0.0F, 4.0F };
		constexpr Range kPlateResponse{ 0.0F, 3.0F };
		constexpr Range kBounce{ 0.0F, 1.0F };
		constexpr Range kSettleSpeed{ 0.0F, 100.0F };
		constexpr Range kWakeSpeed{ 0.0F, 200.0F };
		constexpr Range kWaterFlowSpeed{ 0.0F, 1000.0F };
		constexpr Range kWindLift{ 0.0F, 5.0F };
		constexpr Range kSurfaceOffset{ 0.0F, 4.0F };
		constexpr Range kMinimumGroundNormalZ{ 0.0F, 1.0F };
		constexpr Range kLeafRangeMeters{ 10.0F, 150.0F };
		constexpr Range kLeavesPerSecond{ 0.0F, 50.0F };
		constexpr Range kShedWindowSeconds{ 0.05F, 5.0F };
		constexpr Range kShedLifetimeSeconds{ 1.0F, 60.0F };
		constexpr IntegerRange kShedLeavesPerTree{ 0, 600 };
		constexpr IntegerRange kGroundLeavesPerTree{ 0, 1500 };
	}

	winrt::com_ptr<ID3D11ShaderResourceView> CreateLeafConstantTexture(
		ID3D11Device* a_device, const std::uint8_t (&a_rgba)[4], const char* a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = 1;
		desc.MipLevels = desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const D3D11_SUBRESOURCE_DATA data{ a_rgba, sizeof(std::uint32_t), 0 };
		winrt::com_ptr<ID3D11Texture2D> texture;
		DX::ThrowIfFailed(a_device->CreateTexture2D(&desc, &data, texture.put()));
		Util::SetResourceName(texture.get(), "%s", a_name);
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		DX::ThrowIfFailed(a_device->CreateShaderResourceView(texture.get(), nullptr, view.put()));
		Util::SetResourceName(view.get(), "%s SRV", a_name);
		return view;
	}
}

class PhysicalLeaves::SharedRenderer final : public ScreenSpacePhysicalParticles::Core::IParticleRenderer
{
public:
	explicit SharedRenderer(PhysicalLeaves& a_owner) noexcept :
		owner(a_owner) {}

	void SetupResources() override { owner.SetupSharedGraphicsResources(); }
	void Reset() override { owner.ResetSharedClientState(); }
	void ClearShaderCache() override
	{
		owner.sharedVertexShader = nullptr;
		owner.sharedPixelShader = nullptr;
		owner.sharedRestingPixelShader = nullptr;
	}
	[[nodiscard]] bool IsReady() const noexcept override { return owner.SharedRendererReady(); }
	void Prepare(const ScreenSpacePhysicalParticles::Core::ParticleRenderContext&) override {}
	void Draw(const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context) override
	{
		owner.DrawSharedParticles(a_context);
	}

private:
	PhysicalLeaves& owner;
};

class PhysicalLeaves::RestingInput final : public ScreenSpacePhysicalParticles::Core::IRestingParticleInputs
{
public:
	explicit RestingInput(PhysicalLeaves& a_owner) noexcept :
		owner(a_owner) {}
	void UpdateRestingInputs(ScreenSpacePhysicalParticles::Core::RestingInputs& a_inputs) override
	{
		a_inputs.wakeSpeed = owner.settings.wakeSpeed;
		a_inputs.flowSpeed = owner.settings.waterFlowSpeed;
		a_inputs.windLift = owner.settings.windLift;
		a_inputs.featureBudget = owner.EffectiveMaximumLeaves();
		if (const auto* player = globals::game::player) {
			const auto position = player->GetPosition();
			const float retireRadius = std::max(
				owner.settings.leafRangeMeters * kSkyrimUnitsPerMeter * kRetireRangeScale,
				ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().HalfExtent());
			a_inputs.retireCenterRadius = float4{ position.x, position.y, position.z, retireRadius };
		}
	}

private:
	PhysicalLeaves& owner;
};

class PhysicalLeaves::CanopyInitializer final : public ScreenSpacePhysicalParticles::Core::INewbornParticleInitializer
{
public:
	explicit CanopyInitializer(PhysicalLeaves& a_owner) :
		owner(a_owner) {}

	void SetupResources() override
	{
		if (!globals::d3d::device || !globals::d3d::context)
			return;
		if (!constants)
			constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Constants>(), "PhysicalLeaves::CanopyNewborn");
		if (!shader)
			shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(
				L"Data\\Shaders\\PhysicalLeaves\\PhysicalLeavesCanopyNewbornCS.hlsl", {}, "cs_5_0", "InitializeMain")));
	}
	void ClearShaderCache() override { shader = nullptr; }
	[[nodiscard]] bool IsReady() const noexcept override { return shader && constants; }

	void Dispatch(const ScreenSpacePhysicalParticles::Core::NewbornInitializationContext& a_context) override
	{
		if (!IsReady() || !a_context.context || !a_context.dispatchArguments)
			return;
		constants->Update(Constants{ owner.canopyInitializerID, owner.settings.minimumGroundNormalZ, owner.settings.particleLifetime, 0 });
		auto* context = a_context.context;
		const auto boundSRVs = a_context.Bind(constants->CB());
		context->CSSetShader(shader.get(), nullptr, 0);
		context->DispatchIndirect(a_context.dispatchArguments, a_context.dispatchArgumentOffset);
		a_context.Unbind(boundSRVs);
	}

private:
	struct alignas(16) Constants
	{
		std::uint32_t initializer;
		float minimumNormalZ;
		float historySeconds;
		float pad;
	};
	static_assert(sizeof(Constants) == 16);
	PhysicalLeaves& owner;
	std::unique_ptr<ConstantBuffer> constants;
	winrt::com_ptr<ID3D11ComputeShader> shader;
};

PhysicalLeaves::PhysicalLeaves() = default;
PhysicalLeaves::~PhysicalLeaves()
{
	RemoveWindObserver();
}

std::uint32_t PhysicalLeaves::EffectiveMaximumLeaves() const noexcept
{
	const auto capacity = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().Capacity();
	if (settings.maximumLeaves == 0U)
		return capacity;
	return std::min(settings.maximumLeaves, capacity);
}

std::pair<std::string, std::vector<std::string>> PhysicalLeaves::GetFeatureSummary()
{
	return {
		T("feature.physical_leaves.aspen_description", "Adds lit, GPU-simulated falling Aspen leaves with wind and player interaction."),
		{ T("feature.physical_leaves.active_grid_feature", "3x3-cell canopy emitters with heightfield-grounded history"),
			T("feature.physical_leaves.airflow_feature", "Force-field wake-up and aerodynamic flight"),
			T("feature.physical_leaves.collision_feature", "Radial/heightfield collision, foot kicks, and finite leaf lifetimes") }
	};
}

void PhysicalLeaves::SetupResources()
{
	if (!globals::features::screenSpacePhysicalParticles.loaded) {
		loaded = false;
		failedLoadedMessage = T("feature.physical_leaves.physical_particles_required", "Physical Leaves requires Physical Particles");
		logger::error("[Physical Leaves] Physical Particles is not loaded");
		return;
	}
	SetupSharedRuntime();
	ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().AddObserver(this);
}

void PhysicalLeaves::SetupSharedGraphicsResources()
{
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	auto* device = globals::d3d::device;
	if (rendererFailed || !device || !globals::d3d::context || !runtime.Ready())
		return;

	try {
		CreateSharedGraphicsResources(device);
		rendererFailed = !HasSharedResources();
		if (rendererFailed)
			logger::error("[PhysicalLeaves] Renderer resources are incomplete; leaves stay off until shaders are reloaded");
	} catch (const std::exception& error) {
		rendererFailed = true;
		logger::error("[PhysicalLeaves] Renderer setup failed: {}", error.what());
	}
}

void PhysicalLeaves::CreateSharedGraphicsResources(ID3D11Device* a_device)
{
	if (!renderCB) {
		renderCB = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<RenderCB>(), "PhysicalLeaves::SharedRenderCB");
	}

	if (!leafTextureSRV) {
		winrt::com_ptr<ID3D11Texture2D> texture;
		const auto textureResult = Util::LoadTextureFromFile(
			a_device, "Data\\Shaders\\PhysicalLeaves\\fxaspenleafanim.dds",
			texture.put(), leafTextureSRV.put());
		if (FAILED(textureResult)) {
			logger::error(
				"[PhysicalLeaves] Failed to load fxaspenleafanim.dds ({:#010x})",
				static_cast<std::uint32_t>(textureResult));
		} else {
			Util::SetResourceName(texture.get(), "PhysicalLeaves::SharedLeafAtlas");
			Util::SetResourceName(leafTextureSRV.get(), "PhysicalLeaves::SharedLeafAtlas SRV");
		}
	}
	if (!leafNormalSRV || !leafRoughnessSRV) {
		std::string loadedCompanions;
		const auto loadLeafCompanion = [&](const char* a_fileName,
										   winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
										   const std::uint8_t (&a_default)[4],
										   const char* a_resourceName) {
			const auto path = std::filesystem::path{ "Data\\Shaders\\PhysicalLeaves" } / a_fileName;
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> loaded;
			if (std::filesystem::exists(path) &&
				SUCCEEDED(Util::LoadTextureFromFile(a_device, path, texture.put(), loaded.put()))) {
				Util::SetResourceName(texture.get(), "%s", a_resourceName);
				Util::SetResourceName(loaded.get(), "%s SRV", a_resourceName);
				a_srv = std::move(loaded);
				if (!loadedCompanions.empty())
					loadedCompanions += ", ";
				loadedCompanions += a_fileName;
				return true;
			}
			a_srv = CreateLeafConstantTexture(a_device, a_default, a_resourceName);
			return false;
		};
		bool normalFromFile = false;
		bool roughnessFromFile = false;
		if (!leafNormalSRV)
			normalFromFile = loadLeafCompanion("fxaspenleafanim_n.dds", leafNormalSRV,
				kLeafDefaultNormalPixel, "PhysicalLeaves::SharedLeafNormal");
		if (!leafRoughnessSRV)
			roughnessFromFile = loadLeafCompanion("fxaspenleafanim_r.dds", leafRoughnessSRV,
				kLeafDefaultRoughnessPixel, "PhysicalLeaves::SharedLeafRoughness");
		leafCompanionsLoaded = normalFromFile && roughnessFromFile;
		logger::info("[PhysicalLeaves] Leaf companion textures loaded: {}",
			loadedCompanions.empty() ? "none (using constant fallbacks)" : loadedCompanions);
	}
	if (!leafSampler) {
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(a_device->CreateSamplerState(&samplerDesc, leafSampler.put()));
		Util::SetResourceName(leafSampler.get(), "PhysicalLeaves::SharedLeafSampler");
	}
	if (!blendState) {
		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].BlendEnable = true;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(a_device->CreateBlendState(&blendDesc, blendState.put()));
		Util::SetResourceName(blendState.get(), "PhysicalLeaves::SharedBlendState");
	}
	if (!restingBlendState) {
		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(a_device->CreateBlendState(&blendDesc, restingBlendState.put()));
		Util::SetResourceName(restingBlendState.get(), "PhysicalLeaves::RestingBlendState");
	}
	if (!depthState) {
		D3D11_DEPTH_STENCIL_DESC depthDesc{};
		depthDesc.DepthEnable = true;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depthDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		DX::ThrowIfFailed(a_device->CreateDepthStencilState(&depthDesc, depthState.put()));
		Util::SetResourceName(depthState.get(), "PhysicalLeaves::SharedDepthState");
	}
	if (!rasterizerState) {
		D3D11_RASTERIZER_DESC rasterDesc{};
		rasterDesc.FillMode = D3D11_FILL_SOLID;
		rasterDesc.CullMode = D3D11_CULL_NONE;
		rasterDesc.DepthClipEnable = true;
		DX::ThrowIfFailed(a_device->CreateRasterizerState(
			&rasterDesc, rasterizerState.put()));
		Util::SetResourceName(
			rasterizerState.get(), "PhysicalLeaves::SharedRasterizerState");
	}
	EnsureSharedShaders();
}

void PhysicalLeaves::EnsureSharedShaders()
{
	if (canopyInitializer)
		canopyInitializer->SetupResources();
	if (!sharedVertexShader) {
		sharedVertexShader.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(
			L"Data\\Shaders\\PhysicalLeaves\\PhysicalLeavesShared.hlsl",
			{ { "VSHADER", "" } },
			"vs_5_0",
			"VSMain")));
	}
	if (!sharedPixelShader || !sharedRestingPixelShader) {
		std::vector<std::pair<const char*, const char*>> defines{ { "PSHADER", "" } };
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
		if (!sharedPixelShader) {
			sharedPixelShader.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
				L"Data\\Shaders\\PhysicalLeaves\\PhysicalLeavesShared.hlsl",
				defines,
				"ps_5_0",
				"PSMain")));
		}
		if (!sharedRestingPixelShader) {
			defines.emplace_back("DEFERRED_RESTING", "");
			sharedRestingPixelShader.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(
				L"Data\\Shaders\\PhysicalLeaves\\PhysicalLeavesShared.hlsl",
				defines,
				"ps_5_0",
				"PSMain")));
		}
	}
}

bool PhysicalLeaves::SharedRendererReady() const noexcept
{
	if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !settings.aspenEnabled)
		return false;
	return HasSharedResources();
}

bool PhysicalLeaves::HasSharedResources() const noexcept
{
	return renderCB && leafTextureSRV && leafSampler && sharedVertexShader &&
	       sharedPixelShader && sharedRestingPixelShader &&
	       blendState && restingBlendState && depthState && rasterizerState;
}

void PhysicalLeaves::SetupSharedRuntime()
{
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	if (!sharedRenderer)
		sharedRenderer = std::make_unique<SharedRenderer>(*this);
	if (!restingInput)
		restingInput = std::make_unique<RestingInput>(*this);
	if (!canopyInitializer)
		canopyInitializer = std::make_unique<CanopyInitializer>(*this);
	sharedOwnerFeature = runtime.RegisterFeature("PhysicalLeaves");
	canopyInitializerID = runtime.RegisterNewbornInitializer("PhysicalLeaves.CanopyHistory",
		{ "Physical Leaves canopy history", "PhysicalLeaves::CanopyHistory" }, canopyInitializer.get());

	sharedGroundedList = runtime.RegisterPersistentList(
		{
			"PhysicalLeaves.Resting",
			sharedOwnerFeature,
			0.0F,
			0U,
			ScreenSpacePhysicalParticles::Core::BuiltinMaintenancePolicy::kResting,
			static_cast<std::uint32_t>(ScreenSpacePhysicalParticles::Core::CollisionQueryPolicy::kWaterHeightField),
		},
		restingInput.get());

	ScreenSpacePhysicalParticles::Core::RenderClassDesc rendererDesc{};
	rendererDesc.name = "Physical leaves";
	rendererDesc.stage = ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPreDecal;
	rendererDesc.drawOrder = 50U;
	rendererDesc.vertexCountPerInstance = 4U;
	rendererDesc.cullRadiusScale = 1.5F;
	rendererDesc.maximumDistance = 0.0F;
	rendererDesc.cullingFlags = static_cast<std::uint32_t>(
		ScreenSpacePhysicalParticles::Core::RenderCullFlags::kFrustum);
	rendererDesc.drawProfilerName = "PhysicalLeaves::ParticleRender";
	sharedRenderClass = runtime.RegisterRenderer(
		"PhysicalLeaves.Leaf",
		rendererDesc,
		sharedRenderer.get());
	ConfigureSharedRuntime();
	SetupSharedGraphicsResources();
	logger::info(
		"[PhysicalLeaves] SSPP adapter registered: owner={:08X}, profile={}, template={}, persistentList={}, renderClass={}, capacity={}",
		sharedOwnerFeature,
		sharedSimulationProfile,
		sharedParticleTemplate,
		sharedGroundedList.index,
		sharedRenderClass,
		runtime.Capacity());
}

void PhysicalLeaves::ConfigureSharedRuntime()
{
	sharedConfigured = false;
	if (!sharedGroundedList.Valid() ||
		sharedRenderClass == ScreenSpacePhysicalParticles::Core::kInvalidRoute)
		return;
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	using namespace ScreenSpacePhysicalParticles::Core;

	SimulationProfileGPU simulation{};
	simulation.acceleration = float3{ 0.0F, 0.0F, -settings.gravity };
	simulation.aerodynamicDragCoefficient = settings.dragCoefficient;
	simulation.massPerArea = settings.massPerArea;
	simulation.plateResponse = settings.plateResponse;
	simulation.materialDensity = 500.0F;
	simulation.restitution = settings.bounce * kRestitutionScale;
	simulation.friction = kGroundFriction;
	simulation.settleSpeed = settings.settleSpeed;
	simulation.surfaceOffset = settings.surfaceOffset;
	simulation.collisionMask = static_cast<std::uint32_t>(CollisionChannel::kWorldSolid) |
	                           static_cast<std::uint32_t>(CollisionChannel::kWater) | static_cast<std::uint32_t>(CollisionChannel::kPlayer);
	simulation.queryPolicy =
		static_cast<std::uint32_t>(CollisionQueryPolicy::kRadialDepth) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kSolidHeightField) |
		static_cast<std::uint32_t>(CollisionQueryPolicy::kWaterHeightField) | static_cast<std::uint32_t>(CollisionQueryPolicy::kActorCapsules);
	simulation.simulationClass = static_cast<std::uint32_t>(SimulationClass::kWorldWater);
	sharedSimulationProfile = runtime.RegisterSimulationProfile(
		"PhysicalLeaves.Flight", simulation);
	if (sharedSimulationProfile == kInvalidRoute)
		return;

	CollisionRuleGPU worldRule{};
	worldRule.response = static_cast<std::uint32_t>(CollisionResponse::kSettle);
	worldRule.destinationListID = sharedGroundedList.index;
	worldRule.restitutionOverride = settings.bounce * kRestitutionScale;
	worldRule.frictionOverride = kGroundFriction;
	worldRule.collisionRadiusScale = 0.0F;
	worldRule.minimumSettleNormalZ = settings.minimumGroundNormalZ;
	worldRule.flags = static_cast<std::uint32_t>(CollisionRuleFlags::kSettleNormalSpeed);
	runtime.SetCollisionRule(
		sharedSimulationProfile, CollisionChannel::kWorldSolid, worldRule);

	CollisionRuleGPU waterRule = worldRule;
	waterRule.restitutionOverride = 0;
	waterRule.frictionOverride = 1;
	waterRule.minimumSettleNormalZ = 0;
	waterRule.flags = 0;
	runtime.SetCollisionRule(sharedSimulationProfile, CollisionChannel::kWater, waterRule);
	CollisionRuleGPU actorRule{};
	actorRule.response = static_cast<std::uint32_t>(CollisionResponse::kBounce);
	runtime.SetCollisionRule(sharedSimulationProfile, CollisionChannel::kPlayer, actorRule);
	static_cast<void>(runtime.SetFeatureLiveParticleBudget(sharedOwnerFeature, settings.maximumLeaves));

	ParticleTemplateGPU particleTemplate{};
	particleTemplate.simulationProfile = sharedSimulationProfile;
	particleTemplate.renderClass = sharedRenderClass;
	particleTemplate.lifecyclePhase = static_cast<std::uint32_t>(
		LifecyclePhase::kPersistent);
	particleTemplate.persistentListID = sharedGroundedList.index;
	particleTemplate.customInitialization = canopyInitializerID;
	particleTemplate.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kProjectToWorldSolid);
	sharedParticleTemplate = runtime.RegisterParticleTemplate(
		"PhysicalLeaves.StandaloneField", particleTemplate);
	if (sharedParticleTemplate == kInvalidRoute)
		return;
	canopyHistoryTemplate = runtime.RegisterParticleTemplate("PhysicalLeaves.CanopyHistory", particleTemplate);
	particleTemplate.customInitialization = kInvalidRoute;
	particleTemplate.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kDirect);
	particleTemplate.lifecyclePhase = static_cast<std::uint32_t>(LifecyclePhase::kDynamic);
	particleTemplate.persistentListID = kInvalidRoute;
	aspenParticleTemplate = runtime.RegisterParticleTemplate("PhysicalLeaves.Aspen", particleTemplate);
	EmissionProfileGPU emission{};
	emission.initialSpeed = { { 8.0F, 24.0F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	emission.horizontalAngleDegrees = emission.verticalAngleDegrees = { { -35.0F, 35.0F }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	emission.radius = { { settings.particleSize * kRadiusVariationMinimum, settings.particleSize * kRadiusVariationMaximum }, static_cast<std::uint32_t>(DistributionType::kUniform), 1.0F };
	emission.lifetime = { { settings.particleLifetime, settings.particleLifetime }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	emission.opacity = { { 1, 1 }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F };
	emission.generalScalar = 0.0F;
	emission.spawnShape = static_cast<std::uint32_t>(EmitterShape::kBox);
	aspenEmissionProfile = runtime.RegisterEmissionProfile("PhysicalLeaves.AspenFall", emission);
	aspenDirty = true;
	sharedConfigured = aspenParticleTemplate != kInvalidRoute && aspenEmissionProfile != kInvalidRoute &&
	                   canopyHistoryTemplate != kInvalidRoute && canopyInitializerID != kInvalidRoute;
	if (sharedConfigured)
		InstallWindObserver();
}

bool PhysicalLeaves::QueueDebugLeafField() noexcept
{
	if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !settings.aspenEnabled)
		return false;
	using namespace ScreenSpacePhysicalParticles::Core;
	auto& runtime = ParticleRuntime::GetSingleton();
	auto* player = globals::game::player;
	if (!runtime.Ready() || !sharedConfigured || !player ||
		sharedOwnerFeature == kInvalidRoute ||
		sharedParticleTemplate == kInvalidRoute) {
		return false;
	}

	const auto playerPosition = player->GetPosition();
	const auto fieldZ = playerPosition.z + settings.surfaceOffset;
	BurstRequestGPU request{};
	request.origin = float3{ playerPosition.x, playerPosition.y, fieldZ };
	request.forward = float3{ 0.0F, 1.0F, 0.0F };
	request.right = float3{ 1.0F, 0.0F, 0.0F };
	request.vertical = float3{ 0.0F, 0.0F, 1.0F };
	request.seed = 0x1EAFC001U ^ (++debugLeafFieldSequence * 0x9E3779B9U);
	request.count = kDebugLeafFieldCount;
	request.particleTemplate = sharedParticleTemplate;
	request.initialSpeed = {
		{ 0.0F, 0.0F }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F
	};
	request.horizontalAngleDegrees = request.initialSpeed;
	request.verticalAngleDegrees = request.initialSpeed;
	request.lifetime = {
		{ settings.particleLifetime, settings.particleLifetime },
		static_cast<std::uint32_t>(DistributionType::kConstant),
		1.0F
	};
	request.radius = {
		{ settings.particleSize * kRadiusVariationMinimum, settings.particleSize * kRadiusVariationMaximum },
		static_cast<std::uint32_t>(DistributionType::kUniform),
		1.0F
	};
	request.opacity = {
		{ 1.0F, 1.0F }, static_cast<std::uint32_t>(DistributionType::kConstant), 1.0F
	};
	request.priority = 100U;
	request.generalScalar = 1.0F;
	request.ownerFeature = sharedOwnerFeature;
	request.spawnBoundsMin = float3{
		playerPosition.x - kDebugLeafFieldHalfExtent,
		playerPosition.y - kDebugLeafFieldHalfExtent,
		fieldZ
	};
	request.spawnBoundsMax = float3{
		playerPosition.x + kDebugLeafFieldHalfExtent,
		playerPosition.y + kDebugLeafFieldHalfExtent,
		fieldZ
	};
	request.spawnShape = static_cast<std::uint32_t>(EmitterShape::kBox);
	request.spawnPlacement = static_cast<std::uint32_t>(SpawnPlacement::kProjectToWorldSolid);
	request.trajectoryPolicy = static_cast<std::uint32_t>(
		EmissionTrajectoryPolicy::kBoundedIndependent);
	if (!runtime.QueueBurst(request))
		return false;

	++debugLeafFieldSpawnCount;
	logger::info(
		"[PhysicalLeaves] Queued standalone debug field: count={}, center=({:.1f}, {:.1f}, {:.1f}), extent={}m x {}m",
		request.count,
		request.origin.x,
		request.origin.y,
		request.origin.z,
		20,
		20);
	return true;
}

void PhysicalLeaves::ResetSharedRuntimeState()
{
	RemoveWindObserver();
	{
		std::lock_guard lock(shedMutex);
		pendingSheds.clear();
	}
	StopAspenEmitters();
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	if (sharedOwnerFeature != ScreenSpacePhysicalParticles::Core::kInvalidRoute)
		static_cast<void>(runtime.RequestFeatureDrain(sharedOwnerFeature));
	ResetSharedClientState();
}

void PhysicalLeaves::ResetSharedClientState()
{
	aspenEmitters.clear();
	aspenCells.clear();
	groundCoverTimes.clear();
	aspenCell = 0;
	canopyHistoryRequested = 0;
	lastPlayerSampleSeconds = -1.0;
	aspenDirty = true;
	sharedConfigured = false;
	leavesActive = false;
	lastWorldspaceKey = 0U;
	debugLeafFieldSpawnCount = 0U;
	debugLeafFieldSequence = 0U;
	hasPreDecalContext = false;
}

void PhysicalLeaves::DrawSharedParticles(
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context)
{
	cachedPreDecalContext = a_context;
	hasPreDecalContext = true;
	DrawSharedParticlesPass(a_context, true);
}

void PhysicalLeaves::OnStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage)
{
	if (a_stage != ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPostComposite ||
		!std::exchange(hasPreDecalContext, false))
		return;
	CS_GPU_PASS("SSPP::Rendering::PhysicalLeaves::Airborne");
	if (auto* context = cachedPreDecalContext.context) {
		ID3D11ShaderResourceView* srvs[]{
			cachedPreDecalContext.positionAge,
			cachedPreDecalContext.velocityLifetime,
			cachedPreDecalContext.appearance,
			cachedPreDecalContext.metadata,
			cachedPreDecalContext.contactData,
			cachedPreDecalContext.visibleParticleIDs
		};
		context->VSSetShaderResources(0, 6, srvs);
		context->VSSetConstantBuffers(12, 1, &cachedPreDecalContext.gamePerFrameConstants);
		if (cachedPreDecalContext.stereoConstants) {
			context->VSSetConstantBuffers(13, 1, &cachedPreDecalContext.stereoConstants);
			context->PSSetConstantBuffers(13, 1, &cachedPreDecalContext.stereoConstants);
		}
		DrawSharedParticlesPass(cachedPreDecalContext, false);
		ID3D11ShaderResourceView* nullSRVs[6]{};
		context->VSSetShaderResources(0, 6, nullSRVs);
	}
}

void PhysicalLeaves::DrawSharedParticlesPass(
	const ScreenSpacePhysicalParticles::Core::ParticleRenderContext& a_context,
	bool a_deferredResting)
{
	if (!SharedRendererReady() || !a_context.context)
		return;
	auto* renderer = globals::game::renderer;
	if (!renderer || !globals::deferred)
		return;
	const auto mainTarget = globals::deferred->forwardRenderTargets[0];
	auto& targets = renderer->GetRuntimeData().renderTargets;
	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	ID3D11DepthStencilView* dsv =
		Util::AsReal(depth.readOnlyViews[0] ? depth.readOnlyViews[0] : depth.views[0]);

	auto* context = a_context.context;
	if (a_deferredResting) {
		ID3D11RenderTargetView* rtvs[ScreenSpacePhysicalParticles::kDeferredTargetCount];
		if (!dsv ||
			!ScreenSpacePhysicalParticles::GetDeferredTargetViews(targets, mainTarget, rtvs))
			return;
		context->OMSetRenderTargets(static_cast<UINT>(std::size(rtvs)), rtvs, dsv);
	} else {
		ID3D11RenderTargetView* rtv = Util::AsReal(targets[mainTarget].RTV);
		if (!rtv)
			return;
		context->OMSetRenderTargets(1, &rtv, dsv);
	}
	auto resolution = globals::state->screenSize;
	resolution = Util::ConvertToDynamic(resolution, true);
	const D3D11_VIEWPORT viewport{
		0.0F, 0.0F, resolution.x, resolution.y, 0.0F, 1.0F
	};
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterizerState.get());
	context->OMSetBlendState(
		a_deferredResting ? restingBlendState.get() : blendState.get(), nullptr, 0xFFFFFFFFU);
	context->OMSetDepthStencilState(depthState.get(), 0);
	ID3D11Buffer* nullVertexBuffer{};
	UINT stride{};
	UINT offset{};
	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(
		0, 1, &nullVertexBuffer, &stride, &offset);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	RenderCB renderConstants{};
	renderConstants.debugWhiteQuads = settings.debugWhiteQuads ? 1U : 0U;
	renderConstants.visibleSegmentBase = a_context.visibleSegmentBase;
	renderConstants.particleCapacity = a_context.particleCapacity;
	renderConstants.sceneGammaTarget = a_context.sceneGammaTarget;
	renderConstants.proceduralLeafDetail = settings.proceduralLeafDetail && !leafCompanionsLoaded ? 1U : 0U;
	renderConstants.fadeEndDistance = settings.leafRangeMeters * kSkyrimUnitsPerMeter;
	renderConstants.fadeStartDistance = renderConstants.fadeEndDistance * kLeafFadeStartFraction;
	renderConstants.drawStage = a_deferredResting ? 0U : 1U;
	renderCB->Update(renderConstants);
	ID3D11Buffer* renderConstantsBuffer = renderCB->CB();
	context->VSSetConstantBuffers(0, 1, &renderConstantsBuffer);
	context->PSSetConstantBuffers(0, 1, &renderConstantsBuffer);
	context->PSSetConstantBuffers(12, 1, &a_context.gamePerFrameConstants);
	ID3D11Buffer* lighting[]{
		globals::state->sharedDataCB ? globals::state->sharedDataCB->CB() : nullptr,
		globals::state->featureDataCB ? globals::state->featureDataCB->CB() : nullptr
	};
	context->PSSetConstantBuffers(5, 2, lighting);
	ScreenSpacePhysicalParticles::BindSceneShadowResources(context);
	context->VSSetShaderResources(6, 1, &a_context.auxiliaryState);
	ID3D11ShaderResourceView* leafTextures[]{
		leafTextureSRV.get(), leafNormalSRV.get(), leafRoughnessSRV.get()
	};
	context->PSSetShaderResources(2, 3, leafTextures);
	if (globals::features::ibl.loaded)
		globals::features::ibl.BindDynamicTextures(context);
	if (globals::features::skylighting.loaded)
		globals::features::skylighting.BindProbeResources(context);
	ID3D11SamplerState* sampler = leafSampler.get();
	context->PSSetSamplers(0, 1, &sampler);
	context->VSSetShader(sharedVertexShader.get(), nullptr, 0);
	context->PSSetShader(
		a_deferredResting ? sharedRestingPixelShader.get() : sharedPixelShader.get(),
		nullptr,
		0);
	a_context.DrawInstancedIndirect();
	ID3D11ShaderResourceView* nullAuxiliary{};
	context->VSSetShaderResources(6, 1, &nullAuxiliary);
	ID3D11ShaderResourceView* nullTextures[3]{};
	context->PSSetShaderResources(2, 3, nullTextures);
}

void PhysicalLeaves::EarlyPrepass()
{
	if (!globals::features::screenSpacePhysicalParticles.IsEnabled() || !settings.aspenEnabled) {
		if (leavesActive || !aspenEmitters.empty())
			ResetSharedRuntimeState();
		return;
	}
	if (resetPending.exchange(false, std::memory_order_acq_rel))
		ResetSharedRuntimeState();
	auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
	if (!runtime.Ready() || !sharedGroundedList.Valid() ||
		sharedRenderClass == ScreenSpacePhysicalParticles::Core::kInvalidRoute)
		return;

	const auto* player = globals::game::player;
	const auto* cell = player ? player->GetParentCell() : nullptr;
	const auto* worldspace = cell ? cell->GetRuntimeData().worldSpace : nullptr;
	const auto worldspaceKey = worldspace ?
	                               worldspace->GetFormID() :
	                               (cell ? cell->GetFormID() | 0x80000000U : 0U);
	if (lastWorldspaceKey == 0U) {
		lastWorldspaceKey = worldspaceKey;
	} else if (worldspaceKey != lastWorldspaceKey) {
		ResetSharedRuntimeState();
		lastWorldspaceKey = worldspaceKey;
	}

	if (!SharedRendererReady())
		SetupSharedGraphicsResources();
	if (rendererFailed) {
		if (leavesActive)
			ResetSharedRuntimeState();
		return;
	}
	if (!sharedConfigured)
		ConfigureSharedRuntime();
	leavesActive = true;
	UpdateAspenEmitters();
}

void PhysicalLeaves::ClearShaderCache()
{
	rendererFailed = false;
	sharedVertexShader = nullptr;
	sharedPixelShader = nullptr;
	sharedRestingPixelShader = nullptr;
	if (canopyInitializer)
		canopyInitializer->ClearShaderCache();
}

void PhysicalLeaves::OnRuntimeReset()
{
	resetPending.store(true, std::memory_order_release);
}

void PhysicalLeaves::DrawSettings()
{
	static int page = 0;
	const std::array pages{ T("feature.physical_leaves.emission", "Emission"), T("feature.physical_leaves.physics", "Physics"), UI::DeveloperPage(T("feature.physical_leaves.diagnostics", "Diagnostics")) };
	UI::Pages("##LeafSettings", page, pages);
	ImGui::Separator();
	bool reseed = false;
	bool reconfigure = false;
	if (page == 0) {
		if (UI::Checkbox(T("feature.physical_leaves.enable_active_grid_aspen", "Enable physical leaves"), &settings.aspenEnabled))
			StopAspenEmitters();
		Util::AddTooltip(T("feature.physical_leaves.active_grid_tooltip", "Enables leaf fall from TreeAspen01 through TreeAspen06 in nearby loaded cells."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.particle_size", "Leaf half-size"), &settings.particleSize, Limits::kParticleSize.minimum, Limits::kParticleSize.maximum, "%.1f");
		Util::AddTooltip(T(
			"feature.physical_leaves.particle_size_tooltip",
			"Leaf half-width in world units, varied by 20%."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.total_leaf_lifetime", "Total leaf lifetime"), &settings.particleLifetime, Limits::kParticleLifetime.minimum, Limits::kParticleLifetime.maximum, "%.1f s");
		Util::AddTooltip(T(
			"feature.physical_leaves.lifetime_tooltip",
			"Seconds from birth through flight, ground rest and water drift. Ground cover laid under trees lasts ten minutes."));
		UI::Checkbox(T("feature.physical_leaves.procedural_leaf_detail", "Procedural leaf detail"), &settings.proceduralLeafDetail);
		Util::AddTooltip(T("feature.physical_leaves.procedural_leaf_detail_tooltip", "Adds crinkle, cupping and colour mottling to leaves when the leaf atlas has no normal or roughness maps."));
		if (UI::Checkbox(T("feature.physical_leaves.continuous_fall_debug", "Continuous fall (debug)"), &settings.continuousFall))
			StopAspenEmitters();
		Util::AddTooltip(T("feature.physical_leaves.continuous_fall_debug_tooltip", "Debug: trees shed leaves constantly. Off by default; leaves normally fall only from disturbances."));
		UI::Checkbox(T("feature.physical_leaves.event_shedding", "Event shedding"), &settings.eventShedding);
		Util::AddTooltip(T("feature.physical_leaves.event_shedding_tooltip", "Trees shed a burst of leaves when wind disturbances pass nearby or the player brushes through them."));
		if (settings.eventShedding) {
			int shedLeaves = static_cast<int>(settings.shedLeavesPerTree);
			ImGui::TextWrapped("%s", T("feature.physical_leaves.shed_leaves_per_tree", "Leaves per shed"));
			ImGui::SetNextItemWidth(-1);
			if (UI::SliderInt("##ShedLeaves", &shedLeaves, Limits::kShedLeavesPerTree.minimum, Limits::kShedLeavesPerTree.maximum, "%d", ImGuiSliderFlags_AlwaysClamp))
				settings.shedLeavesPerTree = static_cast<std::uint32_t>(shedLeaves);
			Util::AddTooltip(T("feature.physical_leaves.shed_leaves_per_tree_tooltip", "Leaves released by one tree per disturbance, scaled by tree height and disturbance strength."));
			ImGui::TextWrapped("%s", T("feature.physical_leaves.shed_window", "Shed burst window (s)"));
			ImGui::SetNextItemWidth(-1);
			UI::SliderFloat("##ShedWindow", &settings.shedWindowSeconds, Limits::kShedWindowSeconds.minimum, Limits::kShedWindowSeconds.maximum, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.physical_leaves.shed_window_tooltip", "How long the whole burst takes to leave the canopy. Shorter reads as one impact, longer as a gentle release."));
			ImGui::TextWrapped("%s", T("feature.physical_leaves.shed_lifetime", "Shed leaf lifetime (s)"));
			ImGui::SetNextItemWidth(-1);
			UI::SliderFloat("##ShedLifetime", &settings.shedLifetimeSeconds, Limits::kShedLifetimeSeconds.minimum, Limits::kShedLifetimeSeconds.maximum, "%.0f s", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.physical_leaves.shed_lifetime_tooltip", "Lifetime of leaves released by a disturbance, so a shed clears instead of lingering."));
		}
		if (settings.continuousFall) {
			ImGui::TextWrapped("%s", T("feature.physical_leaves.emission_rate_per_1024_unit_tree_height", "Emission rate (per 1024-unit tree height)"));
			ImGui::SetNextItemWidth(-1);
			aspenDirty |= UI::SliderFloat("##AspenRate", &settings.leavesPerSecond, Limits::kLeavesPerSecond.minimum, Limits::kLeavesPerSecond.maximum, "%.1f", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.physical_leaves.emission_rate_tooltip", "Leaves per second for a 1024-unit-tall tree, scaled by tree height."));
		}
		aspenDirty |= UI::SliderFloat(T("feature.physical_leaves.leaf_range", "Leaf range (m)"), &settings.leafRangeMeters, Limits::kLeafRangeMeters.minimum, Limits::kLeafRangeMeters.maximum, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_leaves.leaf_range_tooltip", "Trees farther than this horizontal distance from the player drop no leaves and release their emitters."));
		int groundLeaves = static_cast<int>(settings.groundLeavesPerTree);
		ImGui::TextWrapped("%s", T("feature.physical_leaves.ground_leaves_per_tree", "Ground leaves per tree"));
		ImGui::SetNextItemWidth(-1);
		if (UI::SliderInt("##GroundLeaves", &groundLeaves, Limits::kGroundLeavesPerTree.minimum, Limits::kGroundLeavesPerTree.maximum, "%d", ImGuiSliderFlags_AlwaysClamp)) {
			if (settings.groundLeavesPerTree == 0U)
				for (auto& emitter : aspenEmitters)
					emitter.historyPending = true;
			settings.groundLeavesPerTree = static_cast<std::uint32_t>(groundLeaves);
		}
		Util::AddTooltip(T("feature.physical_leaves.ground_leaves_per_tree_tooltip", "Leaves each tree lays on the ground once per visit, scaled by tree height."));
		int maxLeaves = static_cast<int>(settings.maximumLeaves);
		ImGui::TextWrapped("%s", T("feature.physical_leaves.maximum_live_leaves", "Maximum live leaves"));
		ImGui::SetNextItemWidth(-1);
		if (UI::SliderInt("##MaxLeaves", &maxLeaves, 0, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity,
				maxLeaves == 0 ? T("feature.physical_leaves.global_capacity", "Global capacity") : "%d", ImGuiSliderFlags_AlwaysClamp)) {
			settings.maximumLeaves = maxLeaves;
			reconfigure = true;
		}
		Util::AddTooltip(T("feature.physical_leaves.maximum_leaves_tooltip", "Maximum live leaves, including grounded leaves. Zero uses the shared Physical Particles capacity."));

		int maxTrees = static_cast<int>(settings.maximumAspens);
		ImGui::TextWrapped("%s", T("feature.physical_leaves.maximum_tree_emitters", "Maximum tree emitters"));
		ImGui::SetNextItemWidth(-1);
		if (UI::SliderInt("##MaxAspens", &maxTrees, 1, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaxPersistentEmitters, "%d", ImGuiSliderFlags_AlwaysClamp)) {
			settings.maximumAspens = maxTrees;
			aspenDirty = true;
		}
		Util::AddTooltip(T("feature.physical_leaves.active_grid_cap_tooltip", "Maximum number of nearby trees emitting leaves. Selects the closest trees."));
	}
	if (page == 1) {
		ImGui::SeparatorText(T("feature.physical_leaves.ground_cover", "Ground cover"));
		const bool surfaceOffsetChanged = UI::SliderFloat(T("feature.physical_leaves.surface_offset", "Surface offset"), &settings.surfaceOffset, Limits::kSurfaceOffset.minimum, Limits::kSurfaceOffset.maximum, "%.2f");
		reseed |= surfaceOffsetChanged;
		reconfigure |= surfaceOffsetChanged;
		Util::AddTooltip(T(
			"feature.physical_leaves.surface_offset_tooltip",
			"Lifts resting leaves above the surface to prevent depth fighting. Changing it reseeds leaves."));
		const bool minimumNormalChanged = UI::SliderFloat(T("feature.physical_leaves.minimum_ground_normal", "Minimum upward slope"), &settings.minimumGroundNormalZ, Limits::kMinimumGroundNormalZ.minimum, Limits::kMinimumGroundNormalZ.maximum, "%.2f");
		reseed |= minimumNormalChanged;
		reconfigure |= minimumNormalChanged;
		Util::AddTooltip(T(
			"feature.physical_leaves.minimum_ground_normal_tooltip",
			"Minimum upward surface-normal component. Higher values reject steeper slopes."));
		ImGui::SeparatorText(T("feature.physical_leaves.flight_physics", "Flight physics"));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.gravity", "Gravity"), &settings.gravity, Limits::kGravity.minimum, Limits::kGravity.maximum, "%.0f");
		Util::AddTooltip(T(
			"feature.physical_leaves.gravity_tooltip",
			"Downward acceleration in world units per second squared."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.aerodynamic_drag_coefficient", "Aerodynamic drag coefficient"), &settings.dragCoefficient, Limits::kDragCoefficient.minimum, Limits::kDragCoefficient.maximum, "%.2f");
		Util::AddTooltip(T("feature.physical_leaves.drag_response_tooltip", "Higher values increase airflow response."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.airflow_tumbling", "Airflow tumbling"), &settings.plateResponse, Limits::kPlateResponse.minimum, Limits::kPlateResponse.maximum, "%.2f");
		Util::AddTooltip(T("feature.physical_leaves.airflow_tumbling_tooltip", "Strength of aerodynamic lift, alignment and tumbling. Zero uses isotropic drag."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.mass_per_area", "Mass per area"), &settings.massPerArea, Limits::kMassPerArea.minimum, Limits::kMassPerArea.maximum, "%.3f kg/m2");
		Util::AddTooltip(T("feature.physical_leaves.mass_per_area_tooltip", "Mass per projected area. Lower values increase wind response."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.bounce", "Ground bounce"), &settings.bounce, Limits::kBounce.minimum, Limits::kBounce.maximum, "%.2f");
		Util::AddTooltip(T(
			"feature.physical_leaves.bounce_tooltip",
			"Fraction of normal velocity retained on impact."));
		reconfigure |= UI::SliderFloat(T("feature.physical_leaves.settle_speed", "Settle speed"), &settings.settleSpeed, Limits::kSettleSpeed.minimum, Limits::kSettleSpeed.maximum, "%.1f");
		Util::AddTooltip(T("feature.physical_leaves.normal_settle_speed_tooltip", "Leaves rest when their rebound speed falls below this value."));
		ImGui::SeparatorText(T("feature.physical_leaves.water_drift", "Water drift"));
		ImGui::TextWrapped("%s", T("feature.physical_leaves.water_flow_speed", "Water flow speed"));
		ImGui::SetNextItemWidth(-1);
		UI::SliderFloat("##LeafWaterFlowSpeed", &settings.waterFlowSpeed, Limits::kWaterFlowSpeed.minimum, Limits::kWaterFlowSpeed.maximum, "%.0f units/s", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_leaves.water_flow_speed_tooltip", "Drift speed at full water-flow strength."));
		ImGui::SeparatorText(T("feature.physical_leaves.airflow_wake_up", "Airflow wake-up"));
		UI::SliderFloat(T("feature.physical_leaves.minimum_wake_speed", "Minimum wake speed"), &settings.wakeSpeed, Limits::kWakeSpeed.minimum, Limits::kWakeSpeed.maximum, "%.1f");
		Util::AddTooltip(T("feature.physical_leaves.wake_speed_tooltip", "Minimum launch speed required for wind to lift a resting leaf."));
		UI::SliderFloat(T("feature.physical_leaves.surface_lift", "Surface lift"), &settings.windLift, Limits::kWindLift.minimum, Limits::kWindLift.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_leaves.supported_lift_tooltip", "Takeoff strength when airflow can overcome the leaf's weight."));
	}
	if (page == 2) {
		ImGui::BeginDisabled(!sharedConfigured ||
							 sharedParticleTemplate == ScreenSpacePhysicalParticles::Core::kInvalidRoute);
		if (ImGui::Button(T(
				"feature.physical_leaves.spawn_debug_field",
				"Spawn leaf test field"))) {
			if (!QueueDebugLeafField())
				logger::warn("[PhysicalLeaves] SSPP rejected the standalone debug field");
		}
		ImGui::EndDisabled();
		Util::AddTooltip(T(
			"feature.physical_leaves.spawn_debug_field_tooltip",
			"Queues 1,024 leaves in a flat 20-by-20-meter square centered at the player's current base height."));
		if (ImGui::Button(T("feature.physical_leaves.rescan_active_grid", "Rescan active grid")))
			StopAspenEmitters();
		const auto scanned = std::count_if(aspenCells.begin(), aspenCells.end(), [](const AspenCell& cell) { return cell.scanned; });
		const auto emitting = std::count_if(aspenEmitters.begin(), aspenEmitters.end(), [](const AspenEmitter& tree) { return tree.handle.Valid(); });
		ImGui::TextWrapped(T("feature.physical_leaves.active_grid_diagnostics", "Center %08X | Cells scanned %zu/%zu | Emitters %zu/%zu known trees"), aspenCell, static_cast<std::size_t>(scanned), aspenCells.size(), static_cast<std::size_t>(emitting), aspenEmitters.size());
		ImGui::TextWrapped(T("feature.physical_leaves.history_diagnostics", "Grounded-history samples requested: %llu (missing heightfield samples are skipped)"), canopyHistoryRequested);
		UI::Checkbox(T("feature.physical_leaves.debug_white_quads", "Render white debug quads"), &settings.debugWhiteQuads);
		Util::AddTooltip(T(
			"feature.physical_leaves.debug_white_quads_tooltip",
			"Displays solid white squares for checking leaf placement."));
		ImGui::TextWrapped(
			"%s",
			T("feature.physical_leaves.shared_diagnostics", "Collision previews are available on the Physical Particles page."));
	}
	if (reseed)
		resetPending.store(true, std::memory_order_release);
	if (reconfigure || reseed)
		sharedConfigured = false;

	if (page == 2)
		ImGui::TextWrapped(T("feature.physical_leaves.debug_fields_queued_llu", "Debug fields queued: %llu"), debugLeafFieldSpawnCount);
}

void PhysicalLeaves::LoadSettings(json& a_json)
{
	const auto previousOffset = settings.surfaceOffset;
	const auto previousNormal = settings.minimumGroundNormalZ;
	settings.particleSize = std::clamp(a_json.value("ParticleSize", settings.particleSize), Limits::kParticleSize.minimum, Limits::kParticleSize.maximum);
	settings.particleLifetime = std::clamp(a_json.value("TotalLifetime", settings.particleLifetime), Limits::kParticleLifetime.minimum, Limits::kParticleLifetime.maximum);
	settings.aspenEnabled = a_json.value("AspenEnabled", settings.aspenEnabled);
	settings.continuousFall = a_json.value("ContinuousFall", settings.continuousFall);
	settings.eventShedding = a_json.value("EventShedding", settings.eventShedding);
	settings.shedLeavesPerTree = std::clamp(a_json.value("ShedLeavesPerTree", settings.shedLeavesPerTree),
		static_cast<std::uint32_t>(Limits::kShedLeavesPerTree.minimum), static_cast<std::uint32_t>(Limits::kShedLeavesPerTree.maximum));
	settings.shedWindowSeconds = std::clamp(a_json.value("ShedWindowSeconds", settings.shedWindowSeconds), Limits::kShedWindowSeconds.minimum, Limits::kShedWindowSeconds.maximum);
	settings.shedLifetimeSeconds = std::clamp(a_json.value("ShedLifetimeSeconds", settings.shedLifetimeSeconds), Limits::kShedLifetimeSeconds.minimum, Limits::kShedLifetimeSeconds.maximum);
	settings.leafRangeMeters = std::clamp(a_json.value("LeafRangeMeters", settings.leafRangeMeters), Limits::kLeafRangeMeters.minimum, Limits::kLeafRangeMeters.maximum);
	settings.groundLeavesPerTree = std::clamp(a_json.value("GroundLeavesPerTree", settings.groundLeavesPerTree),
		static_cast<std::uint32_t>(Limits::kGroundLeavesPerTree.minimum), static_cast<std::uint32_t>(Limits::kGroundLeavesPerTree.maximum));
	settings.leavesPerSecond = std::clamp(a_json.value("LeavesPerSecond", settings.leavesPerSecond), Limits::kLeavesPerSecond.minimum, Limits::kLeavesPerSecond.maximum);
	settings.maximumLeaves = std::clamp(a_json.value("MaximumLeaves", settings.maximumLeaves), 0U, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity);
	settings.maximumAspens = std::clamp(a_json.value("MaximumAspens", settings.maximumAspens), 1U, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaxPersistentEmitters);
	settings.gravity = std::clamp(a_json.value("Gravity", settings.gravity), Limits::kGravity.minimum, Limits::kGravity.maximum);
	settings.dragCoefficient = std::clamp(a_json.value("DragCoefficient", settings.dragCoefficient), Limits::kDragCoefficient.minimum, Limits::kDragCoefficient.maximum);
	settings.massPerArea = std::clamp(a_json.value("MassPerArea", settings.massPerArea), Limits::kMassPerArea.minimum, Limits::kMassPerArea.maximum);
	settings.plateResponse = std::clamp(a_json.value("PlateResponse", settings.plateResponse), Limits::kPlateResponse.minimum, Limits::kPlateResponse.maximum);
	settings.wakeSpeed = std::clamp(a_json.value("WakeSpeed", settings.wakeSpeed), Limits::kWakeSpeed.minimum, Limits::kWakeSpeed.maximum);
	settings.waterFlowSpeed = std::clamp(a_json.value("WaterFlowSpeed", settings.waterFlowSpeed), Limits::kWaterFlowSpeed.minimum, Limits::kWaterFlowSpeed.maximum);
	settings.windLift = std::clamp(a_json.value("WindLift", settings.windLift), Limits::kWindLift.minimum, Limits::kWindLift.maximum);
	settings.bounce = std::clamp(a_json.value("Bounce", settings.bounce), Limits::kBounce.minimum, Limits::kBounce.maximum);
	settings.settleSpeed = std::clamp(a_json.value("SettleSpeed", settings.settleSpeed), Limits::kSettleSpeed.minimum, Limits::kSettleSpeed.maximum);
	settings.surfaceOffset = std::clamp(a_json.value("SurfaceOffset", settings.surfaceOffset), Limits::kSurfaceOffset.minimum, Limits::kSurfaceOffset.maximum);
	settings.minimumGroundNormalZ = std::clamp(a_json.value("MinimumGroundNormalZ", settings.minimumGroundNormalZ), Limits::kMinimumGroundNormalZ.minimum, Limits::kMinimumGroundNormalZ.maximum);
	settings.proceduralLeafDetail = a_json.value("ProceduralLeafDetail", settings.proceduralLeafDetail);
	settings.debugWhiteQuads = a_json.value("DebugWhiteQuads", settings.debugWhiteQuads);
	sharedConfigured = false;
	if (settings.surfaceOffset != previousOffset || settings.minimumGroundNormalZ != previousNormal)
		resetPending.store(true, std::memory_order_release);
}

void PhysicalLeaves::SaveSettings(json& a_json)
{
	a_json = {
		{ "ParticleSize", settings.particleSize },
		{ "TotalLifetime", settings.particleLifetime },
		{ "AspenEnabled", settings.aspenEnabled },
		{ "ContinuousFall", settings.continuousFall },
		{ "EventShedding", settings.eventShedding },
		{ "ShedLeavesPerTree", settings.shedLeavesPerTree },
		{ "ShedWindowSeconds", settings.shedWindowSeconds },
		{ "ShedLifetimeSeconds", settings.shedLifetimeSeconds },
		{ "LeafRangeMeters", settings.leafRangeMeters },
		{ "GroundLeavesPerTree", settings.groundLeavesPerTree },
		{ "LeavesPerSecond", settings.leavesPerSecond },
		{ "MaximumLeaves", settings.maximumLeaves },
		{ "MaximumAspens", settings.maximumAspens },
		{ "Gravity", settings.gravity },
		{ "DragCoefficient", settings.dragCoefficient },
		{ "MassPerArea", settings.massPerArea },
		{ "PlateResponse", settings.plateResponse },
		{ "WakeSpeed", settings.wakeSpeed },
		{ "WaterFlowSpeed", settings.waterFlowSpeed },
		{ "WindLift", settings.windLift },
		{ "Bounce", settings.bounce },
		{ "SettleSpeed", settings.settleSpeed },
		{ "SurfaceOffset", settings.surfaceOffset },
		{ "MinimumGroundNormalZ", settings.minimumGroundNormalZ },
		{ "ProceduralLeafDetail", settings.proceduralLeafDetail },
		{ "DebugWhiteQuads", settings.debugWhiteQuads }
	};
}

void PhysicalLeaves::RestoreDefaultSettings()
{
	settings = {};
	resetPending.store(true, std::memory_order_release);
}

json PhysicalLeaves::GetDiagnostics()
{
	using namespace ScreenSpacePhysicalParticles::Core;
	const auto& runtime = ParticleRuntime::GetSingleton();
	const auto& snapshot = runtime.Diagnostics();
	std::size_t sheddingTrees = 0;
	for (const auto& emitter : aspenEmitters)
		if (emitter.shedRemainingCount > 0U)
			++sheddingTrees;
	std::uint32_t featureParticles = 0;
	for (const auto& info : runtime.FeatureInfos())
		if (info.id == sharedOwnerFeature)
			featureParticles = info.liveParticles;
	std::size_t pendingShedCount = 0;
	{
		std::lock_guard lock(shedMutex);
		pendingShedCount = pendingSheds.size();
	}
	return {
		{ "ready", runtime.Ready() },
		{ "sharedConfigured", sharedConfigured },
		{ "aspenEnabled", settings.aspenEnabled },
		{ "continuousFall", settings.continuousFall },
		{ "eventShedding", settings.eventShedding },
		{ "sheddingTrees", sheddingTrees },
		{ "scannedCells", std::count_if(aspenCells.begin(), aspenCells.end(), [](const AspenCell& a_cell) { return a_cell.scanned; }) },
		{ "emitterCount", aspenEmitters.size() },
		{ "leafParticles", featureParticles },
		{ "effectiveMaximumLeaves", EffectiveMaximumLeaves() },
		{ "allocatedParticles", snapshot.allocatedCount },
		{ "visibleParticles", snapshot.visibleCount },
		{ "activeEmitters", snapshot.activeEmitters },
		{ "pendingSheds", pendingShedCount },
		{ "shedWindowSeconds", settings.shedWindowSeconds },
		{ "shedLifetimeSeconds", settings.shedLifetimeSeconds },
	};
}

void PhysicalLeaves::RegisterUxActions()
{
	FEATURE_COMMAND("spawnDebugField",
		"Seed the 20 x 20 m debug leaf field around the player, as the settings button does.",
		[](Feature* feature, const json&) {
			if (!static_cast<PhysicalLeaves*>(feature)->QueueDebugLeafField())
				logger::warn("[PhysicalLeaves] SSPP rejected the standalone debug field");
		});
}
