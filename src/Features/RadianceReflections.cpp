#include "RadianceReflections.h"
#include <cstring>

#include "Deferred.h"
#include "Features/DynamicCubemaps.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/RadianceCascades.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/RenderExtent.h"
#include "Utils/UI.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceReflections::Settings,
	Enabled,
	MaxDistance,
	StepCount,
	Thickness,
	RoughnessCutoff,
	EdgeFade,
	Strength,
	Occlusion,
	Temporal,
	SpatialPasses,
	WorldProbes,
	Terrain,
	WaterTerrain,
	CaptureParallax,
	TerrainDistance,
	TerrainRoughness,
	TerrainStrength,
	TerrainSteps)

#define I18N_KEY_PREFIX "feature.radiance_reflections."

void RadianceReflections::RestoreDefaultSettings()
{
	settings = {};
}

void RadianceReflections::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings();
}

void RadianceReflections::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RadianceReflections::ValidateSettings()
{
	settings.MaxDistance = Util::ClampFiniteOrDefault(settings.MaxDistance, 50.0f, 10000.0f, 1500.0f);
	settings.StepCount = std::clamp(settings.StepCount, 4, 64);
	settings.Thickness = Util::ClampFiniteOrDefault(settings.Thickness, 1.0f, 500.0f, 20.0f);
	settings.RoughnessCutoff = Util::ClampFiniteOrDefault(settings.RoughnessCutoff, 0.05f, 1.0f, 0.5f);
	settings.EdgeFade = Util::ClampFiniteOrDefault(settings.EdgeFade, 0.01f, 0.5f, 0.1f);
	settings.Strength = Util::ClampFiniteOrDefault(settings.Strength, 0.0f, 1.0f, 1.0f);
	settings.Occlusion = Util::ClampFiniteOrDefault(settings.Occlusion, 0.0f, 1.0f, 1.0f);
	settings.Temporal = Util::ClampFiniteOrDefault(settings.Temporal, 0.0f, 0.95f, 0.92f);
	settings.SpatialPasses = std::clamp(settings.SpatialPasses, 0, kMaxSpatialPasses);
	settings.TerrainDistance = Util::ClampFiniteOrDefault(settings.TerrainDistance, 512.0f, 32768.0f, 16384.0f);
	settings.TerrainRoughness = Util::ClampFiniteOrDefault(settings.TerrainRoughness, 0.05f, 1.0f, 0.35f);
	settings.TerrainStrength = Util::ClampFiniteOrDefault(settings.TerrainStrength, 0.0f, 1.0f, 1.0f);
	settings.TerrainSteps = std::clamp(settings.TerrainSteps, 8, 48);
}

void RadianceReflections::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Experimental GGX reflections."));
	if (settings.Enabled && !Reflects() && ShadersReady())
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("ssr_on"), "Not reflecting: opaque SSGI specular tracing takes priority, or Dynamic Cubemaps is unavailable."));

	ImGui::SliderFloat(T(TKEY("max_distance"), "Ray Length"), &settings.MaxDistance, 50.0f, 10000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_distance_tooltip"), "Longest reflection ray, in game units. Longer reaches distant objects but spreads the samples thinner."));
	ImGui::SliderInt(T(TKEY("step_count"), "Steps"), &settings.StepCount, 4, 64);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("step_count_tooltip"), "Maximum depth-pyramid steps per ray. The main cost control."));
	ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 1.0f, 500.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("thickness_tooltip"), "How deep surfaces on screen are assumed to be, in game units. Higher catches more hits but can reflect through thin objects."));
	ImGui::SliderFloat(T(TKEY("roughness_cutoff"), "Roughness Cutoff"), &settings.RoughnessCutoff, 0.05f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("roughness_cutoff_tooltip"), "Surfaces rougher than this keep cubemap reflections. Lower is cheaper."));
	ImGui::SliderFloat(T(TKEY("edge_fade"), "Edge Fade"), &settings.EdgeFade, 0.01f, 0.5f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("edge_fade_tooltip"), "How far from the screen borders reflections fade into the cubemap."));
	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("occlusion"), "Occlusion"), &settings.Occlusion, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("occlusion_tooltip"), "Darkens cubemap reflections where rays run into the back of an object, so they do not shine through walls or from under furniture."));
	ImGui::Checkbox(T(TKEY("world_probes"), "World Probes"), &settings.WorldProbes);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("world_probes_tooltip"), "Where rays find nothing, and on surfaces too rough to trace, reflect Radiance Cascades GI's world probes instead of the cubemap: local, lit by the GI and shadowed. Needs Radiance Cascades GI."));

	ImGui::SeparatorText(T(TKEY("denoiser"), "Denoiser"));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.95f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "Limits the accumulated frame count. Higher is smoother but trails more in motion; 0 turns it off."));
	ImGui::SliderInt(T(TKEY("spatial_passes"), "Spatial Passes"), &settings.SpatialPasses, 0, kMaxSpatialPasses);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("spatial_passes_tooltip"), "Edge-aware blur passes, each twice as wide as the last. Mirror-like surfaces stay sharp; rougher ones are smoothed more."));

	ImGui::Checkbox(T(TKEY("terrain"), "Off-screen Terrain"), &settings.Terrain);
	ImGui::SliderFloat(T(TKEY("terrain_distance"), "Terrain Ray Length"), &settings.TerrainDistance, 512.0f, 32768.0f, "%.0f");
	ImGui::SliderInt(T(TKEY("terrain_steps"), "Terrain Steps"), &settings.TerrainSteps, 8, 48);
	ImGui::SliderFloat(T(TKEY("terrain_roughness"), "Terrain Roughness Cutoff"), &settings.TerrainRoughness, 0.05f, 1.0f);
	ImGui::SliderFloat(T(TKEY("terrain_strength"), "Terrain Strength"), &settings.TerrainStrength, 0.0f, 1.0f);
	ImGui::Checkbox(T(TKEY("water_terrain"), "Water Terrain Reflections"), &settings.WaterTerrain);
	ImGui::Checkbox(T(TKEY("capture_parallax"), "Position-aware Cubemap Fallback"), &settings.CaptureParallax);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("capture_parallax_tooltip"), "Reuses valid captured surface positions and radiance for approximate off-screen parallax."));
	ValidateSettings();
}

void RadianceReflections::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text(T(TKEY("output_size"), "Trace resolution: %u x %u"), outputSize[0], outputSize[1]);
	ImGui::Text("%s", ShadersReady() ? T(TKEY("shader_ok"), "Shaders: compiled") : T(TKEY("shader_missing"), "Shaders: failed to compile"));

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);
	BUFFER_VIEWER_NODE(texReflection, debugRescale)
	BUFFER_VIEWER_NODE(texHistory[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texPacked, debugRescale)
	BUFFER_VIEWER_NODE(texRadiance, debugRescale)
	BUFFER_VIEWER_NODE(texSource[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texHitDist, debugRescale)
}

void RadianceReflections::SetupResources()
{
	ReleaseResources();
	allocationFailed = false;
	if (!globals::game::isVR)
		CompileShaders();
}

void RadianceReflections::GameLoaded()
{
	queuedHistoryReset.store(true, std::memory_order_release);
}

void RadianceReflections::OnSceneTransitionReset(bool)
{
	GameLoaded();
}

void RadianceReflections::ReleaseResources()
{
	ClearWaterBindings();
	passCB.reset();
	for (auto& t : texDepth) t.reset();
	for (auto& t : texHistory) t.reset();
	for (auto& t : texFiltered) t.reset();
	for (auto& t : texStats) t.reset();
	for (auto& t : texNormalWS) t.reset();
	for (auto& t : texSource) t.reset();
	terrainBounds.reset();
	boundsSource = nullptr;
	waterCB.reset();
	waterCBValid = false;
	for (auto& sampler : waterSamplers) sampler = nullptr;
	for (auto& v : uavHiZMips) v = nullptr;
	for (auto& v : srvHiZMips) v = nullptr;
	texNormalRough.reset();
	texRadiance.reset();
	texHiZ.reset();
	texRay.reset();
	texRayInfo.reset();
	texReflection.reset();
	texHitDist.reset();
	texPrevScene.reset();
	texPacked.reset();
	pointSampler = nullptr;
	linearSampler = nullptr;
	wrapSampler = nullptr;
	resourcesReady = hasHistory = prevSceneValid = packedReady = drawnThisFrame = false;
}

void RadianceReflections::AllocateResources(const D3D11_TEXTURE2D_DESC& mainDesc)
{
	auto device = globals::d3d::device;
	passCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<PassCB>(), "RadianceReflections::PassCB");

	outputSize[0] = (mainDesc.Width + 1) / 2;
	outputSize[1] = (mainDesc.Height + 1) / 2;

	auto makeTex = [&](uint w, uint h, DXGI_FORMAT fmt, uint mips, const char* name, bool rt = false) {
		D3D11_TEXTURE2D_DESC desc = {
			.Width = w,
			.Height = h,
			.MipLevels = mips,
			.ArraySize = 1,
			.Format = fmt,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | (rt ? D3D11_BIND_RENDER_TARGET : 0u),
			.MiscFlags = rt ? (UINT)D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u,
		};
		auto tex = eastl::make_unique<Texture2D>(desc, name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = fmt,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = mips }
		};
		tex->CreateSRV(srvDesc);
		if (!rt) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
				.Format = fmt,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = 0 }
			};
			tex->CreateUAV(uavDesc);
		}
		return tex;
	};

	texDepth[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32_FLOAT, 1, "RadianceReflections::DepthA");
	texDepth[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32_FLOAT, 1, "RadianceReflections::DepthB");
	texHistory[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::HistoryA");
	texHistory[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::HistoryB");
	texStats[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::StatsA");
	texStats[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::StatsB");
	texFiltered[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::FilteredA");
	texFiltered[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::FilteredB");
	texNormalRough = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::NormalRough");
	texReflection = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::Reflection");
	texPacked = makeTex(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::Packed");
	texHitDist = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32_FLOAT, 1, "RadianceReflections::HitDist");
	texSource[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32_FLOAT, 1, "RadianceReflections::SourceA");
	texSource[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32_FLOAT, 1, "RadianceReflections::SourceB");
	texPrevScene = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::PrevScene");
	prevSceneValid = false;

	texRadiance = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::Radiance");
	// Pad only HiZ to 64 pixels so each of its seven mip levels maps exactly to base-grid cells.
	texHiZ = makeTex((outputSize[0] + 63u) & ~63u, (outputSize[1] + 63u) & ~63u, DXGI_FORMAT_R32_FLOAT, kHiZMips, "RadianceReflections::HiZ");
	texRay = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, "RadianceReflections::Ray");
	texRayInfo = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16_FLOAT, 1, "RadianceReflections::RayInfo");
	texNormalWS[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::NormalWSA");
	texNormalWS[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceReflections::NormalWSB");

	auto makeMipViews = [&](Texture2D* tex, DXGI_FORMAT fmt, const char* name,
							winrt::com_ptr<ID3D11UnorderedAccessView>* uavs, winrt::com_ptr<ID3D11ShaderResourceView>* srvs) {
		for (uint mip = 0; mip < kHiZMips; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
				.Format = fmt,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = mip }
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
				.Format = fmt,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 }
			};
			uavs[mip] = nullptr;
			srvs[mip] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(tex->resource.get(), &uavDesc, uavs[mip].put()));
			DX::ThrowIfFailed(device->CreateShaderResourceView(tex->resource.get(), &srvDesc, srvs[mip].put()));
			const std::string viewName = std::format("RadianceReflections::{} mip{}", name, mip);
			Util::SetResourceName(uavs[mip].get(), (viewName + " UAV").c_str());
			Util::SetResourceName(srvs[mip].get(), (viewName + " SRV").c_str());
		}
	};
	makeMipViews(texHiZ.get(), DXGI_FORMAT_R32_FLOAT, "HiZ", uavHiZMips, srvHiZMips);

	D3D11_SAMPLER_DESC samplerDesc = {
		.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.MaxAnisotropy = 1,
		.MinLOD = 0,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointSampler.put()));
	Util::SetResourceName(pointSampler.get(), "RadianceReflections::PointSampler");
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
	Util::SetResourceName(linearSampler.get(), "RadianceReflections::LinearSampler");
	// The world probe clipmap is toroidal.
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, wrapSampler.put()));
	Util::SetResourceName(wrapSampler.get(), "RadianceReflections::LinearWrapSampler");

	resourcesReady = true;
}

void RadianceReflections::ClearShaderCache()
{
	ReleaseResources();
	allocationFailed = false;
	if (!globals::game::isVR)
		CompileShaders();
}

void RadianceReflections::CompileShaders()
{
	auto compile = [](const wchar_t* path, const std::vector<std::pair<const char*, const char*>>& defines = {}) {
		winrt::com_ptr<ID3D11ComputeShader> cs;
		if (auto raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path, defines, "cs_5_0")))
			cs.attach(raw);
		return cs;
	};
	captureCS = compile(L"Data\\Shaders\\RadianceReflections\\CaptureCS.hlsl");
	prepCS = compile(L"Data\\Shaders\\RadianceReflections\\PrepCS.hlsl");
	terrainBoundsCS = compile(L"Data\\Shaders\\RadianceReflections\\TerrainBoundsCS.hlsl");
	std::vector<std::pair<const char*, const char*>> envDefines;
	if (globals::features::ibl.loaded)
		envDefines.push_back({ "IBL", "" });
	if (globals::features::physicalSky.loaded)
		envDefines.push_back({ "PHYSICAL_SKY", "" });
	traceCS = compile(L"Data\\Shaders\\RadianceReflections\\TraceCS.hlsl");
	resolveCS = compile(L"Data\\Shaders\\RadianceReflections\\ResolveCS.hlsl", envDefines);
	hizCS = compile(L"Data\\Shaders\\RadianceReflections\\HiZCS.hlsl");
	temporalCS = compile(L"Data\\Shaders\\RadianceReflections\\TemporalCS.hlsl");
	spatialCS = compile(L"Data\\Shaders\\RadianceReflections\\SpatialCS.hlsl");
	packCS = compile(L"Data\\Shaders\\RadianceReflections\\PackCS.hlsl");
	if (!ShadersReady())
		logger::warn("[RadianceReflections] A shader failed to compile; the feature stays inactive.");
}

void RadianceReflections::BuildHiZMips()
{
	auto context = globals::d3d::context;
	context->CSSetShader(hizCS.get(), nullptr, 0);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	for (uint mip = 1; mip < kHiZMips; ++mip) {
		const uint w = std::max(1u, (uint)texHiZ->desc.Width >> mip);
		const uint h = std::max(1u, (uint)texHiZ->desc.Height >> mip);
		ID3D11ShaderResourceView* source = srvHiZMips[mip - 1].get();
		ID3D11UnorderedAccessView* output = uavHiZMips[mip].get();
		context->CSSetShaderResources(0, 1, &source);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetShaderResources(0, 1, &nullSRV);
	}
}

bool RadianceReflections::Reflects() const
{
	const auto& ssgi = globals::features::screenSpaceGI;
	return loaded && !globals::game::isVR && settings.Enabled && ShadersReady() && globals::features::dynamicCubemaps.loaded && !(ssgi.loaded && ssgi.settings.Enabled && ssgi.IsSpecularGIActive());
}

ID3D11ShaderResourceView* RadianceReflections::GetCompositeSRV() const
{
	return packedReady ? texPacked->srv.get() : nullptr;
}

bool RadianceReflections::GetCaptureSources(ID3D11ShaderResourceView*& position, ID3D11ShaderResourceView*& raw, float (&delta)[3]) const
{
	const auto& dc = globals::features::dynamicCubemaps;
	position = raw = nullptr;
	const void* world = globals::game::tes ? (globals::game::tes->interiorCell ? (const void*)globals::game::tes->interiorCell : (const void*)globals::game::tes->GetRuntimeData2().worldSpace) : nullptr;
	if (!world || dc.captureWorld[0] != world)
		return false;
	if (!settings.CaptureParallax || !dc.loaded || !dc.cubemapValid[0] || dc.resetCapture[0] ||
		!dc.envCapturePositionTexture || !dc.envCaptureRawTexture || !globals::game::shadowState ||
		globals::state->timer < dc.previousCaptureTime[0] || globals::state->timer - dc.previousCaptureTime[0] >= 30.0f)
		return false;
	auto eye = Util::GetEyePosition(0);
	const auto& prev = dc.cameraPreviousPosAdjust[0];
	delta[0] = prev.x - eye.x;
	delta[1] = prev.y - eye.y;
	delta[2] = prev.z - eye.z;
	// The capture is camera-centred, not a complete world representation. Large translation is unreliable.
	if (delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2] > 1024.0f * 1024.0f)
		return false;
	position = dc.envCapturePositionTexture->srv.get();
	raw = dc.envCaptureRawTexture->srv.get();
	return position && raw;
}

void RadianceReflections::UpdateTerrainBounds()
{
	auto& terrain = globals::features::terrainShadows;
	const bool ready = settings.Enabled && ((settings.Terrain && Reflects()) || settings.WaterTerrain) && !Util::IsInterior() &&
	                   !globals::state->IsMainLoadingOrFlatMapOpen() && !globals::state->isMapMenuOpen && terrain.loaded && terrain.IsHeightMapReady() && terrain.texHeightMap;
	if (!ready || !terrainBoundsCS) {
		terrainBounds.reset();
		boundsSource = nullptr;
		return;
	}
	auto* source = terrain.texHeightMap->srv.get();
	if (!source || boundsSource.get() == source)
		return;
	terrainBounds.reset();
	boundsSource.copy_from(source);  // retain identity, including after failure; retry on next map or shader reset
	try {
		const auto& height = terrain.texHeightMap->desc;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = (height.Width + 15) / 16;
		desc.Height = (height.Height + 15) / 16;
		desc.MipLevels = desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto tex = eastl::make_unique<Texture2D>(desc, "RadianceReflections::TerrainBounds");
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = desc.Format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = desc.Format;
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		tex->CreateSRV(srv);
		tex->CreateUAV(uav);
		auto* context = globals::d3d::context;
		ID3D11UnorderedAccessView* output = tex->uav.get();
		context->CSSetShaderResources(0, 1, &source);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(terrainBoundsCS.get(), nullptr, 0);
		{
			CS_GPU_PASS("RadianceReflections::TerrainBounds");
			context->Dispatch(desc.Width, desc.Height, 1);
		}
		source = nullptr;
		output = nullptr;
		context->CSSetShaderResources(0, 1, &source);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(nullptr, nullptr, 0);
		terrainBounds = std::move(tex);
	} catch (const std::exception& e) {
		logger::warn("Radiance Reflections terrain bounds unavailable: {}", e.what());
	} catch (...) {
		logger::warn("Radiance Reflections terrain bounds unavailable");
	}
}

void RadianceReflections::Draw()
{
	packedReady = drawnThisFrame = false;
	if (!Reflects() || globals::state->IsMainLoadingOrFlatMapOpen() || globals::state->isMapMenuOpen) {
		hasHistory = prevSceneValid = false;
		if (!settings.Enabled && (resourcesReady || terrainBounds || waterCB || boundsSource))
			ReleaseResources();
		else if (settings.Enabled)
			UpdateTerrainBounds();
		if (!settings.Enabled)
			allocationFailed = false;
		return;
	}
	D3D11_TEXTURE2D_DESC mainDesc{};
	auto* mainTexture = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN].texture;
	if (!mainTexture)
		return;
	mainTexture->GetDesc(Util::AsW32(&mainDesc));
	if (Util::IsMinimizedExtent(mainDesc.Width, mainDesc.Height) || mainDesc.Width < 64 || mainDesc.Height < 64) {
		hasHistory = prevSceneValid = false;
		return;
	}
	if (resourcesReady && (texPacked->desc.Width != mainDesc.Width || texPacked->desc.Height != mainDesc.Height)) {
		ReleaseResources();
		allocationFailed = false;
	}
	if (allocationExtent[0] != mainDesc.Width || allocationExtent[1] != mainDesc.Height) {
		allocationFailed = false;
		allocationExtent[0] = mainDesc.Width;
		allocationExtent[1] = mainDesc.Height;
	}
	if (!resourcesReady) {
		if (allocationFailed)
			return;
		try {
			AllocateResources(mainDesc);
		} catch (const std::exception& e) {
			ReleaseResources();
			allocationFailed = true;
			logger::error("Radiance Reflections allocation failed: {}", e.what());
			return;
		} catch (...) {
			ReleaseResources();
			allocationFailed = true;
			return;
		}
	}
	UpdateTerrainBounds();
	if (queuedHistoryReset.exchange(false, std::memory_order_acq_rel) || globals::state->ShouldResetHistory())
		hasHistory = prevSceneValid = false;

	ZoneScoped;

	auto context = globals::d3d::context;
	auto rts = globals::game::renderer->GetRuntimeData().renderTargets;

	// Dynamic resolution: the engine draws into the top-left of its targets.
	const float2 fullSize{ (float)mainDesc.Width, (float)mainDesc.Height };
	const float2 fullDyn = Util::ConvertToDynamic(fullSize, true);
	const uint fullW = std::clamp((uint)std::ceil(fullDyn.x), 1u, mainDesc.Width);
	const uint fullH = std::clamp((uint)std::ceil(fullDyn.y), 1u, mainDesc.Height);
	const uint workW = (fullW + 1) / 2;
	const uint workH = (fullH + 1) / 2;
	const auto frame = globals::state->frameCount;
	const void* world = globals::game::tes ? (globals::game::tes->interiorCell ? (const void*)globals::game::tes->interiorCell : (const void*)globals::game::tes->GetRuntimeData2().worldSpace) : nullptr;
	if (previousFullSize[0] != fullW || previousFullSize[1] != fullH || frame != previousFrame + 1 || world != previousWorld)
		hasHistory = prevSceneValid = false;
	previousFullSize[0] = fullW;
	previousFullSize[1] = fullH;
	previousFrame = frame;
	previousWorld = world;

	const auto& projMat = globals::game::frameBufferCached.GetCameraProj();

	PassCB cb{};
	cb.NDCToViewMul[0] = 2.0f / projMat(0, 0);
	cb.NDCToViewMul[1] = -2.0f / projMat(1, 1);
	cb.NDCToViewAdd[0] = -1.0f / projMat(0, 0);
	cb.NDCToViewAdd[1] = 1.0f / projMat(1, 1);
	cb.WorkSize[0] = workW;
	cb.WorkSize[1] = workH;
	cb.RcpWorkSize[0] = 1.0f / workW;
	cb.RcpWorkSize[1] = 1.0f / workH;
	cb.FullUVScale[0] = fullW / fullSize.x;
	cb.FullUVScale[1] = fullH / fullSize.y;
	cb.FullSize[0] = fullW;
	cb.FullSize[1] = fullH;
	cb.RcpTextureSize[0] = 1.0f / outputSize[0];
	cb.RcpTextureSize[1] = 1.0f / outputSize[1];
	cb.MaxDistance = settings.MaxDistance;
	cb.StepCount = (uint)settings.StepCount;
	cb.Thickness = settings.Thickness;
	cb.RoughnessCutoff = settings.RoughnessCutoff;
	cb.EdgeFade = settings.EdgeFade;
	cb.Strength = settings.Strength;
	cb.OcclusionStrength = settings.Occlusion;
	cb.PrevSceneValid = prevSceneValid ? 1u : 0u;
	captureSize[0] = workW;
	captureSize[1] = workH;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	cb.FrameIndex = globals::state->frameCount;
	cb.SpatialStep = 1;
	// Radiance Cascades draws before this, so its probe sources are this frame's.
	const auto& rc = globals::features::radianceCascades;
	const RadianceCascades::ProbeSources noProbes{};
	const auto& probes = rc.loaded && rc.settings.Enabled && rc.GetProbeSources().frame == frame ? rc.GetProbeSources() : noProbes;
	// RC's resolved GI lights rough surfaces: stable, because RC's screen cascades and temporal resolve
	// carry it, where the world probes alone drift as their surface cache ages out of view.
	ID3D11ShaderResourceView* rcLight = settings.WorldProbes && &probes != &noProbes ? rc.GetCompositeSRV() : nullptr;
	cb.ProbeFlags = settings.WorldProbes ? ((probes.interiorInfo ? 1u : 0u) | (probes.farLayer && probes.farSky > 0.0f ? 2u : 0u) | (rcLight ? 4u : 0u)) : 0u;
	auto& terrain = globals::features::terrainShadows;
	const bool terrainReady = settings.Terrain && !Util::IsInterior() && terrain.loaded && terrain.IsHeightMapReady() && terrain.texHeightMap;
	ID3D11ShaderResourceView* terrainHeight = terrainReady ? terrain.texHeightMap->srv.get() : nullptr;
	ID3D11ShaderResourceView* terrainShadow = terrainReady && terrain.IsShadowMapReady() ? terrain.texShadowHeight->srv.get() : nullptr;
	auto& sky = globals::features::skylighting;
	ID3D11ShaderResourceView* sunProbes = terrainReady && sky.loaded && sky.IsShadowDataReady() && sky.texShadowVisibility ? sky.texShadowVisibility->srv.get() : nullptr;
	auto& ibl = globals::features::ibl;
	const bool envIBL = terrainReady && ibl.loaded && ibl.dynamicIBLValid && ibl.envIBLTexture && ibl.skyIBLTexture;
	ID3D11ShaderResourceView* iblViews[2] = { envIBL ? ibl.envIBLTexture->srv.get() : nullptr, envIBL ? ibl.skyIBLTexture->srv.get() : nullptr };
	auto& physSky = globals::features::physicalSky;
	ID3D11ShaderResourceView* sunTr = terrainReady && physSky.IsRendering() && physSky.texTrLut ? physSky.texTrLut->srv.get() : nullptr;
	cb.TerrainFlags = (terrainHeight ? 1u : 0u) | (terrainShadow ? 2u : 0u) | (probes.albedoMap ? 4u : 0u) | (sunProbes ? 8u : 0u) | (envIBL ? 16u : 0u) | (sunTr ? 32u : 0u);
	cb.TerrainDistance = settings.TerrainDistance;
	cb.TerrainRoughness = settings.TerrainRoughness;
	cb.TerrainStrength = settings.TerrainStrength;
	cb.TerrainSteps = (uint)settings.TerrainSteps;
	cb.FarBounce = probes.farBounce;
	std::copy(std::begin(probes.albedoOrigin), std::end(probes.albedoOrigin), cb.AlbedoOrigin);
	cb.FarZenithEnabled = probes.zenithDepth != nullptr;
	ID3D11ShaderResourceView* capturePos = nullptr;
	ID3D11ShaderResourceView* captureRaw = nullptr;
	if (GetCaptureSources(capturePos, captureRaw, cb.CaptureDelta))
		cb.ProbeFlags |= 16u;
	ID3D11ShaderResourceView* bounds = terrainHeight && boundsSource.get() == terrainHeight && terrainBounds ? terrainBounds->srv.get() : nullptr;
	if (bounds)
		cb.TerrainFlags |= 64u;
	const uint flags = cb.ProbeFlags | (cb.TerrainFlags << 8) | (cb.FarZenithEnabled << 16);
	if (flags != previousFlags || terrainHeight != previousTerrain) {
		hasHistory = prevSceneValid = false;
		cb.HistoryWeight = 0;
		cb.PrevSceneValid = 0;
	}
	previousFlags = flags;
	previousTerrain = terrainHeight;
	std::copy(std::begin(probes.farDims), std::end(probes.farDims), cb.FarDims);
	cb.FarSky = probes.farSky;
	cb.InteriorStrength = probes.interiorStrength;
	passCB->Update(&cb, sizeof(cb));

	auto* depth = texDepth[current].get();
	auto* prevDepth = texDepth[current ^ 1].get();

	ID3D11Buffer* cbs[] = { passCB->CB() };
	ID3D11SamplerState* samplers[] = { pointSampler.get(), linearSampler.get(), wrapSampler.get() };
	context->CSSetConstantBuffers(1, 1, cbs);
	globals::state->BindSharedDataCS(context);
	context->CSSetSamplers(0, 3, samplers);

	ID3D11ShaderResourceView* nullSRVs[17] = {};
	ID3D11UnorderedAccessView* nullUAVs[5] = {};
	auto unbind = [&]() {
		context->CSSetShaderResources(0, 17, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 5, nullUAVs, nullptr);
	};

	// Prep: half-resolution depth, normal, roughness and radiance, then the closest-depth pyramid.
	{
		CS_GPU_PASS("RadianceReflections::Prep");
		ID3D11ShaderResourceView* srvs[] = {
			Util::GetCurrentSceneDepthSRV(),
			Util::AsReal(rts[NORMALROUGHNESS].SRV),
			Util::AsReal(rts[globals::deferred->forwardRenderTargets[0]].SRV),
			texPrevScene->srv.get(),
			Util::AsReal(rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV),
			prevDepth->srv.get(),
			texNormalWS[current ^ 1]->srv.get(),
			Util::AsReal(rts[REFLECTANCE].SRV),
		};
		ID3D11UnorderedAccessView* uavs[] = { depth->uav.get(), texNormalRough->uav.get(), texRadiance->uav.get(), uavHiZMips[0].get(), texNormalWS[current]->uav.get() };
		context->CSSetShaderResources(0, 8, srvs);
		context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		// The inactive region (including padding) must not contribute near depths.
		if (workW != texHiZ->desc.Width || workH != texHiZ->desc.Height) {
			const float farDepth[4] = { 1, 1, 1, 1 };
			context->ClearUnorderedAccessViewFloat(uavHiZMips[0].get(), farDepth);
		}
		context->CSSetShader(prepCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
		BuildHiZMips();
	}

	// Trace one lobe-sampled ray per work pixel.
	{
		CS_GPU_PASS("RadianceReflections::Trace");
		ID3D11ShaderResourceView* srvs[] = { depth->srv.get(), texNormalRough->srv.get(), texHiZ->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { texRay->uav.get(), texRayInfo->uav.get() };
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(traceCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
	}

	// Resolve reused rays and the existing off-screen fallback.
	{
		CS_GPU_PASS("RadianceReflections::Resolve");
		ID3D11ShaderResourceView* srvs[] = {
			depth->srv.get(), texNormalRough->srv.get(), texRadiance->srv.get(), texRay->srv.get(),
			probes.interiorFaces[0], probes.interiorFaces[1], probes.interiorFaces[2],
			probes.interiorFaces[3], probes.interiorFaces[4], probes.interiorFaces[5],
			probes.interiorInfo, probes.farLayer, rcLight, terrainHeight, terrainShadow, probes.albedoMap, probes.zenithDepth
		};
		ID3D11UnorderedAccessView* uavs[] = { texReflection->uav.get(), texHitDist->uav.get(), texSource[current]->uav.get() };
		context->CSSetShaderResources(0, 17, srvs);
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		ID3D11ShaderResourceView* extras[] = { sunProbes, bounds, capturePos, captureRaw, texRayInfo->srv.get() };
		context->CSSetShaderResources(18, 5, extras);
		context->CSSetShaderResources(61, 1, &sunTr);
		context->CSSetShaderResources(76, 2, iblViews);
		context->CSSetShader(resolveCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
		context->CSSetShaderResources(18, 5, nullSRVs);
		context->CSSetShaderResources(61, 1, nullSRVs);
		context->CSSetShaderResources(76, 2, nullSRVs);
	}

	// Denoise: temporal accumulation, then edge-aware a-trous passes with doubling steps.
	Texture2D* result = texReflection.get();
	if (settings.Temporal > 0.0f) {
		CS_GPU_PASS("RadianceReflections::Temporal");
		auto* history = texHistory[current].get();
		ID3D11ShaderResourceView* srvs[] = {
			texReflection->srv.get(), texHistory[current ^ 1]->srv.get(), Util::AsReal(rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV), depth->srv.get(), prevDepth->srv.get(),
			texHitDist->srv.get(), texNormalRough->srv.get(), texStats[current ^ 1]->srv.get(), texNormalWS[current]->srv.get(), texNormalWS[current ^ 1]->srv.get(), texSource[current]->srv.get(), texSource[current ^ 1]->srv.get(), terrainHeight
		};
		ID3D11UnorderedAccessView* uavs[] = { history->uav.get(), texStats[current]->uav.get() };
		context->CSSetShaderResources(0, 13, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(temporalCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
		result = history;
		hasHistory = true;
	} else {
		const float zero[4] = {};
		context->ClearUnorderedAccessViewFloat(texStats[current]->uav.get(), zero);
		hasHistory = false;
	}

	if (settings.SpatialPasses > 0) {
		CS_GPU_PASS("RadianceReflections::Spatial");
		context->CSSetShader(spatialCS.get(), nullptr, 0);
		for (int pass = 0; pass < settings.SpatialPasses; ++pass) {
			cb.SpatialStep = 1u << pass;
			passCB->Update(&cb, sizeof(cb));
			auto* target = texFiltered[pass & 1].get();
			ID3D11ShaderResourceView* srvs[] = { result->srv.get(), depth->srv.get(), texNormalRough->srv.get(), texHitDist->srv.get(), texStats[current]->srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { target->uav.get() };
			context->CSSetShaderResources(0, 5, srvs);
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
			unbind();
			result = target;
		}
	}

	// Upsample to full resolution for the deferred composite.
	{
		CS_GPU_PASS("RadianceReflections::Pack");
		ID3D11ShaderResourceView* srvs[] = { Util::GetCurrentSceneDepthSRV(), depth->srv.get(), result->srv.get(), texNormalRough->srv.get(), texHitDist->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { texPacked->uav.get() };
		context->CSSetShaderResources(0, 5, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(packCS.get(), nullptr, 0);
		context->Dispatch((fullW + 7) / 8, (fullH + 7) / 8, 1);
		unbind();
		packedReady = true;
	}

	current ^= 1;
	drawnThisFrame = true;

	ID3D11Buffer* nullCB[] = { nullptr };
	ID3D11SamplerState* nullSamplers[3] = {};
	context->CSSetConstantBuffers(1, 1, nullCB);
	context->CSSetSamplers(0, 3, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RadianceReflections::CaptureScene(ID3D11ShaderResourceView* composited)
{
	// Only a frame that was traced has this frame's constants in passCB and a matching depth.
	const bool capture = drawnThisFrame && captureCS && composited && Reflects();
	drawnThisFrame = false;
	if (!capture) {
		prevSceneValid = false;
		return;
	}
	CS_GPU_PASS("RadianceReflections::Capture");
	auto context = globals::d3d::context;
	ID3D11Buffer* cbs[] = { passCB->CB() };
	ID3D11SamplerState* samplers[] = { pointSampler.get(), linearSampler.get() };
	ID3D11UnorderedAccessView* uav = texPrevScene->uav.get();
	context->CSSetConstantBuffers(1, 1, cbs);
	globals::state->BindSharedDataCS(context);
	context->CSSetSamplers(0, 2, samplers);
	context->CSSetShaderResources(0, 1, &composited);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(captureCS.get(), nullptr, 0);
	context->Dispatch((captureSize[0] + 7) / 8, (captureSize[1] + 7) / 8, 1);

	ID3D11ShaderResourceView* nullSRV = nullptr;
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	ID3D11Buffer* nullCB = nullptr;
	ID3D11SamplerState* nullSamplers[2] = {};
	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetConstantBuffers(1, 1, &nullCB);
	context->CSSetSamplers(0, 2, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);
	prevSceneValid = true;
}

void RadianceReflections::ClearWaterBindings()
{
	auto* context = globals::d3d::context;
	if (!context)
		return;
	for (uint i = 0; i < 6; ++i) {
		if (!waterBindings[i])
			continue;
		winrt::com_ptr<ID3D11ShaderResourceView> currentView;
		context->PSGetShaderResources(kWaterSlots[i], 1, currentView.put());
		if (currentView.get() == waterBindings[i].get()) {
			ID3D11ShaderResourceView* empty = nullptr;
			context->PSSetShaderResources(kWaterSlots[i], 1, &empty);
		}
		waterBindings[i] = nullptr;
	}
	if (waterSamplersBound) {
		const uint slots[2] = { 12, 15 };
		for (uint i = 0; i < 2; ++i) {
			winrt::com_ptr<ID3D11SamplerState> bound;
			context->PSGetSamplers(slots[i], 1, bound.put());
			if (bound.get() == waterSamplers[i].get()) {
				ID3D11SamplerState* empty = nullptr;
				context->PSSetSamplers(slots[i], 1, &empty);
			}
		}
		waterSamplersBound = false;
	}
	if (waterBoundCB) {
		winrt::com_ptr<ID3D11Buffer> currentCB;
		context->PSGetConstantBuffers(9, 1, currentCB.put());
		if (currentCB.get() == waterBoundCB.get()) {
			ID3D11Buffer* empty = nullptr;
			context->PSSetConstantBuffers(9, 1, &empty);
		}
		waterBoundCB = nullptr;
	}
}

void RadianceReflections::OnDraw()
{
	if (!globals::state->currentShader || globals::state->currentShader->shaderType.get() != RE::BSShader::Type::Water || globals::game::isVR || !globals::state->ShaderEnabled(RE::BSShader::Type::Water)) {
		ClearWaterBindings();
		return;
	}
	const bool enabled = settings.Enabled && settings.WaterTerrain && !Util::IsInterior() && !globals::state->IsMainLoadingOrFlatMapOpen() && !globals::state->isMapMenuOpen;
	if (!enabled) {
		ClearWaterBindings();
		// Null constants read as zero in D3D11, including if a previous water draw used RR.
		ID3D11Buffer* empty = nullptr;
		globals::d3d::context->PSSetConstantBuffers(9, 1, &empty);
		return;
	}
	auto& terrain = globals::features::terrainShadows;
	const bool ready = enabled && terrain.loaded && terrain.IsHeightMapReady() && terrain.texHeightMap;
	ID3D11ShaderResourceView* views[6] = { ready ? terrain.texHeightMap->srv.get() : nullptr };
	WaterCB cb{};
	cb.steps = (uint)settings.TerrainSteps;
	cb.distance = settings.TerrainDistance;
	cb.strength = settings.TerrainStrength;
	cb.farBounce = 0.2f;
	if (ready) {
		cb.flags |= 1u;
		const auto& rc = globals::features::radianceCascades;
		if (rc.loaded && rc.settings.Enabled && rc.GetProbeSources().frame == globals::state->frameCount) {
			const auto& probes = rc.GetProbeSources();
			views[1] = probes.albedoMap;
			cb.farBounce = probes.farBounce;
			std::copy(std::begin(probes.albedoOrigin), std::end(probes.albedoOrigin), cb.albedoOrigin);
		}
		if (terrainBounds && boundsSource.get() == views[0]) {
			views[2] = terrainBounds->srv.get();
			cb.flags |= 64u;
		}
		if (terrain.IsShadowMapReady())
			cb.flags |= 2u;
		if (views[1])
			cb.flags |= 4u;
		const auto& sky = globals::features::skylighting;
		if (sky.loaded && sky.IsShadowDataReady() && sky.texShadowVisibility) {
			views[5] = sky.texShadowVisibility->srv.get();
			cb.flags |= 8u;
		}
		const auto& ibl = globals::features::ibl;
		if (ibl.loaded && ibl.dynamicIBLValid && ibl.envIBLTexture && ibl.skyIBLTexture)
			cb.flags |= 16u;
		const auto& ps = globals::features::physicalSky;
		if (ps.IsRendering() && ps.texTrLut)
			cb.flags |= 32u;
	}
	if (enabled && GetCaptureSources(views[3], views[4], cb.captureDelta))
		cb.flags |= 128u;
	auto* context = globals::d3d::context;
	try {
		if (!waterSamplers[0] || !waterSamplers[1]) {
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
			desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.MaxAnisotropy = 1;
			desc.MaxLOD = D3D11_FLOAT32_MAX;
			winrt::com_ptr<ID3D11SamplerState> point, linear;
			DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, point.put()));
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&desc, linear.put()));
			waterSamplers[0] = std::move(point);
			waterSamplers[1] = std::move(linear);
		}
		if (!waterCB)
			waterCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<WaterCB>(), "RadianceReflections::WaterCB");
		if (!waterCBValid || std::memcmp(&previousWaterCB, &cb, sizeof(cb)) != 0) {
			waterCB->Update(cb);
			previousWaterCB = cb;
			waterCBValid = true;
		}
		ID3D11Buffer* buffer = waterCB->CB();
		context->PSSetConstantBuffers(9, 1, &buffer);
		waterBoundCB.copy_from(buffer);
		ID3D11SamplerState* point = waterSamplers[0].get();
		ID3D11SamplerState* linear = waterSamplers[1].get();
		context->PSSetSamplers(12, 1, &point);
		context->PSSetSamplers(15, 1, &linear);
		waterSamplersBound = true;
		for (uint i = 0; i < 6; ++i) {
			context->PSSetShaderResources(kWaterSlots[i], 1, &views[i]);
			waterBindings[i].copy_from(views[i]);
		}
	} catch (...) {
		ClearWaterBindings();
	}
}

#undef I18N_KEY_PREFIX
