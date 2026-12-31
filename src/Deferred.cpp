#include "Deferred.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "Features/ViewAtmosphere.h"

#include <DDSTextureLoader.h>

#include "GpuPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "VanillaBinding.h"
#include "WaterReflectionSchedule.h"

#include "Features/CSEditor.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/IBL.h"
#include "Features/LightLimitFix/ShadowCasterManager.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/Upscaling.h"
#include "Features/VR.h"
#include "Features/VolumetricLighting.h"
#include "Features/Wind/Wind.h"
#include "Utils/ActiveClusteredLighting.h"

#include "Hooks.h"

#ifdef TRACY_ENABLE
#	include <optional>
// GPU zone around the engine's deferred-geometry render (the G-buffer pass that VR stereo
// culling skips Eye 1 pixels in). It spans StartDeferred -> EndDeferred, across the engine's
// RenderBatches calls, so it can't be a scoped macro — open it after StartDeferred sets up the
// MRT/stencil and close it before EndDeferred runs the CS lighting. This is the zone that makes
// the reprojection geometry saving measurable (CS passes are already individually zoned).
static constexpr tracy::SourceLocationData kDeferredGeoSrcLoc{ "Deferred Geometry", "Deferred::StartDeferred", __FILE__, (uint32_t)__LINE__, 0 };
static std::optional<tracy::D3D11ZoneScope> g_deferredGeoZone;
#endif

namespace
{
	/** First of two pixel shader slots holding Masks and Masks2 for the forward hair pass; Lighting.hlsl declares the same registers. */
	constexpr UINT kForwardHairMasksSlot = 58;

	ID3D11ShaderResourceView* GetSunCascadeDepth()
	{
		return Util::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].depthSRV);
	}

	WaterReflectionSchedule* GetWaterReflectionSchedule(const RE::NiAVObject* camera)
	{
		auto* ui = globals::game::ui;
		if (!ui || ui->IsMenuOpen(RE::MapMenu::MENU_NAME))
			return nullptr;

		if (WaterReflectionCubemapFix::IsExteriorReflectionCamera(camera)) {
			static WaterReflectionSchedule exteriorSchedule;
			return &exteriorSchedule;
		}

		const auto* water = RE::TESWaterSystem::GetSingleton();
		if (!water)
			return nullptr;
		static std::vector<WaterReflectionSchedule> schedules;
		for (std::uint32_t i = 0; i < water->waterReflections.size(); ++i) {
			const auto& reflection = water->waterReflections[i];
			if (reflection && reflection->cubeMapCamera.get() == camera) {
				if (i >= schedules.size())
					schedules.resize(i + 1);
				return &schedules[i];
			}
		}
		return nullptr;
	}
}

struct DepthStates
{
	ID3D11DepthStencilState* a[6][40];
};

struct BlendStates
{
	ID3D11BlendState* a[7][2][13][2];

	static BlendStates* GetSingleton()
	{
		static auto blendStates = reinterpret_cast<BlendStates*>(RE::BSGraphics::Renderer::GetBlendStates());
		return blendStates;
	}
};

void SetupRenderTarget(RE::RENDER_TARGET target, D3D11_TEXTURE2D_DESC texDesc, D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc, D3D11_RENDER_TARGET_VIEW_DESC rtvDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc, DXGI_FORMAT format, uint bindFlags, const char* name)
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	texDesc.BindFlags = bindFlags;
	texDesc.Format = format;
	srvDesc.Format = format;
	rtvDesc.Format = format;
	uavDesc.Format = format;

	auto& data = renderer->GetRuntimeData().renderTargets[target];

	if (data.UAV) {
		data.UAV->Release();
		data.UAV = nullptr;
	}
	if (data.RTV) {
		data.RTV->Release();
		data.RTV = nullptr;
	}
	if (data.SRVCopy) {
		data.SRVCopy->Release();
		data.SRVCopy = nullptr;
	}
	if (data.SRV) {
		data.SRV->Release();
		data.SRV = nullptr;
	}
	if (data.textureCopy) {
		data.textureCopy->Release();
		data.textureCopy = nullptr;
	}
	if (data.texture) {
		data.texture->Release();
		data.texture = nullptr;
	}

	DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, nullptr, Util::AsReal(&data.texture)));

	if (texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
		DX::ThrowIfFailed(device->CreateShaderResourceView(Util::AsReal(data.texture), &srvDesc, Util::AsReal(&data.SRV)));

	if (texDesc.BindFlags & D3D11_BIND_RENDER_TARGET)
		DX::ThrowIfFailed(device->CreateRenderTargetView(Util::AsReal(data.texture), &rtvDesc, Util::AsReal(&data.RTV)));

	if (texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(Util::AsReal(data.texture), &uavDesc, Util::AsReal(&data.UAV)));

	Util::SetResourceName(Util::AsReal(data.texture), "%s", name);
	Util::SetResourceName(Util::AsReal(data.SRV), "%s SRV", name);
	Util::SetResourceName(Util::AsReal(data.RTV), "%s RTV", name);
	Util::SetResourceName(Util::AsReal(data.UAV), "%s UAV", name);
}

void Deferred::SetupResources()
{
	auto renderer = globals::game::renderer;

	{
		auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

		main.texture->GetDesc(Util::AsW32(&texDesc));
		main.SRV->GetDesc(Util::AsW32(&srvDesc));
		main.RTV->GetDesc(Util::AsW32(&rtvDesc));
		main.UAV->GetDesc(Util::AsW32(&uavDesc));

		// Available targets:
		// MAIN ONLY ALPHA
		// WATER REFLECTIONS
		// BLURFULL_BUFFER
		// LENSFLAREVIS
		// SAO DOWNSCALED
		// SAO CAMERAZ+MIP_LEVEL_0_ESRAM
		// SAO_RAWAO_DOWNSCALED
		// SAO_RAWAO_PREVIOUS_DOWNSCALDE
		// SAO_TEMP_BLUR_DOWNSCALED
		// INDIRECT
		// INDIRECT_DOWNSCALED
		// RAWINDIRECT
		// RAWINDIRECT_DOWNSCALED
		// RAWINDIRECT_PREVIOUS
		// RAWINDIRECT_PREVIOUS_DOWNSCALED
		// RAWINDIRECT_SWAP
		// VOLUMETRIC_LIGHTING_HALF_RES
		// VOLUMETRIC_LIGHTING_BLUR_HALF_RES
		// VOLUMETRIC_LIGHTING_QUARTER_RES
		// VOLUMETRIC_LIGHTING_BLUR_QUARTER_RES
		// TEMPORAL_AA_WATER_1
		// TEMPORAL_AA_WATER_2

		// VR stereo reprojection fills culled Eye 1 G-buffer texels from Eye 0 via a CS
		// reading and writing the same texture (different halves), which needs UAV access.
		uint gbufferBindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		// Only request UAV G-buffers when the fill can run; the bind flag can fail
		// texture creation on GPUs without typed-UAV-load support for these formats.
		if (globals::game::isVR &&
			globals::features::vr.stereoOpt.settings.stereoMode != VRStereoOptimizations::StereoMode::Off &&
			VRStereoOptimizations::SupportsGBufferFill())
			gbufferBindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		// Albedo
		SetupRenderTarget(ALBEDO, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R10G10B10A2_UNORM, gbufferBindFlags, "Deferred::Albedo");
		// Specular
		SetupRenderTarget(SPECULAR, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, gbufferBindFlags, "Deferred::Specular");
		// Reflectance
		SetupRenderTarget(REFLECTANCE, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, gbufferBindFlags, "Deferred::Reflectance");
		// Normal + Roughness
		SetupRenderTarget(NORMALROUGHNESS, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R10G10B10A2_UNORM, gbufferBindFlags, "Deferred::NormalRoughness");
		// Masks
		SetupRenderTarget(MASKS, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, gbufferBindFlags, "Deferred::Masks");
		// Masks2 (vertexAO in r, material category in g; UNORM to allow blending)
		SetupRenderTarget(MASKS2, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16G16_UNORM, gbufferBindFlags, "Deferred::Masks2");

		// TAA water history buffers need RGBA16: alpha stores premultiplied coverage for ISWaterBlend
		SetupRenderTarget(RE::RENDER_TARGETS::kWATER_1, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Water1");
		SetupRenderTarget(RE::RENDER_TARGETS::kWATER_2, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Water2");
	}

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &linearSampler));
		Util::SetResourceName(linearSampler, "Deferred::LinearSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointSampler));
		Util::SetResourceName(pointSampler, "Deferred::PointSampler");
	}

	// Directional shadow structured buffer (t98): CPU-written each frame, read-only on GPU.
	// One element holds the sun cascade data uploaded from BSShadowDirectionalLight.
	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(DirectionalShadowLightData);
		sbDesc.ByteWidth = sizeof(DirectionalShadowLightData);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = 1;

		delete directionalShadowLights;
		directionalShadowLights = new Buffer(sbDesc, nullptr, "Deferred::DirectionalShadowLights");
		directionalShadowLights->CreateSRV(srvDesc);
	}
}

void Deferred::ReflectionsPrepasses()
{
	CS_GPU_PASS("Deferred::ReflectionsPrepass");

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto state = globals::state;

	state->activeReflections = true;
	globals::features::viewAtmosphere.Unbind();
	state->UpdateSharedData(false, false);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	Feature::ForEachLoadedFeature("ReflectionsPrepass", [](Feature* feature) { feature->ReflectionsPrepass(); }, true);
	globals::features::viewAtmosphere.RenderReflection();
}

void Deferred::EarlyPrepasses()
{
	CS_GPU_PASS("Deferred::EarlyPrepass");

	if (globals::game::isVR)
		globals::features::vr.stereoOpt.SnapshotFinalDepthHistory(sceneDepthFinal);

	sceneDepthFinal = false;

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	globals::state->UpdateSharedData(false, true);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	// Shadow maps have just been rendered — upload BSShadowDirectionalLight data to t98.
	CopyShadowLightData();

	Feature::ForEachLoadedFeature("EarlyPrepass", [](Feature* feature) { feature->EarlyPrepass(); }, true);
}

void Deferred::PrepassPasses()
{
	CS_GPU_PASS("Deferred::Prepass");

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::features::viewAtmosphere.Prepare();
	Feature::ForEachLoadedFeature("Prepass", [](Feature* feature) { feature->Prepass(); }, true);
	Feature::ForEachLoadedFeature("PostPrepass", [](Feature* feature) { feature->PostPrepass(); }, true);
	globals::features::viewAtmosphere.Render();
}

void Deferred::StartDeferred()
{
	sceneDepthFinal = false;
	if (!globals::state->inWorld)
		return;
	forwardMaterialCategoryRequested = std::ranges::any_of(Feature::GetFeatureList(), [](const Feature* a_feature) { return a_feature->loaded && a_feature->WantsForwardMaterialCategory(); });
	globals::state->UpdateSharedData(true, false);

	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(renderTargets, shadowState)
	GET_INSTANCE_MEMBER(setRenderTargetMode, shadowState)
	GET_INSTANCE_MEMBER(stateUpdateFlags, shadowState)

	// Backup original render targets
	for (uint i = 0; i < 4; i++) {
		forwardRenderTargets[i] = renderTargets[i];
	}

	RE::RENDER_TARGET targets[8]{
		RE::RENDER_TARGET::kMAIN,
		RE::RENDER_TARGET::kMOTION_VECTOR,
		NORMALROUGHNESS,
		ALBEDO,
		SPECULAR,
		REFLECTANCE,
		MASKS,
		MASKS2
	};

	for (uint i = 2; i < 8; i++) {
		renderTargets[i] = targets[i];                                             // We must use unused targets to be indexable
		setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_CLEAR;  // Dirty from last frame, this calls ClearRenderTargetView once
	}

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = true;

	{
		auto context = globals::d3d::context;

		ID3D11Buffer* buffers[1] = { *globals::game::perFrame.get() };

		ID3D11Buffer* vrBuffer = nullptr;

		if (globals::game::isVR) {
			vrBuffer = Util::AsReal(RE::BSGraphics::Renderer::GetVRRenderDataBuffer());
		}
		if (vrBuffer) {
			context->CSSetConstantBuffers(12, 1, buffers);
			context->CSSetConstantBuffers(13, 1, &vrBuffer);
		} else {
			context->CSSetConstantBuffers(12, 1, buffers);
		}
	}

	PrepassPasses();

	OverrideBlendStates();

	// Classifies Eye 1 for SSGI/Shadows reuse too, not just VR's own stereo optimization.
	if (globals::game::isVR && globals::features::vr.IsStereoOptimizationDispatchReady()) {
		globals::features::vr.stereoOpt.DispatchStencil();
	}

#ifdef TRACY_ENABLE
	// Bracket the engine deferred-geometry render that follows (closed in EndDeferred).
	if (globals::state->tracyCtx) {
		g_deferredGeoZone.reset();
		g_deferredGeoZone.emplace(globals::state->tracyCtx, &kDeferredGeoSrcLoc, true);
	}
#endif
}

void Deferred::DeferredPasses()
{
	CS_GPU_PASS("Deferred::DeferredPasses");
	Feature::ForEachLoadedFeature("BeforeDeferredComposite", [](Feature* feature) { feature->BeforeDeferredComposite(); }, true);

	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	{
		ID3D11Buffer* buffers[1] = { *globals::game::perFrame };
		ID3D11Buffer* vrBuffer = nullptr;

		if (globals::game::isVR) {
			vrBuffer = Util::AsReal(RE::BSGraphics::Renderer::GetVRRenderDataBuffer());
		}
		if (vrBuffer) {
			context->CSSetConstantBuffers(12, 1, buffers);
			context->CSSetConstantBuffers(13, 1, &vrBuffer);
		} else {
			context->CSSetConstantBuffers(12, 1, buffers);
		}
	}

	// VR: geometry rendering is complete — repair the stencil-culled Eye 1 pixels (restore
	// depth + reproject the G-buffer) BEFORE any consumer (SSGI, composite, water) reads
	// them, so downstream passes run unmodified on complete data. No-op when culling is off.
	if (globals::game::isVR)
		globals::features::vr.stereoOpt.RepairCulledEye1();

	auto specular = renderer->GetRuntimeData().renderTargets[SPECULAR];
	auto albedo = renderer->GetRuntimeData().renderTargets[ALBEDO];
	auto normalRoughness = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto masks = renderer->GetRuntimeData().renderTargets[MASKS];
	auto masks2 = renderer->GetRuntimeData().renderTargets[MASKS2];

	auto main = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[0]];
	auto normals = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[2]];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto finalDepthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	// Water samples this texture for edge fade and refraction; a partial or
	// dynamic-resolution-sized copy here left it stale and caused hard water intersections.
	context->CopyResource(Util::AsReal(finalDepthCopy.texture), Util::AsReal(depth.texture));
	sceneDepthFinal = true;
	if (auto& volumetricLighting = globals::features::volumetricLighting; volumetricLighting.loaded)
		volumetricLighting.RenderAfterOpaqueVR();

	// The pages the terrain shaders sample next frame: nothing is bound as a depth target here.
	if (globals::features::extendedMaterials.loaded)
		globals::features::extendedMaterials.terrainVT.DispatchFeedback(Util::AsReal(finalDepthCopy.depthSRV));
	auto reflectance = renderer->GetRuntimeData().renderTargets[REFLECTANCE];

	auto motionVectors = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	static const bool hasOpaqueRasterHooks = !Feature::GetOpaqueRasterReadyHookFeatures().empty();
	if (hasOpaqueRasterHooks)
		Feature::ApplyOpaqueRasterReadyHooks();

	bool interior = Util::IsInterior();

	auto& skylighting = globals::features::skylighting;

	auto& ssgi = globals::features::screenSpaceGI;
	const bool raytraced = globals::features::dx12Control.ExecutesRaytracedIllumination();
	auto* receiverControls = raytraced ? globals::features::dx12NativeScene().IlluminationControls() : nullptr;
	auto* illumination = raytraced ? globals::features::dx12NativeScene().SubmitIllumination({
		Util::AsReal(main.SRV), Util::AsReal(normalRoughness.SRV), Util::AsReal(reflectance.SRV), receiverControls,
		Util::AsReal(motionVectors.SRV), Util::AsReal(albedo.SRV), Util::AsReal(masks.SRV), Util::AsReal(masks2.SRV), Util::AsReal(specular.SRV) }) :
	                                 nullptr;
	if (ssgi.loaded)
		ssgi.DrawSSGI();
	auto [ssgi_ao, ssgi_y, ssgi_cocg, ssgi_gi_spec] = ssgi.GetOutputTextures();

	auto dispatchCount = Util::GetScreenDispatchCount(true);

	auto& sss = globals::features::subsurfaceScattering;
	if (sss.loaded)
		sss.DrawSSS();

	auto& dynamicCubemaps = globals::features::dynamicCubemaps;
	if (dynamicCubemaps.loaded)
		dynamicCubemaps.UpdateCubemap();
	const auto indirect = illumination ? illumination->Acquire() : DX12Native::IlluminationOutputs{};
	// Query after Acquire so a failed DX12 handoff cannot expose the shared texture to D3D11.
	auto* primaryDepth = raytraced ? globals::features::dx12NativeScene().IlluminationDepth() : nullptr;

	auto& ibl = globals::features::ibl;

	auto& physSky = globals::features::physicalSky;

	// Matches SKYLIGHTING_COVERAGE_REGISTER in DeferredCompositeCS.hlsl; t16-t20 are physical sky
	constexpr UINT SKYLIGHTING_COVERAGE_SLOT = 21;

	// Deferred Composite
	{
		CS_GPU_PASS("Deferred::DeferredComposite");

		const bool skylightingReady = skylighting.loaded && skylighting.texProbeArray;
		ID3D11ShaderResourceView* skylightingProbes = skylighting.GetProbeArraySRV();
		ID3D11ShaderResourceView* srvs[]{
			Util::AsReal(specular.SRV),                                                                                   // t0  SpecularTexture
			Util::AsReal(albedo.SRV),                                                                                     // t1  AlbedoTexture
			Util::AsReal(normalRoughness.SRV),                                                                            // t2  NormalRoughnessTexture
			Util::AsReal(masks.SRV),                                                                                      // t3  MasksTexture
			dynamicCubemaps.loaded || raytraced || globals::game::isVR ? Util::GetCurrentSceneDepthSRV(false) : nullptr,  // t4  DepthTexture
			dynamicCubemaps.loaded || raytraced ? Util::AsReal(reflectance.SRV) : nullptr,                                // t5  ReflectanceTexture
			dynamicCubemaps.loaded ? dynamicCubemaps.envTexture->srv.get() : indirect.specular,                           // t6  EnvTexture or reflected radiance
			dynamicCubemaps.loaded ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,                          // t7  EnvReflectionsTexture
			dynamicCubemaps.loaded ? skylightingProbes : nullptr,                                                         // t8  SkylightingProbeArray
			Util::AsReal(masks2.SRV),                                                                                     // t9  Masks2Texture (vertexAO in .x, category in .y)
			raytraced ? indirect.diffuse : ssgi_ao,                                                                       // t10 SsgiAoTexture or diffuse bounce and occlusion
			raytraced ? indirect.receivers : ssgi_y,                                                                      // t11 SsgiYTexture or receiver guides
			raytraced ? primaryDepth : ssgi_cocg,                                                                        // t12 DXR primary distance or SsgiCoCgTexture
			raytraced ? receiverControls : ssgi_gi_spec,                                                                  // t13 RTI controls or SsgiSpecularTexture
			ibl.loaded ? ibl.envIBLTexture->srv.get() : nullptr,                                                          // t14 EnvIBLTexture
			ibl.loaded ? ibl.skyIBLTexture->srv.get() : nullptr,                                                          // t15 SkyIBLTexture
			physSky.loaded ? physSky.texApLut->srv.get() : nullptr,
			physSky.loaded ? physSky.texApShadow->srv.get() : nullptr,
			physSky.loaded && physSky.texVolTr ? physSky.texVolTr->srv.get() : nullptr,
			physSky.loaded && physSky.texVolLum ? physSky.texVolLum->srv.get() : nullptr,
			physSky.loaded && physSky.texShadowVolume ? physSky.texShadowVolume->srv.get() : nullptr,
		};
		ID3D11ShaderResourceView* skylightingCoverageSrvs[2]{
			skylightingReady ? skylighting.texProbeCoverage->srv.get() : nullptr,    // t21 SkylightingProbeCoverage
			skylightingReady ? skylighting.texZenithOcclusion->srv.get() : nullptr,  // t22 SkylightingZenithDepth
		};

		ID3D11SamplerState* samplers[]{
			dynamicCubemaps.loaded ? linearSampler : nullptr,
			physSky.loaded ? physSky.sampSv.get() : nullptr,
		};
		context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, ARRAYSIZE(skylightingCoverageSrvs), skylightingCoverageSrvs);
		globals::features::viewAtmosphere.Bind(true);

		ID3D11ShaderResourceView* springDebugSRV = globals::features::wind.GetGrassWindSpringDebugSRV();
		context->CSSetShaderResources(27, 1, &springDebugSRV);

		ID3D11UnorderedAccessView* uavs[3]{ Util::AsReal(main.UAV), Util::AsReal(normals.UAV), Util::AsReal(motionVectors.UAV) };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
		globals::state->BindSharedDataCS(context);

		auto* shader = interior ? GetComputeMainCompositeInterior() : GetComputeMainComposite();
		if (shader) {
			context->CSSetShader(shader, nullptr, 0);
			context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
		}
		if (raytraced)
			globals::features::dx12NativeScene().UpdateRasterAO(shader && receiverControls && dispatchCount.x && dispatchCount.y,
				primaryDepth != nullptr, indirect.diffuse && indirect.receivers);

		ID3D11ShaderResourceView* nullSRV = nullptr;
		context->CSSetShaderResources(27, 1, &nullSRV);
	}

	// VR: Bilateral stereo blend (the reprojection color-overwrite path is gone —
	// Eye 1 is lit natively from the G-buffer fill done before SSGI/composite).
	if (globals::game::isVR) {
		CS_GPU_PASS("VR::StereoBlend");
		globals::features::vr.DrawStereoBlend();
	}

	// Clear
	{
		ID3D11ShaderResourceView* views[21]{};
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);
		context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, 2, views);

		ID3D11UnorderedAccessView* uavs[3]{ nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11Buffer* buffers[1] = { nullptr };
		context->CSSetConstantBuffers(12, 1, buffers);

		ID3D11SamplerState* samplers[2]{ nullptr, nullptr };
		context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		context->CSSetShader(nullptr, nullptr, 0);
	}

	if (dynamicCubemaps.loaded)
		dynamicCubemaps.PostDeferred();
	else if (raytraced)
		indirect.BindWater();
	if (raytraced)
		indirect.BindForward();

	if (globals::features::effects11.loaded)
		globals::features::effects11.DrawVolumetricRays();

	Feature::ForEachLoadedFeature("PostComposite", [](Feature* feature) { feature->PostComposite(); }, true);
}

void Deferred::EndDeferred()
{
	if (!deferredPass)
		return;

#ifdef TRACY_ENABLE
	// Close the engine deferred-geometry GPU zone opened in StartDeferred, before CS lighting.
	g_deferredGeoZone.reset();
#endif

	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(renderTargets, shadowState)
	GET_INSTANCE_MEMBER(stateUpdateFlags, shadowState)

	// Do not render to our targets past this point
	for (uint i = 0; i < 4; i++) {
		renderTargets[i] = forwardRenderTargets[i];
	}

	for (uint i = 4; i < 8; i++) {
		renderTargets[i] = RE::RENDER_TARGET::kNONE;
	}

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	DeferredPasses();  // Perform deferred passes and composite forward buffers

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = false;

	ResetBlendStates();
}

bool Deferred::ForwardMasks2Available() const
{
	if (!forwardMaterialCategoryRequested || deferredPass || !globals::state->inWorld)
		return false;

	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(renderTargets, shadowState)
	return renderTargets[0] == RE::RENDER_TARGET::kMAIN;
}

void Deferred::BindForwardHairMasks()
{
	const std::uint32_t descriptor = globals::state->modifiedPixelDescriptor;
	const auto technique = SIE::ShaderCache::GetLightingTechnique(descriptor);
	const bool deferredDraw = (descriptor & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred)) != 0;
	if (!ClusteredLighting::SunLitHairEnabled() || deferredPass || !globals::state->inWorld || technique != SIE::ShaderCache::LightingShaderTechniques::Hair || deferredDraw)
		return;

	auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
	ID3D11ShaderResourceView* views[2]{ Util::AsReal(targets[MASKS].SRV), Util::AsReal(targets[MASKS2].SRV) };
	globals::d3d::context->PSSetShaderResources(kForwardHairMasksSlot, ARRAYSIZE(views), views);
}

void Deferred::SetForwardMasks2Target(bool a_bind)
{
	if (a_bind ? !ForwardMasks2Available() : !forwardMasks2Bound)
		return;

	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(renderTargets, shadowState)
	GET_INSTANCE_MEMBER(setRenderTargetMode, shadowState)
	GET_INSTANCE_MEMBER(stateUpdateFlags, shadowState)

	constexpr uint slot = 3;
	if (a_bind) {
		if (forwardMasks2Bound)
			return;
		forwardMasks2Replaced = renderTargets[slot];
		forwardMasks2ReplacedMode = setRenderTargetMode[slot];
		renderTargets[slot] = MASKS2;
		setRenderTargetMode[slot] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
		forwardMasks2Bound = true;
	} else {
		renderTargets[slot] = forwardMasks2Replaced;
		setRenderTargetMode[slot] = forwardMasks2ReplacedMode;
		forwardMasks2Bound = false;
	}

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
}

void Deferred::OverrideBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	static std::once_flag setup;
	std::call_once(setup, [&]() {
		auto device = globals::d3d::device;

		for (int a = 0; a < 7; a++) {
			for (int b = 0; b < 2; b++) {
				for (int c = 0; c < 13; c++) {
					for (int d = 0; d < 2; d++) {
						forwardBlendStates[a][b][c][d] = blendStates->a[a][b][c][d];

						if (forwardBlendStates[a][b][c][d]) {
							D3D11_BLEND_DESC blendDesc;
							forwardBlendStates[a][b][c][d]->GetDesc(&blendDesc);

							blendDesc.IndependentBlendEnable = true;

							// Default to original blending method
							for (int i = 1; i < 8; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = blendDesc.RenderTarget[0].SrcBlend;
								blendDesc.RenderTarget[i].DestBlend = blendDesc.RenderTarget[0].DestBlend;
								blendDesc.RenderTarget[i].BlendOp = blendDesc.RenderTarget[0].BlendOp;
								blendDesc.RenderTarget[i].SrcBlendAlpha = blendDesc.RenderTarget[0].SrcBlendAlpha;
								blendDesc.RenderTarget[i].DestBlendAlpha = blendDesc.RenderTarget[0].DestBlendAlpha;
								blendDesc.RenderTarget[i].BlendOpAlpha = blendDesc.RenderTarget[0].BlendOpAlpha;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = blendDesc.RenderTarget[0].RenderTargetWriteMask;
							}

							// Normals and motion vectors must use alpha blending
							for (int i = 1; i < 3; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
							}

							DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &deferredBlendStates[a][b][c][d]));
						} else {
							deferredBlendStates[a][b][c][d] = nullptr;
						}
					}
				}
			}
		}
	});

	// Set modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = deferredBlendStates[a][b][c][d];
				}
			}
		}
	}

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

void Deferred::ResetBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	// Restore modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = forwardBlendStates[a][b][c][d];
				}
			}
		}
	}

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

template <typename T>
void Deferred::SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd, const RE::BSShadowDirectionalLight& sun)
{
	const auto count = std::min(lightData.shadowmapDescriptors.size(), static_cast<uint32_t>(std::size(dd.ShadowProj)));
	for (uint32_t i = 0; i < count; i++) {
		auto proj = DirectX::XMLoadFloat4x4(Util::AsReal(&lightData.shadowmapDescriptors[i].lightTransform));
		DirectX::XMStoreFloat4x4(&dd.ShadowProj[i], proj);

		DirectX::XMMATRIX invProj = DirectX::XMMatrixInverse(nullptr, proj);
		DirectX::XMStoreFloat4x4(&dd.InvShadowProj[i], invProj);
	}

	constexpr auto distant = std::extent_v<decltype(dd.ShadowProj)>;
	if (sun.shadowMapCount > distant && lightData.shadowmapDescriptors.size() > distant) {
		const auto& descriptor = lightData.shadowmapDescriptors[distant];
		dd.DistantEndSplit = sun.GetShadowDirectionalLightRuntimeData().endSplitDistances[distant];
		dd.DistantShadowProj = *Util::AsReal(&descriptor.lightTransform);
	}
}

void Deferred::CopyShadowLightData()
{
	CS_GPU_PASS("Deferred::CopyShadowLightData");
	directionalShadowDataFrame = UINT32_MAX;

	auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	auto* sunShadowLight = shadowSceneNode->GetRuntimeData().sunShadowDirLight;
	if (!sunShadowLight)
		return;

	DirectionalShadowLightData dd{};
	auto context = globals::d3d::context;

	auto& dirData = sunShadowLight->GetShadowDirectionalLightRuntimeData();
	dd.EndSplitDistances = float2{ dirData.endSplitDistances[0], dirData.endSplitDistances[1] };
	dd.StartSplitDistances = float2{ dirData.startSplitDistances[0], dirData.startSplitDistances[1] };

	if (globals::game::isVR)
		SetShadowCascadeParameters(sunShadowLight->GetVRRuntimeData(), dd, *sunShadowLight);
	else
		SetShadowCascadeParameters(sunShadowLight->GetRuntimeData(), dd, *sunShadowLight);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(directionalShadowLights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	memcpy(mapped.pData, &dd, sizeof(DirectionalShadowLightData));
	context->Unmap(directionalShadowLights->resource.get(), 0);
	directionalShadowDataFrame = globals::state->frameCount;

	ID3D11ShaderResourceView* srv = directionalShadowLights->srv.get();
	context->PSSetShaderResources(kDirectionalShadowLightsSlot, 1, &srv);

	// t99: cascade depth array used by LightLimitFix::GetDirectionalShadow for PCF sampling.
	ID3D11ShaderResourceView* cascadeSRV = GetSunCascadeDepth();
	context->PSSetShaderResources(99, 1, &cascadeSRV);
}

void Deferred::CaptureDirectionalShadowMap()
{
	directionalShadowMap = nullptr;
	directionalShadowMapFrame = UINT32_MAX;
	if (!globals::state->HasDirectionalShadows())
		return;

	winrt::com_ptr<ID3D11ShaderResourceView> shadowMap;
	globals::d3d::context->PSGetShaderResources(4, 1, shadowMap.put());
	if (!shadowMap)
		return;

	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	shadowMap->GetDesc(&desc);
	if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || desc.Texture2DArray.ArraySize < 2)
		return;

	directionalShadowMap = std::move(shadowMap);
	directionalShadowMapFrame = globals::state->frameCount;
}

ID3D11ShaderResourceView* Deferred::GetDirectionalShadowMap() const
{
	const auto frame = globals::state->frameCount;
	if (globals::features::dx12Control.ReplacesShadowMaps() || directionalShadowDataFrame != frame || !globals::state->HasDirectionalShadows())
		return nullptr;
	if (directionalShadowMapFrame == frame)
		return directionalShadowMap.get();
	// Sunlit interiors can render cascades without drawing the vanilla shadow mask.
	return Util::IsInterior() ? GetSunCascadeDepth() : nullptr;
}

void Deferred::ClearShaderCache()
{
	if (globals::features::dx12Control.ExecutesRaytracedIllumination())
		globals::features::dx12NativeScene().ResetIllumination();
	mainCompositeCS.Reset();
	mainCompositeInteriorCS.Reset();
}

void Deferred::Hooks::PostWater_SetCamera::thunk(void* graphicsState, RE::NiCamera* camera, uint32_t flags)
{
	func(graphicsState, camera, flags);
	globals::features::viewAtmosphere.CompositeAfterWater();
}

void Deferred::Hooks::InstallPostWaterHook()
{
	const auto address = REL::RelocationID(99939, 106584).address();
	DWORD64 imageBase = 0;
	const auto* entry = RtlLookupFunctionEntry(address, &imageBase, nullptr);
	if (!entry) {
		logger::error("Deferred post-water function bounds were not found; retaining existing composition.");
		return;
	}
	constexpr std::array<uint8_t, 19> pattern = { 0x48, 0x8B, 0x53, 0x10, 0x48, 0x8D, 0x0D, 0, 0, 0, 0, 0x44, 0x8B, 0xC7, 0xE8, 0, 0, 0, 0 };
	std::uintptr_t callSite = 0;
	for (auto p = address; p + pattern.size() <= imageBase + entry->EndAddress; ++p) {
		const auto* bytes = reinterpret_cast<const uint8_t*>(p);
		bool match = true;
		for (size_t i = 0; i < pattern.size(); ++i)
			if ((i < 7 || (i >= 11 && i < 15)) && bytes[i] != pattern[i])
				match = false;
		if (!match)
			continue;
		if (callSite) {
			logger::error("Deferred post-water boundary is ambiguous; retaining existing composition.");
			return;
		}
		callSite = p + 14;
	}
	if (!callSite) {
		logger::error("Deferred post-water boundary was not found; retaining existing composition.");
		return;
	}
	const auto cameraTarget = callSite + 5 + *reinterpret_cast<const int32_t*>(callSite + 1);
	if (cameraTarget != REL::RelocationID(75694, 77503).address()) {
		logger::error("Deferred post-water camera call was modified; retaining existing composition.");
		return;
	}
	stl::write_thunk_call<PostWater_SetCamera>(callSite);
	globals::deferred->postWaterHookInstalled = true;
}

ID3D11ComputeShader* Deferred::GetComputeMainComposite()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.IsSpecularGIActive();
	if (ssgiSpecular != mainCompositeSsgiSpecular) {
		mainCompositeSsgiSpecular = ssgiSpecular;
		mainCompositeCS.Reset();
	}

	std::vector<std::pair<const char*, const char*>> defines;

	if (globals::features::dynamicCubemaps.loaded)
		defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });
	else if (globals::features::dx12Control.ExecutesRaytracedIllumination())
		defines.emplace_back(DX12Native::kIlluminationDefine, "1");

	if (globals::features::skylighting.loaded)
		defines.push_back({ "SKYLIGHTING", nullptr });

	if (globals::features::screenSpaceGI.loaded) {
		defines.push_back({ "SSGI", nullptr });
		if (!globals::features::screenSpaceGI.HasGIResources())
			defines.push_back({ "SSGI_AO_ONLY", nullptr });
		else if (ssgiSpecular)
			defines.push_back({ "SSGI_SPECULAR", nullptr });
	}

	if (globals::features::ibl.loaded)
		defines.push_back({ "IBL", nullptr });

	if (globals::features::physicalSky.loaded)
		defines.push_back({ "PHYSICAL_SKY", nullptr });

	if (globals::game::isVR)
		defines.push_back({ "FRAMEBUFFER", nullptr });

	// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
	// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
	if (globals::features::terrainBlending.loaded)
		defines.push_back({ "TERRAIN_BLENDING", nullptr });

	return mainCompositeCS.Get(L"Data\\Shaders\\DeferredCompositeCS.hlsl", defines, "cs_5_0");
}

ID3D11ComputeShader* Deferred::GetComputeMainCompositeInterior()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.IsSpecularGIActive();
	if (ssgiSpecular != mainCompositeInteriorSsgiSpecular) {
		mainCompositeInteriorSsgiSpecular = ssgiSpecular;
		mainCompositeInteriorCS.Reset();
	}

	std::vector<std::pair<const char*, const char*>> defines;
	defines.push_back({ "INTERIOR", nullptr });

	if (globals::features::dynamicCubemaps.loaded)
		defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });
	else if (globals::features::dx12Control.ExecutesRaytracedIllumination())
		defines.emplace_back(DX12Native::kIlluminationDefine, "1");

	if (globals::features::screenSpaceGI.loaded) {
		defines.push_back({ "SSGI", nullptr });
		if (!globals::features::screenSpaceGI.HasGIResources())
			defines.push_back({ "SSGI_AO_ONLY", nullptr });
		else if (ssgiSpecular)
			defines.push_back({ "SSGI_SPECULAR", nullptr });
	}

	if (globals::features::ibl.loaded)
		defines.push_back({ "IBL", nullptr });

	if (globals::game::isVR)
		defines.push_back({ "FRAMEBUFFER", nullptr });

	// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
	// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
	if (globals::features::terrainBlending.loaded)
		defines.push_back({ "TERRAIN_BLENDING", nullptr });

	return mainCompositeInteriorCS.Get(L"Data\\Shaders\\DeferredCompositeCS.hlsl", defines, "cs_5_0");
}

void Deferred::Hooks::InstallShadowMapsHook(std::uintptr_t address)
{
	if (Feature::FindLoadedFeature([](Feature* f) { return f->WantsPreShadowMapsCompleteHook(); }))
		stl::write_thunk_call<Main_RenderShadowMaps<true>>(address);
	else
		stl::write_thunk_call<Main_RenderShadowMaps<false>>(address);
}

template <bool Notify>
void Deferred::Hooks::Main_RenderShadowMaps<Notify>::thunk()
{
	globals::state->DispatchSceneTransitions();
	// Pair setup and cleanup even if the toggle changes during rendering.
	const bool enabled = globals::shaderCache->IsEnabled();
	if (enabled) {
		Feature::ApplyPreShadowMapsHooks();
		if constexpr (Notify)
			Feature::ApplyPreShadowMapsCompleteHooks();
	}
	func();
	if (enabled)
		Feature::ApplyPostShadowMapsHooks();
	globals::deferred->EarlyPrepasses();
};

void Deferred::Hooks::Main_RenderWorld::thunk(bool a1)
{
	CS_GPU_PASS("Deferred::World");
	auto* const state = globals::state;
	state->DispatchSceneTransitions();
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	state->inWorld = true;
	state->worldRenderedThisFrame = true;
	Feature::ForEachLoadedFeature("OnWorldRenderBegin", [](Feature* feature) { feature->OnWorldRenderBegin(); });
	func(a1);
	if (globals::game::isVR)
		Feature::ForEachLoadedFeature("OnWorldRenderEnd", [](Feature* feature) { feature->OnWorldRenderEnd(RE::RENDER_TARGET::kMAIN); });
	if (globals::shaderCache->IsEnabled())
		Feature::ForEachLoadedFeature("PostWorld", [](Feature* feature) { feature->PostWorld(); }, true);

	state->inWorld = false;
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
};

void Deferred::Hooks::Main_RenderWorld_Start::thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup)
{
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		// Here is where the first opaque objects start rendering
		globals::deferred->StartDeferred();
	}

	func(This, StartRange, EndRanges, RenderFlags, GeometryGroup);  // RenderBatches
};

void Deferred::Hooks::Main_RenderWorld_BlendedDecals::thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags)
{
	auto deferred = globals::deferred;

	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		auto& terrainBlending = globals::features::terrainBlending;
		// Defer terrain rendering until after everything else
		if ((terrainBlending.loaded && terrainBlending.settings.Enabled) || terrainBlending.useTerrainVT) {
			terrainBlending.RenderTerrainBlendingPasses();
		}
	}

	if (globals::shaderCache->IsEnabled() && globals::state->inWorld)
		Feature::ForEachLoadedFeature("OnBeforeBlendedDecals", [](Feature* feature) { feature->OnBeforeBlendedDecals(); });

	// Deferred blended decals

	func(This, RenderFlags);

	deferred->EndDeferred();
	if (globals::game::isVR)
		globals::features::vr.dynamicNearClip.CaptureDepth(This->camera);
};

void Deferred::Hooks::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int faceMask, bool a3, bool clearScenes, bool a5)
{
	auto deferred = globals::deferred;
	auto state = globals::state;

	const auto render = [&](WaterReflectionSchedule::Draw draw) {
		CS_GPU_PASS("Engine::ReflectionCubemap");
		deferred->ReflectionsPrepasses();
		Feature::RenderScope reflectionsScope(Feature::GetFeatureList(), "OnReflectionsRenderBegin",
			[](Feature* feature) { return feature->OnReflectionsRenderBegin(); });
		state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
		func(camera, draw.faceMask, draw.arg3, draw.clearScenes, draw.arg5);
		WaterReflectionCubemapFix::OnCubemapRendered();
		globals::features::viewAtmosphere.Unbind();
		state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
	};
	const WaterReflectionSchedule::Draw draw{ faceMask, a3, clearScenes, a5 };
	if (auto* schedule = GetWaterReflectionSchedule(camera)) {
		if (draw.clearScenes && WaterReflectionCubemapFix::UpdateCaptureOrigin(camera))
			schedule->RestartAtGround();
		schedule->Submit(draw, render);
	} else {
		render(draw);
	}
}

void Deferred::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	auto* const state = globals::state;
	auto& permutationData = state->permutationData;
	permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	// The pass rebases posAdjust near the origin, so shaders cannot find the ground under the view model.
	permutationData.ExtraFeatureDescriptor |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::TerrainNoBlend);
	state->SetFirstPersonView(true);
	func(a1, a2);
	state->SetFirstPersonView(false);
	permutationData.ExtraFeatureDescriptor &= ~static_cast<uint32_t>(State::ExtraFeatureDescriptors::TerrainNoBlend);
	permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
}

void Deferred::Hooks::Main_RenderPlayerView_EndWorld::thunk(bool a1)
{
	func(a1);
	Feature::ForEachLoadedFeature("OnWorldRenderEnd", [](Feature* feature) { feature->OnWorldRenderEnd(RE::RENDER_TARGET::kMAIN); });
}

void Deferred::Hooks::Renderer_ResetState::thunk(void* This)
{
	func(This);
	VanillaBinding::BindSharedConstantBuffers();
}

void Deferred::Hooks::InstallDepthPrepassHook()
{
	if (!globals::game::isVR && !Feature::GetDepthPrepassReadyHookFeatures().empty())
		stl::detour_thunk<Main_RenderShadowmasks>(REL::RelocationID(100422, 107140));
}

void Deferred::Hooks::Main_RenderShadowmasks::thunk(bool a1)
{
	if (auto* state = globals::game::graphicsState) {
		static uint32_t lastFrame = UINT32_MAX;
		if (state->GetFrameCount() != lastFrame) {
			lastFrame = state->GetFrameCount();
			Feature::ApplyDepthPrepassReadyHooks();
		}
	}
	func(a1);
}
