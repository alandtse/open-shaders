#include "PhysicalBlood.h"
#include "Features/ScreenSpacePhysicalParticles/Actors/ActorCoatings.h"
#include "Features/ScreenSpacePhysicalParticles/OrthographicHeightField.h"
#include "Features/ScreenSpacePhysicalParticles/ScreenSpacePhysicalParticles.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/WaterRipples.h"
#include "GpuPass.h"

#include "Features/ScreenSpacePhysicalParticles/Utils/DevBenchArgs.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>
#include <exception>

bool PhysicalBlood::IsEnabled() const noexcept
{
	return loaded && texturesLoaded.load(std::memory_order_acquire) && hookFeatureEnabled.load(std::memory_order_acquire) && globals::features::screenSpacePhysicalParticles.IsEnabled();
}

void PhysicalBlood::SetupResources()
{
	if (!globals::features::screenSpacePhysicalParticles.loaded)
		return;
	auto* device = globals::d3d::device;
	waterFieldCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<WaterFieldCB>(), "PhysicalBlood::WaterFieldCB");
	waterDeathPaintCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<WaterDeathPaintCB>(), "PhysicalBlood::WaterDeathPaintCB");
	SetupSharedResources();
	SetupTrailResources();

	CreatePipelineStates(device);
	LoadBloodTextures(device);
	CreateWaterFieldResources(device);

	EnsureShaders();
	RegisterSharedRuntime();
	ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().AddObserver(this);
	ScreenSpacePhysicalParticles::ActorCoatings::GetSingleton().SetChannelProvider(
		ScreenSpacePhysicalParticles::CoatingChannel::kBlood, this);
}

void PhysicalBlood::CreatePipelineStates(ID3D11Device* device)
{
	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, blendState.put()));
	Util::SetResourceName(blendState.get(), "PhysicalBlood::BlendState");

	D3D11_BLEND_DESC splatBlendDesc{};
	splatBlendDesc.IndependentBlendEnable = TRUE;
	for (UINT rt = 0; rt < 8; ++rt) {
		if (rt == 1 || rt == 7) {
			splatBlendDesc.RenderTarget[rt].RenderTargetWriteMask = 0;
			continue;
		}
		splatBlendDesc.RenderTarget[rt].BlendEnable = TRUE;
		splatBlendDesc.RenderTarget[rt].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		splatBlendDesc.RenderTarget[rt].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		splatBlendDesc.RenderTarget[rt].BlendOp = D3D11_BLEND_OP_ADD;
		splatBlendDesc.RenderTarget[rt].SrcBlendAlpha = D3D11_BLEND_ZERO;
		splatBlendDesc.RenderTarget[rt].DestBlendAlpha = D3D11_BLEND_ONE;
		splatBlendDesc.RenderTarget[rt].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		splatBlendDesc.RenderTarget[rt].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	}
	DX::ThrowIfFailed(device->CreateBlendState(&splatBlendDesc, splatBlendState.put()));
	Util::SetResourceName(splatBlendState.get(), "PhysicalBlood::SplatBlendState");

	D3D11_DEPTH_STENCIL_DESC depthDesc{};
	depthDesc.DepthEnable = true;
	depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
	depthDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
	DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, depthState.put()));
	Util::SetResourceName(depthState.get(), "PhysicalBlood::DepthState");

	D3D11_DEPTH_STENCIL_DESC splatDepthDesc{};
	splatDepthDesc.DepthEnable = FALSE;
	splatDepthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	DX::ThrowIfFailed(device->CreateDepthStencilState(&splatDepthDesc, splatDepthState.put()));
	Util::SetResourceName(splatDepthState.get(), "PhysicalBlood::SplatDepthState");

	D3D11_RASTERIZER_DESC rasterDesc{};
	rasterDesc.FillMode = D3D11_FILL_SOLID;
	rasterDesc.CullMode = D3D11_CULL_NONE;
	rasterDesc.DepthClipEnable = true;
	DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, rasterizerState.put()));
	Util::SetResourceName(rasterizerState.get(), "PhysicalBlood::RasterizerState");

	D3D11_RASTERIZER_DESC splatRasterDesc{};
	splatRasterDesc.FillMode = D3D11_FILL_SOLID;
	splatRasterDesc.CullMode = D3D11_CULL_FRONT;
	splatRasterDesc.DepthClipEnable = FALSE;
	DX::ThrowIfFailed(device->CreateRasterizerState(&splatRasterDesc, splatRasterizerState.put()));
	Util::SetResourceName(splatRasterizerState.get(), "PhysicalBlood::SplatRasterizerState");

	D3D11_SAMPLER_DESC waterSamplerDesc{};
	waterSamplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	waterSamplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	waterSamplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	waterSamplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	waterSamplerDesc.MaxAnisotropy = 1;
	waterSamplerDesc.MinLOD = 0.0F;
	waterSamplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&waterSamplerDesc, waterLinearSampler.put()));
	Util::SetResourceName(waterLinearSampler.get(), "PhysicalBlood::WaterLinearSampler");
	// Mip 6 is the last level whose 5x5 cells occupy independent BC3 blocks.
	waterSamplerDesc.MaxLOD = 6.0F;
	DX::ThrowIfFailed(device->CreateSamplerState(&waterSamplerDesc, bloodAtlasSampler.put()));
	Util::SetResourceName(bloodAtlasSampler.get(), "PhysicalBlood::BloodAtlasSampler");
}

void PhysicalBlood::LoadBloodTextures(ID3D11Device* device)
{
	const auto loadBloodTexture = [&](const std::filesystem::path& a_path,
									  winrt::com_ptr<ID3D11Texture2D>& a_texture,
									  winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
									  const char* a_resourceName) {
		if (a_srv)
			return true;
		const auto result = Util::LoadTextureFromFile(device, a_path, a_texture.put(), a_srv.put());
		if (FAILED(result)) {
			logger::critical(
				"Required blood texture could not be loaded: {} (HRESULT=0x{:08X})",
				a_path.string(),
				static_cast<std::uint32_t>(result));
			return false;
		}
		Util::SetResourceName(a_texture.get(), a_resourceName);
		return true;
	};
	bool allLoaded = loadBloodTexture(
		L"Data\\Shaders\\PhysicalBlood\\blooddropatlas5x5.dds",
		bloodDiffuseTexture,
		bloodDiffuseSRV,
		"PhysicalBlood::BloodDropDiffuseAtlas");
	allLoaded &= loadBloodTexture(
		L"Data\\Shaders\\PhysicalBlood\\blooddropatlas5x5_n.dds",
		bloodNormalTexture,
		bloodNormalSRV,
		"PhysicalBlood::BloodDropNormalAtlas");
	allLoaded &= loadBloodTexture(L"Data\\Shaders\\PhysicalBlood\\blood-ribbon.dds", ribbonTexture, ribbonTextureSRV, "PhysicalBlood::RibbonTexture");
	texturesLoaded.store(allLoaded, std::memory_order_release);
}

void PhysicalBlood::CreateWaterFieldResources(ID3D11Device* device)
{
	D3D11_TEXTURE2D_DESC fieldDesc{};
	fieldDesc.Width = kWaterFieldSize;
	fieldDesc.Height = kWaterFieldSize;
	fieldDesc.MipLevels = 1;
	fieldDesc.ArraySize = 1;
	fieldDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	fieldDesc.SampleDesc.Count = 1;
	fieldDesc.Usage = D3D11_USAGE_DEFAULT;
	fieldDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	for (std::uint32_t i = 0; i < 2; ++i) {
		DX::ThrowIfFailed(device->CreateTexture2D(&fieldDesc, nullptr, waterDensityTexture[i].put()));
		Util::SetResourceName(waterDensityTexture[i].get(), "PhysicalBlood::WaterDensity%u", i);
		DX::ThrowIfFailed(device->CreateShaderResourceView(waterDensityTexture[i].get(), nullptr, waterDensitySRV[i].put()));
		Util::SetResourceName(waterDensitySRV[i].get(), "PhysicalBlood::WaterDensity%u SRV", i);
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(waterDensityTexture[i].get(), nullptr, waterDensityUAV[i].put()));
		Util::SetResourceName(waterDensityUAV[i].get(), "PhysicalBlood::WaterDensity%u UAV", i);
		const float clearDensity[4]{};
		globals::d3d::context->ClearUnorderedAccessViewFloat(waterDensityUAV[i].get(), clearDensity);
	}
	auto tileDesc = fieldDesc;
	tileDesc.Width = tileDesc.Height = kWaterFieldSize / 8;
	tileDesc.Format = DXGI_FORMAT_R32_UINT;
	for (std::uint32_t i = 0; i < 2; ++i) {
		DX::ThrowIfFailed(device->CreateTexture2D(&tileDesc, nullptr, waterTileTexture[i].put()));
		Util::SetResourceName(waterTileTexture[i].get(), "PhysicalBlood::WaterTiles%u", i);
		DX::ThrowIfFailed(device->CreateShaderResourceView(waterTileTexture[i].get(), nullptr, waterTileSRV[i].put()));
		Util::SetResourceName(waterTileSRV[i].get(), "PhysicalBlood::WaterTiles%u SRV", i);
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(waterTileTexture[i].get(), nullptr, waterTileUAV[i].put()));
		Util::SetResourceName(waterTileUAV[i].get(), "PhysicalBlood::WaterTiles%u UAV", i);
		const std::uint32_t clearTiles[4]{};
		globals::d3d::context->ClearUnorderedAccessViewUint(waterTileUAV[i].get(), clearTiles);
	}
	constexpr std::uint32_t tileCount = (kWaterFieldSize / 8) * (kWaterFieldSize / 8);
	waterActiveTileList = std::make_unique<StructuredBuffer>(
		StructuredBufferDesc<std::array<std::uint32_t, 2>>(std::uint64_t{ tileCount }, true, false),
		tileCount, "PhysicalBlood::WaterActiveTiles");
	waterActiveTileList->CreateSRV();
	waterActiveTileList->CreateUAV();
	waterDispatchArguments = Util::CreateRawBuffer(
		3 * sizeof(std::uint32_t),
		D3D11_BIND_UNORDERED_ACCESS,
		D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS,
		"PhysicalBlood::WaterDispatchArguments");
	fieldDesc.Format = DXGI_FORMAT_R32_UINT;
	DX::ThrowIfFailed(device->CreateTexture2D(&fieldDesc, nullptr, waterMixedSourceTexture.put()));
	Util::SetResourceName(waterMixedSourceTexture.get(), "PhysicalBlood::WaterMixedSource");
	DX::ThrowIfFailed(device->CreateShaderResourceView(
		waterMixedSourceTexture.get(), nullptr, waterMixedSourceSRV.put()));
	Util::SetResourceName(waterMixedSourceSRV.get(), "PhysicalBlood::WaterMixedSource SRV");
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(
		waterMixedSourceTexture.get(), nullptr, waterMixedSourceUAV.put()));
	Util::SetResourceName(waterMixedSourceUAV.get(), "PhysicalBlood::WaterMixedSource UAV");
	DX::ThrowIfFailed(device->CreateTexture2D(&fieldDesc, nullptr, waterCoherentSourceTexture.put()));
	Util::SetResourceName(waterCoherentSourceTexture.get(), "PhysicalBlood::WaterCoherentSource");
	DX::ThrowIfFailed(device->CreateShaderResourceView(
		waterCoherentSourceTexture.get(), nullptr, waterCoherentSourceSRV.put()));
	Util::SetResourceName(waterCoherentSourceSRV.get(), "PhysicalBlood::WaterCoherentSource SRV");
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(
		waterCoherentSourceTexture.get(), nullptr, waterCoherentSourceUAV.put()));
	Util::SetResourceName(waterCoherentSourceUAV.get(), "PhysicalBlood::WaterCoherentSource UAV");
	const std::uint32_t clearSource[4]{};
	globals::d3d::context->ClearUnorderedAccessViewUint(
		waterMixedSourceUAV.get(), clearSource);
	globals::d3d::context->ClearUnorderedAccessViewUint(
		waterCoherentSourceUAV.get(), clearSource);

	D3D11_TEXTURE1D_DESC activityDesc{};
	activityDesc.Width = 1;
	activityDesc.MipLevels = 1;
	activityDesc.ArraySize = 1;
	activityDesc.Format = DXGI_FORMAT_R32_UINT;
	activityDesc.Usage = D3D11_USAGE_DEFAULT;
	activityDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	DX::ThrowIfFailed(device->CreateTexture1D(&activityDesc, nullptr, waterActivityTexture.put()));
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(waterActivityTexture.get(), nullptr, waterActivityUAV.put()));
	Util::SetResourceName(waterActivityUAV.get(), "PhysicalBlood::WaterActivity UAV");
	Util::SetResourceName(waterActivityTexture.get(), "PhysicalBlood::WaterActivity");
	activityDesc.Usage = D3D11_USAGE_STAGING;
	activityDesc.BindFlags = 0;
	activityDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	waterActivityReadback.Create(device, activityDesc, "PhysicalBlood::WaterActivityReadback%zu");
	globals::d3d::context->ClearUnorderedAccessViewUint(waterActivityUAV.get(), clearSource);
	currentWaterDensity = 0;
	waterUpdateAccumulator = 0.0F;
	waterFieldCenterInitialized = false;
	waterDensityActive = false;
	waterActiveTiles = 0;
	WaterFieldCB inactiveWaterField{};
	inactiveWaterField.extent = kWaterFieldExtent;
	waterFieldCB->Update(inactiveWaterField);
}

void PhysicalBlood::UpdateWaterField(float a_deltaTime)
{
	if (!waterAdvectCS || !waterDensitySRV[currentWaterDensity] || !waterMixedSourceSRV ||
		!waterCoherentSourceSRV || !waterActivityUAV || !waterDispatchArguments)
		return;
	const auto activityEpoch = waterActivityEpoch.load(std::memory_order_acquire);

	WaterFieldCB constants{};
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	constexpr float texelSize = kWaterFieldExtent / static_cast<float>(kWaterFieldSize);
	constants.center = float2{
		std::round(camera.x / texelSize) * texelSize,
		std::round(camera.y / texelSize) * texelSize
	};
	constants.previousCenter = waterFieldCenter;
	constants.extent = kWaterFieldExtent;
	const auto deltaTime = std::clamp(a_deltaTime, 0.0F, kMaximumSimulationStepSeconds);
	const auto ripples = ScreenSpacePhysicalParticles::GetWaterRipples();
	const auto& height = ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton();
	if (ripples.view && height.WaterReady()) {
		constants.rippleDelta = deltaTime * 3.0F;
		constants.rippleMapping = ripples.mapping;
		constants.rippleWaterMapping = float4{ height.WaterCenter().x, height.WaterCenter().y,
			1.0F / (2.0F * height.WaterHalfExtent()), static_cast<float>(height.WaterDimension()) };
	}
	constants.flowStep = settings.waterFlowSpeed * deltaTime;
	constants.diffusionBlend = std::clamp(settings.waterDiffusion * deltaTime * 10.0F, 0.0F, 1.0F);
	constants.decayMultiplier = std::exp(-settings.waterDissipation * deltaTime);
	constants.coreReleaseFraction = Util::ExpBlend(deltaTime, std::max(settings.waterMixingTime, 0.01F));
	constants.densityActive = 1U;
	constants.inverseDimensions = float2{
		1.0F / static_cast<float>(kWaterFieldSize),
		1.0F / static_cast<float>(kWaterFieldSize)
	};
	constants.waterOpacity = settings.waterOpacity;
	globals::features::unifiedWater.GetFlowmapMapping(constants.flowOffsetX, constants.flowOffsetY, constants.flowWidth, constants.flowHeight);
	auto* flowmap = globals::features::unifiedWater.GetFlowmapSRV();
	if (flowmap && constants.flowStep > 0.0F && constants.flowWidth > 0.0F && constants.flowHeight > 0.0F) {
		D3D11_SHADER_RESOURCE_VIEW_DESC flowDesc{};
		flowmap->GetDesc(&flowDesc);
		switch (flowDesc.Format) {
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			constants.flowDisplacementBound = constants.flowStep;
			break;
		default:
			constants.flowDisplacementBound = -1.0F;
			break;
		}
	}
	// Match the velocity cap in SSPPWaterRippleVelocity when bounding sparse tiles.
	if (constants.flowDisplacementBound >= 0.0F)
		constants.flowDisplacementBound += 70.0F * constants.rippleDelta;
	waterFieldCB->Update(constants);

	auto* context = globals::d3d::context;
	const auto next = 1U - currentWaterDensity;
	ID3D11ShaderResourceView* srvs[] = {
		waterDensitySRV[currentWaterDensity].get(),
		flowmap,
		waterMixedSourceSRV.get(),
		waterCoherentSourceSRV.get(),
		waterTileSRV[currentWaterDensity].get(),
		nullptr,
		ripples.view,
		height.WaterSRV()
	};
	ID3D11UnorderedAccessView* outputs[]{
		waterDensityUAV[next].get(), waterActivityUAV.get(), waterTileUAV[next].get()
	};
	ID3D11Buffer* cb = waterFieldCB->CB();
	ID3D11SamplerState* linearSampler = waterLinearSampler.get();
	context->CSSetShaderResources(0, 8, srvs);
	const std::uint32_t clearActivity[4]{};
	context->ClearUnorderedAccessViewUint(waterActivityUAV.get(), clearActivity);
	context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
	context->CSSetConstantBuffers(0, 1, &cb);
	context->CSSetSamplers(0, 1, &linearSampler);
	context->CSSetSamplers(1, 1, &linearSampler);
	const bool sparse = waterCompactAdvectCS && waterPlanCS && constants.flowDisplacementBound >= 0.0F &&
	                    (constants.flowDisplacementBound > 0.0F || constants.diffusionBlend > 0.0F) &&
	                    waterActiveTiles < (kWaterFieldSize / 8) * (kWaterFieldSize / 8) / 16;
	{
		CS_GPU_PASS("PhysicalBlood::WaterAdvection");
		if (sparse) {
			const float zero[4]{};
			context->ClearUnorderedAccessViewFloat(waterDensityUAV[next].get(), zero);
			context->ClearUnorderedAccessViewUint(waterTileUAV[next].get(), clearActivity);
			context->ClearUnorderedAccessViewUint(waterDispatchArguments->uav.get(), clearActivity);
			ID3D11UnorderedAccessView* planOutputs[]{ waterActiveTileList->UAV(), waterDispatchArguments->uav.get(), nullptr };
			context->CSSetUnorderedAccessViews(0, 3, planOutputs, nullptr);
			context->CSSetShader(waterPlanCS.get(), nullptr, 0);
			context->Dispatch(kWaterFieldSize / 64, kWaterFieldSize / 64, 1);
			context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
			ID3D11ShaderResourceView* activeTiles = waterActiveTileList->SRV();
			context->CSSetShaderResources(5, 1, &activeTiles);
			context->CSSetShader(waterCompactAdvectCS.get(), nullptr, 0);
			context->DispatchIndirect(waterDispatchArguments->resource.get(), 0);
		} else {
			context->CSSetShader(waterAdvectCS.get(), nullptr, 0);
			context->Dispatch(kWaterFieldSize / 8, kWaterFieldSize / 8, 1);
		}
	}
	ID3D11ShaderResourceView* nullSRVs[8]{};
	ID3D11UnorderedAccessView* nullUAVs[3]{};
	ID3D11SamplerState* nullSampler{};
	context->CSSetShaderResources(0, 8, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetSamplers(1, 1, &nullSampler);
	context->CSSetShader(nullptr, nullptr, 0);
	const std::uint32_t clear[4]{};
	context->ClearUnorderedAccessViewUint(waterMixedSourceUAV.get(), clear);
	context->ClearUnorderedAccessViewUint(waterCoherentSourceUAV.get(), clear);
	currentWaterDensity = next;
	waterFieldCenter = constants.center;
	SetWaterDensityActive(true);
	QueueWaterActivityReadback(activityEpoch);
}

void PhysicalBlood::PollWaterActivityReadbacks()
{
	waterActivityReadback.Poll(globals::d3d::context, [this](const auto& a_slot, auto a_mapped) {
		waterActiveTiles = *static_cast<const std::uint32_t*>(a_mapped[0].pData);
		if (waterActiveTiles != 0)
			SetWaterDensityActive(true);
		else if (a_slot.meta == waterActivityEpoch.load(std::memory_order_acquire))
			SetWaterDensityActive(false);
	},
		{ .stopAtBusy = true });
}

void PhysicalBlood::QueueWaterActivityReadback(std::uint64_t a_epoch)
{
	auto* slot = waterActivityReadback.Acquire();
	if (!slot)
		return;
	globals::d3d::context->CopyResource(slot->resources[0].get(), waterActivityTexture.get());
	slot->meta = a_epoch;
	waterActivityReadback.Submit(*slot, 0);
}

void PhysicalBlood::SetWaterDensityActive(bool a_active)
{
	if (waterDensityActive == a_active)
		return;
	waterDensityActive = a_active;
	logger::debug("[Physical Blood] Water density {}: center=({:.0f}, {:.0f}) epoch={}",
		a_active ? "active" : "empty", waterFieldCenter.x, waterFieldCenter.y,
		waterActivityEpoch.load(std::memory_order_acquire));
	if (!a_active && waterFieldCB) {
		WaterFieldCB inactiveWaterField{};
		inactiveWaterField.extent = kWaterFieldExtent;
		waterFieldCB->Update(inactiveWaterField);
	}
}

void PhysicalBlood::BindWaterShaderResources()
{
	if (!waterFieldCB || !waterLinearSampler)
		return;
	ID3D11ShaderResourceView* density = IsEnabled() && waterDensityActive ?
	                                        waterDensitySRV[currentWaterDensity].get() :
	                                        nullptr;
	ID3D11Buffer* cb = waterFieldCB->CB();
	ID3D11SamplerState* linearSampler = waterLinearSampler.get();
	ID3D11ShaderResourceView* resources[]{ density, bloodDiffuseSRV.get() };
	if (!waterSlotsSaved) {
		ID3D11ShaderResourceView* previous[2]{};
		globals::d3d::context->PSGetShaderResources(kWaterResourceSlot, 2, previous);
		for (std::size_t i = 0; i < 2; ++i)
			savedWaterSlots[i].attach(previous[i]);
		waterSlotsSaved = true;
	}
	globals::d3d::context->PSSetShaderResources(kWaterResourceSlot, 2, resources);
	globals::d3d::context->PSSetConstantBuffers(10, 1, &cb);
	globals::d3d::context->PSSetSamplers(12, 1, &linearSampler);
}

void PhysicalBlood::RestoreWaterShaderResources()
{
	if (!waterSlotsSaved)
		return;
	ID3D11ShaderResourceView* previous[]{ savedWaterSlots[0].get(), savedWaterSlots[1].get() };
	globals::d3d::context->PSSetShaderResources(kWaterResourceSlot, 2, previous);
	savedWaterSlots[0] = nullptr;
	savedWaterSlots[1] = nullptr;
	waterSlotsSaved = false;
}

void PhysicalBlood::OnRuntimeReset()
{
	runtimeResetPending.store(true, std::memory_order_release);
}

void PhysicalBlood::OnStageDrawn(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage)
{
	using ScreenSpacePhysicalParticles::Core::ParticleRenderStage;
	if (a_stage == ParticleRenderStage::kPostComposite) {
		CS_GPU_PASS("SSPP::WaterSimulation");
		UpdateWaterPostComposite();
	}
}

bool PhysicalBlood::HasIdleWork(ScreenSpacePhysicalParticles::Core::ParticleRenderStage a_stage) const
{
	return a_stage == ScreenSpacePhysicalParticles::Core::ParticleRenderStage::kPostComposite && IsEnabled() &&
	       sharedEmissionReady.load(std::memory_order_acquire) &&
	       (waterDensityActive || coatingWashBound || waterActivityReadback.HasPending() ||
			   HasNewWaterProducer(waterActivityEpoch.load(std::memory_order_acquire)) || WaterRecenterDue());
}

void PhysicalBlood::EarlyPrepass()
{
	PrepareFrame();
	if (!IsEnabled())
		return;

	RefreshSharedRuntimeConfiguration();
	const auto deltaTime = globals::game::ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime;
	UpdateWeaponTrails(deltaTime);
	UpdateWaterDeaths(deltaTime);
	UpdateSplatWeather(deltaTime);
}

void PhysicalBlood::ResetRuntimeState()
{
	sharedEmissionReady.store(false, std::memory_order_release);
	if (sharedRegistrationReady) {
		static_cast<void>(ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().RequestFeatureDrain(
			sharedOwnerFeature));
	}

	const std::uint32_t clearUint[4]{};
	const float clearFloat[4]{};
	auto* context = globals::d3d::context;
	if (context) {
		for (const auto& density : waterDensityUAV) {
			if (density)
				context->ClearUnorderedAccessViewFloat(density.get(), clearFloat);
		}
		for (const auto& tiles : waterTileUAV)
			if (tiles)
				context->ClearUnorderedAccessViewUint(tiles.get(), clearUint);
		waterActiveTiles = 0;
		if (waterMixedSourceUAV)
			context->ClearUnorderedAccessViewUint(waterMixedSourceUAV.get(), clearUint);
		if (waterCoherentSourceUAV)
			context->ClearUnorderedAccessViewUint(
				waterCoherentSourceUAV.get(), clearUint);
		if (waterActivityUAV)
			context->ClearUnorderedAccessViewUint(waterActivityUAV.get(), clearUint);
		if (ownedSplatState)
			context->ClearUnorderedAccessViewUint(ownedSplatState->uav.get(), clearUint);
		if (ownedSplatDrawArguments) {
			const OwnedSplatArguments emptyArguments{};
			context->UpdateSubresource(
				ownedSplatDrawArguments->resource.get(), 0, nullptr, &emptyArguments, 0, 0);
		}
	}

	currentWaterDensity = 0;
	waterFieldCenter = float2{};
	waterUpdateAccumulator = 0.0F;
	waterFieldCenterInitialized = false;
	waterActivityReadback.Reset();
	SetWaterDensityActive(false);
	ResetWeaponTrails();
	ResetWaterDeaths();
	splatRainAge = 0.0;
	pendingTrailWriteCursor.store(0U, std::memory_order_release);
	droppedTrailActivations.store(0U, std::memory_order_release);
}

void PhysicalBlood::PrepareFrame()
{
	if (textureReloadRequested.exchange(false, std::memory_order_acq_rel) && waterFieldCB)
		LoadBloodTextures(globals::d3d::device);
	if (!IsEnabled() && runtimeEnabledLastFrame)
		runtimeResetPending.store(true, std::memory_order_release);
	if (runtimeResetPending.exchange(false, std::memory_order_acq_rel))
		ResetRuntimeState();
	if (!IsEnabled()) {
		sharedEmissionReady.store(false, std::memory_order_release);
		if (sharedConfiguredEnabled) {
			auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
			if (sharedSplatRenderClass != ScreenSpacePhysicalParticles::Core::kInvalidRoute)
				static_cast<void>(runtime.SetRendererEnabled(sharedSplatRenderClass, false));
			if (sharedAirborneRenderClass != ScreenSpacePhysicalParticles::Core::kInvalidRoute)
				static_cast<void>(runtime.SetRendererEnabled(sharedAirborneRenderClass, false));
			sharedConfiguredEnabled = false;
		}
		runtimeEnabledLastFrame = false;
		return;
	}
	runtimeEnabledLastFrame = true;
	const auto requestedSplatCapacity = static_cast<std::uint32_t>(std::clamp(
		settings.maximumSplats,
		kMinimumOwnedSplatCapacity,
		kMaximumOwnedSplatCapacity));
	if (requestedSplatCapacity != allocatedOwnedSplatCapacity) {
		try {
			RecreateOwnedSplatResources(requestedSplatCapacity);
			logger::info(
				"[Physical Blood] Resized splat storage to {} records ({:.1f} MiB)",
				allocatedOwnedSplatCapacity,
				static_cast<double>(allocatedOwnedSplatCapacity) * sizeof(OwnedSplatGPU) /
					(1024.0 * 1024.0));
		} catch (const std::exception& e) {
			logger::error(
				"[Physical Blood] Could not resize splat storage to {} records: {}",
				requestedSplatCapacity,
				e.what());
			settings.maximumSplats = static_cast<std::int32_t>(allocatedOwnedSplatCapacity);
			maximumSplatsDraft = settings.maximumSplats;
		}
	}

	InitializeWaterFieldCenter();
	EnsureShaders();
	const bool runtimeReady = sharedRegistrationReady && SharedRendererReady(false) &&
	                          SharedRendererReady(true) && SharedTerminalEventConsumerReady() &&
	                          waterAdvectCS && waterFieldCB && waterMixedSourceUAV &&
	                          waterCoherentSourceUAV && waterActivityUAV;
	sharedEmissionReady.store(runtimeReady, std::memory_order_release);
	if (!runtimeReady) {
		if (!shaderFailureLogged) {
			logger::critical(
				"[Physical Blood] Shared runtime unavailable: registration={} waterAdvectCS={} terminalEventCS={} waterFieldCB={} waterSources={} waterActivity={}",
				sharedRegistrationReady,
				static_cast<bool>(waterAdvectCS),
				static_cast<bool>(sharedTerminalEventCS),
				waterFieldCB != nullptr,
				static_cast<bool>(waterMixedSourceUAV && waterCoherentSourceUAV),
				static_cast<bool>(waterActivityUAV));
			shaderFailureLogged = true;
		}
		return;
	}
}

bool PhysicalBlood::HasNewWaterProducer(std::uint64_t a_epoch) const
{
	return a_epoch != observedWaterActivityEpoch ||
	       std::ranges::any_of(recentDeaths, [](const auto& entry) { return entry.pendingMass > 0.0F; });
}

bool PhysicalBlood::WaterRecenterDue() const
{
	const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	constexpr float idleRecenterDistance = kWaterFieldExtent * 0.125F;
	return !waterDensityActive &&
	       (std::abs(camera.x - waterFieldCenter.x) >= idleRecenterDistance ||
			   std::abs(camera.y - waterFieldCenter.y) >= idleRecenterDistance);
}

void PhysicalBlood::UpdateWaterPostComposite()
{
	if (!IsEnabled() || !sharedEmissionReady.load(std::memory_order_acquire))
		return;
	CS_GPU_PASS("PhysicalBlood::WaterPreparation");
	const auto deltaTime = globals::game::ui->GameIsPaused() ? 0.0F : *globals::game::deltaTime;
	const auto activityEpoch = waterActivityEpoch.load(std::memory_order_acquire);
	const bool newWaterProducer = HasNewWaterProducer(activityEpoch);
	observedWaterActivityEpoch = activityEpoch;
	PollWaterActivityReadbacks();
	// Coating washes only set the GPU activity flag, so an idle field wakes from this readback instead of stepping every frame.
	if (std::exchange(coatingWashBound, false) && !waterDensityActive && !newWaterProducer)
		QueueWaterActivityReadback(activityEpoch);
	const bool idleRecenter = WaterRecenterDue();
	// Ripples move the dye through the captured water surface. An empty field also turns active when it recenters, until its readback.
	if (waterDensityActive && waterActiveTiles != 0 && ScreenSpacePhysicalParticles::GetWaterRipples().view)
		ScreenSpacePhysicalParticles::OrthographicHeightField::GetSingleton().RequestCapture();
	if (!waterDensityActive && !newWaterProducer && !idleRecenter) {
		waterUpdateAccumulator = 0.0F;
		return;
	}

	const auto updateInterval = 1.0F / std::max(settings.waterUpdateRate, 1.0F);
	waterUpdateAccumulator = std::min(waterUpdateAccumulator + deltaTime, 0.25F);
	if ((!waterDensityActive && newWaterProducer) || idleRecenter)
		waterUpdateAccumulator = std::max(waterUpdateAccumulator, updateInterval);
	if (waterUpdateAccumulator < updateInterval)
		return;

	if (idleRecenter) {
		const auto& camera = globals::game::frameBufferCached.GetCameraPosAdjust();
		logger::debug("[Physical Blood] Recenter idle water field: ({:.0f}, {:.0f}) -> ({:.0f}, {:.0f})",
			waterFieldCenter.x, waterFieldCenter.y, camera.x, camera.y);
	}
	const auto updateDelta = std::min(waterUpdateAccumulator, kMaximumSimulationStepSeconds);
	waterUpdateAccumulator = std::fmod(waterUpdateAccumulator, updateInterval);
	PaintWaterDeaths();
	UpdateWaterField(updateDelta);
}

void PhysicalBlood::EnsureShaders()
{
	const bool trailShaderSettled = !settings.weaponTrailsEnabled || trailNewbornCS ||
	                                trailShaderCompileFailed;
	if (ownedSplatDrawArgsCS && sharedTerminalEventCS && sharedAirborneVS &&
		sharedAirbornePS && ribbonVS && ribbonPS && sharedSplatVS && sharedSplatPS && waterAdvectCS && waterCompactAdvectCS && waterPlanCS && waterDeathPaintCS &&
		trailShaderSettled)
		return;
	EnsureSharedShaders();
	if (settings.weaponTrailsEnabled && !trailShaderCompileFailed) {
		try {
			EnsureTrailShaders();
			trailShaderCompileFailed = false;
			RefreshWeaponTrailActivationGate();
		} catch (const std::exception& e) {
			trailShaderCompileFailed = true;
			RefreshWeaponTrailActivationGate();
			ResetWeaponTrails();
			logger::error(
				"[Physical Blood] Blood-trail shader compilation failed; restart or request shader reload to retry: {}",
				e.what());
		}
	}
	if (!waterAdvectCS)
		waterAdvectCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PhysicalBlood\\WaterBloodCS.hlsl", {}, "cs_5_0", "AdvectMain")));
	if (!waterCompactAdvectCS)
		waterCompactAdvectCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PhysicalBlood\\WaterBloodCS.hlsl", { { "COMPACT_WATER", "" } }, "cs_5_0", "AdvectMain")));
	if (!waterPlanCS)
		waterPlanCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PhysicalBlood\\WaterBloodCS.hlsl", { { "PLAN_WATER", "" } }, "cs_5_0", "PlanMain")));
	if (!waterDeathPaintCS)
		waterDeathPaintCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PhysicalBlood\\PhysicalBloodWaterDeathCS.hlsl", {}, "cs_5_0", "PaintWaterDeathsMain")));
}

void PhysicalBlood::ClearShaderCache()
{
	sharedEmissionReady.store(false, std::memory_order_release);
	waterAdvectCS = nullptr;
	waterCompactAdvectCS = nullptr;
	waterPlanCS = nullptr;
	waterDeathPaintCS = nullptr;
	ownedSplatDrawArgsCS = nullptr;
	sharedTerminalEventCS = nullptr;
	sharedAirborneVS = nullptr;
	ribbonVS = nullptr;
	ribbonPS = nullptr;
	sharedAirbornePS = nullptr;
	sharedSplatVS = nullptr;
	sharedSplatPS = nullptr;
	trailNewbornCS = nullptr;
	trailShaderCompileFailed = false;
	RefreshWeaponTrailActivationGate();
	shaderFailureLogged = false;
	textureReloadRequested.store(true, std::memory_order_release);
}

void PhysicalBlood::RegisterUxActions()
{
	FEATURE_COMMAND("emitDiagnosticBurst",
		"Emit a diagnostic blood burst at player chest height. Args: count (integer 1-4096, default 256), towardPlayer (bool) aims it from behind into the player's back for coating tests, origin ([x, y, z] world units) overrides the start point, actor (form id number or hex string) fires the burst horizontally at that loaded actor's chest from 100 units in front of it and overrides origin.",
		[](Feature* feature, const json& args) {
			const auto count = args.value("count", 256);
			std::optional<RE::NiPoint3> origin;
			std::optional<RE::NiPoint3> actorDirection;
			if (count < 1 || count > static_cast<int>(kMaximumDiagnosticBurst) || !ScreenSpacePhysicalParticles::ReadOrigin(args, "origin", origin)) {
				logger::warn("[PhysicalBlood] emitDiagnosticBurst needs count 1-{} and a finite [x, y, z] origin", kMaximumDiagnosticBurst);
				return;
			}
			if (args.contains("actor")) {
				const auto& value = args.at("actor");
				std::uint32_t formID = 0;
				if (value.is_number_unsigned())
					formID = value.get<std::uint32_t>();
				else if (value.is_string())
					formID = static_cast<std::uint32_t>(std::strtoul(value.get<std::string>().c_str(), nullptr, 16));
				auto* target = formID ? RE::TESForm::LookupByID<RE::Actor>(formID) : nullptr;
				if (!target || !target->Is3DLoaded()) {
					logger::warn("[PhysicalBlood] emitDiagnosticBurst actor {:08X} is not a loaded actor", formID);
					return;
				}
				const float heading = target->GetAngleZ();
				const RE::NiPoint3 facing(std::sin(heading), std::cos(heading), 0.0F);
				origin = target->GetPosition() + facing * 100.0F;
				origin->z += target->GetHeight() * 0.7F;
				actorDirection = RE::NiPoint3(-facing.x, -facing.y, 0.0F);
			}
			static_cast<PhysicalBlood*>(feature)->EmitDiagnosticBurst(static_cast<std::uint32_t>(count), args.value("towardPlayer", false), origin ? &*origin : nullptr, actorDirection ? &*actorDirection : nullptr);
		});
	FEATURE_COMMAND("emitDiagnosticNif",
		"Spawn the vanilla bloodsprayimpact01.nif impact beside the player through the hooked engine blood-spawn path.",
		[](Feature* feature, const json&) { static_cast<PhysicalBlood*>(feature)->EmitDiagnosticNif(); });
	FEATURE_COMMAND("queueTrailProbe",
		"Queue a repeatable curved weapon-trail probe through the real weapon emitter.",
		[](Feature* feature, const json&) { static_cast<PhysicalBlood*>(feature)->RequestDiagnosticTrail(); });
	FEATURE_QUERY("status",
		"Physical Blood status: suppressedDecals counts vanilla blood decals blocked since load; waterDensityActive is whether water blood is simulated and drawn; waterActiveTiles is the latest GPU count of water tiles holding blood.",
		[](const Feature* feature, const json&) -> json {
			const auto& blood = *static_cast<const PhysicalBlood*>(feature);
			json status;
			status["suppressedDecals"] = blood.suppressedBloodDecals.load();
			status["waterDensityActive"] = blood.waterDensityActive;
			status["waterActiveTiles"] = blood.waterActiveTiles;
			return status;
		});
}
