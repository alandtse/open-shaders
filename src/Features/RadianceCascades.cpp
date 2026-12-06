#include "RadianceCascades.h"

#include "Deferred.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Utils/D3D.h"
#include "Utils/RenderExtent.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceCascades::Settings,
	Enabled,
	ExteriorResolution,
	CascadeCount,
	BaseInterval,
	StepCount,
	Thickness,
	Strength,
	AOCascades,
	LightScene,
	Temporal,
	FarLayer,
	FarBounce,
	FarSky,
	InteriorLayer,
	InteriorStrength,
	InteriorBlend)

#define I18N_KEY_PREFIX "feature.radiance_cascades."

void RadianceCascades::RestoreDefaultSettings()
{
	settings = {};
}

void RadianceCascades::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings();
}

void RadianceCascades::SaveSettings(json& o_json)
{
	o_json = settings;
}

void RadianceCascades::ValidateSettings()
{
	settings.ExteriorResolution = std::clamp(settings.ExteriorResolution, (int)kExteriorHalf, (int)kExteriorResolutionCount - 1);
	settings.CascadeCount = std::clamp(settings.CascadeCount, 1, kMaxCascades);
	settings.BaseInterval = std::clamp(settings.BaseInterval, 1.0f, 32.0f);
	settings.StepCount = std::clamp(settings.StepCount, 2, 32);
	settings.Thickness = std::clamp(settings.Thickness, 1.0f, 500.0f);
	settings.Strength = std::clamp(settings.Strength, 0.0f, 10.0f);
	settings.AOCascades = std::clamp(settings.AOCascades, 1, kMaxCascades);
	settings.Temporal = std::clamp(settings.Temporal, 0.0f, 0.95f);
	settings.FarBounce = std::clamp(settings.FarBounce, 0.0f, 1.0f);
	settings.FarSky = std::clamp(settings.FarSky, 0.0f, 1.0f);
	settings.InteriorStrength = std::clamp(settings.InteriorStrength, 0.0f, 10.0f);
	settings.InteriorBlend = std::clamp(settings.InteriorBlend, 0.02f, 1.0f);
}

void RadianceCascades::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Experimental indirect lighting and AO."));

	ImGui::Checkbox(T(TKEY("light_scene"), "Light the Scene"), &settings.LightScene);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("light_scene_tooltip"), "Applies this indirect light and AO to the scene. Off, it still runs so the debug views can be inspected."));
	if (settings.Enabled && settings.LightScene && !LightsScene())
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("light_scene_ssgi_on"), "Not lighting the scene: turn off Screen Space GI, which provides its own indirect light."));

	ImGui::SeparatorText(T(TKEY("near_layer"), "Near Layer"));
	ImGui::SliderInt(T(TKEY("cascade_count"), "Cascades"), &settings.CascadeCount, 1, kMaxCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("cascade_count_tooltip"), "Each cascade reaches four times further than the last."));
	ImGui::SliderFloat(T(TKEY("base_interval"), "First Ray Length"), &settings.BaseInterval, 1.0f, 32.0f, "%.1f px");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("base_interval_tooltip"), "Ray length of the first cascade, in half-resolution pixels. Longer reaches further but blurs contact shadows."));
	ImGui::SliderInt(T(TKEY("step_count"), "Steps"), &settings.StepCount, 2, 32);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("step_count_tooltip"), "Depth samples per ray. The main cost control."));
	ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 1.0f, 500.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("thickness_tooltip"), "How deep surfaces on screen are assumed to be, in game units. Higher blocks more light behind thin objects."));
	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, 10.0f, "%.2f");
	ImGui::SliderInt(T(TKEY("ao_cascades"), "AO Range"), &settings.AOCascades, 1, kMaxCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_cascades_tooltip"), "How many cascades darken the AO. Higher spreads it further from corners."));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.95f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "How much of the previous frame is kept. Higher hides the probe grid but trails more in motion."));

	ImGui::SeparatorText(T(TKEY("far_layer"), "Far Layer"));
	ImGui::Checkbox(T(TKEY("far_enabled"), "Outdoor Far Layer"), &settings.FarLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_enabled_tooltip"), "Light from beyond the screen-space reach, from probes on Skylighting's grid. Needs Skylighting; outdoors only."));
	if (settings.Enabled && settings.FarLayer && !skyAvailable)
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("far_needs_skylighting"), "Far layer inactive: Skylighting is not loaded."));
	ImGui::SliderFloat(T(TKEY("far_bounce"), "Bounce Albedo"), &settings.FarBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_bounce_tooltip"), "How bright the sunlit surroundings are assumed to be. Sets the strength of sunlight bounced in from far away."));
	ImGui::SliderFloat(T(TKEY("far_sky"), "Sky Light"), &settings.FarSky, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_sky_tooltip"), "Adds the sky's light to the far layer. Keep at 0 while the game's ambient is still applied, or the sky is counted twice."));
	ImGui::RadioButton(T(TKEY("exterior_half"), "Half Resolution"), &settings.ExteriorResolution, kExteriorHalf);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("exterior_quarter"), "Quarter Resolution"), &settings.ExteriorResolution, kExteriorQuarter);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_resolution_tooltip"), "Outdoor radiance probes relative to Skylighting's grid. Quarter uses far less memory but blurs light across walls more."));

	ImGui::SeparatorText(T(TKEY("interior_layer"), "Interior Layer"));
	ImGui::Checkbox(T(TKEY("interior_enabled"), "Interior Layer"), &settings.InteriorLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_enabled_tooltip"), "Indoors, remembers surfaces seen on screen and lights the scene from them after they leave view, through probes around the camera."));
	ImGui::SliderFloat(T(TKEY("interior_strength"), "Interior Strength"), &settings.InteriorStrength, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("interior_blend"), "Interior Response"), &settings.InteriorBlend, 0.02f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_blend_tooltip"), "How fast interior probes follow changes in lighting. Lower is steadier, higher reacts faster to lights turning on or off."));

	ValidateSettings();
}

void RadianceCascades::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text(T(TKEY("output_size"), "Near output: %u x %u"), outputSize[0], outputSize[1]);
	ImGui::Text(T(TKEY("cascade_size"), "Cascade texture: %u x %u"), cascadeTexSize[0], cascadeTexSize[1]);
	ImGui::Text(T(TKEY("far_size"), "Far layer: %u x %u x %u (%s)"), farDims[0], farDims[1], farDims[2],
		FarLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	ImGui::Text(T(TKEY("interior_status"), "Interior layer: %s"),
		InteriorLayerActive() ? T(TKEY("far_active"), "active") : T(TKEY("far_inactive"), "inactive"));
	ImGui::Text("%s", ShadersReady() ? T(TKEY("shader_ok"), "Shaders: compiled") : T(TKEY("shader_missing"), "Shaders: failed to compile"));

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);
	BUFFER_VIEWER_NODE(texIrradianceAO[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texPacked, debugRescale)
	BUFFER_VIEWER_NODE(texRadiance, debugRescale)
	BUFFER_VIEWER_NODE(texCascade[0], debugRescale)
	BUFFER_VIEWER_NODE(texCascade[1], debugRescale)
}

void RadianceCascades::SetupResources()
{
	// Boot does not allocate GI resources for this alpha feature.
	ReleaseResources();
	allocationFailed = false;
	if (!globals::game::isVR)
		CompileShaders();
}

void RadianceCascades::ReleaseResources()
{
	passCB.reset();
	for (auto& tex : texDepthNormal)
		tex.reset();
	for (auto& tex : texIrradianceAO)
		tex.reset();
	for (auto& tex : texCascade)
		tex.reset();
	texRadiance.reset();
	uavRadianceMip0 = nullptr;
	texPacked.reset();
	texFar.reset();
	interiorKeys.reset();
	interiorAccums.reset();
	interiorEntries.reset();
	interiorProbes.reset();
	for (auto& tex : interiorFaces)
		tex.reset();
	pointSampler = nullptr;
	linearSampler = nullptr;
	wrapSampler = nullptr;
	resourcesReady = false;
	packedReady = false;
	hasHistory = false;
	interiorNeedsReset = true;
	interiorOwner = nullptr;
	current = 0;
}

bool RadianceCascades::EnsureResources()
{
	if (resourcesReady)
		return true;
	if (allocationFailed)
		return false;
	try {
		auto device = globals::d3d::device;
		passCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<PassCB>(), "RadianceCascades::PassCB");

		D3D11_TEXTURE2D_DESC mainDesc{};
		globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture->GetDesc(Util::AsW32(&mainDesc));
		outputSize[0] = std::max(1u, (mainDesc.Width + 1) / 2);
		outputSize[1] = std::max(1u, (mainDesc.Height + 1) / 2);

		auto makeTex = [](uint w, uint h, DXGI_FORMAT fmt, uint mips, const char* name, bool rt = false) {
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

		texDepthNormal[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, "RadianceCascades::DepthNormalA");
		texDepthNormal[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, "RadianceCascades::DepthNormalB");
		texIrradianceAO[0] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::IrradianceAOA");
		texIrradianceAO[1] = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::IrradianceAOB");
		texPacked = makeTex(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::Packed");

		// Radiance needs a render-target binding for GenerateMips, so its mip-0 UAV is made by hand.
		texRadiance = makeTex(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, Util::MipChainLength(outputSize[0], outputSize[1], 6), "RadianceCascades::Radiance", true);
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = 0 }
			};
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiance->resource.get(), &uavDesc, uavRadianceMip0.put()));
			Util::SetResourceName(uavRadianceMip0.get(), "RadianceCascades::Radiance UAV mip0");
		}

		// Every cascade fills the same texel count: probes halve per axis as directions double per axis.
		// Cascade 0's grid, plus one extra tile of the widest cascade for the rounding at the edges.
		const uint tileMax = kTile0 << (kMaxCascades - 1);
		cascadeTexSize[0] = ((outputSize[0] + kProbeSpacing0 - 1) / kProbeSpacing0) * kTile0 + tileMax;
		cascadeTexSize[1] = ((outputSize[1] + kProbeSpacing0 - 1) / kProbeSpacing0) * kTile0 + tileMax;
		texCascade[0] = makeTex(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeA");
		texCascade[1] = makeTex(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeB");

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
		Util::SetResourceName(pointSampler.get(), "RadianceCascades::PointSampler");
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
		Util::SetResourceName(linearSampler.get(), "RadianceCascades::LinearSampler");

		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, wrapSampler.put()));
		Util::SetResourceName(wrapSampler.get(), "RadianceCascades::LinearWrapSampler");

		resourcesReady = true;
		return true;
	} catch (const std::exception& e) {
		logger::error("[RadianceCascades] Resource allocation failed: {}", e.what());
	} catch (...) {
		logger::error("[RadianceCascades] Resource allocation failed");
	}
	ReleaseResources();
	allocationFailed = true;
	return false;
}

void RadianceCascades::SetupInteriorResources()
{
	struct alignas(16) Accum { uint r, g, b, count; };
	struct alignas(16) Entry { float r, g, b, age; };
	struct alignas(16) Probe { uint words[12]; uint tag; uint pad[3]; };
	static_assert(sizeof(Probe) == 64);

	const uint slots = kInteriorCacheLevels * kInteriorCacheSlots;
	const uint probes = kInteriorProbeDim * kInteriorProbeDim * kInteriorProbeDim;
	auto make = [](uint count, D3D11_BUFFER_DESC desc, const char* name) {
		auto buffer = eastl::make_unique<StructuredBuffer>(desc, count, name);
		buffer->CreateSRV();
		buffer->CreateUAV();
		return buffer;
	};
	interiorKeys = make(slots, StructuredBufferDesc<uint>((uint64_t)slots, true, false), "RadianceCascades::InteriorCacheKeys");
	interiorAccums = make(slots, StructuredBufferDesc<Accum>((uint64_t)slots, true, false), "RadianceCascades::InteriorCacheAccums");
	interiorEntries = make(slots, StructuredBufferDesc<Entry>((uint64_t)slots, true, false), "RadianceCascades::InteriorCacheEntries");
	interiorProbes = make(probes, StructuredBufferDesc<Probe>((uint64_t)probes, true, false), "RadianceCascades::InteriorProbes");

	D3D11_TEXTURE3D_DESC desc = {
		.Width = kInteriorProbeDim,
		.Height = kInteriorProbeDim,
		.Depth = kInteriorProbeDim,
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R11G11B10_FLOAT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = desc.Depth }
	};
	static constexpr const char* kFaceNames[6] = {
		"RadianceCascades::InteriorFacePX", "RadianceCascades::InteriorFaceNX", "RadianceCascades::InteriorFacePY",
		"RadianceCascades::InteriorFaceNY", "RadianceCascades::InteriorFacePZ", "RadianceCascades::InteriorFaceNZ"
	};
	for (int f = 0; f < 6; ++f) {
		interiorFaces[f] = eastl::make_unique<Texture3D>(desc, kFaceNames[f]);
		interiorFaces[f]->CreateSRV(srvDesc);
		interiorFaces[f]->CreateUAV(uavDesc);
	}
	interiorNeedsReset = true;
}

bool RadianceCascades::InteriorLayerActive() const
{
	return settings.InteriorLayer && interiorAgeCS && interiorInjectCS && interiorProbeCS && interiorPublishCS &&
	       interiorKeys && interiorAccums && interiorEntries && interiorProbes && interiorFaces[5] && Util::IsInterior();
}

void RadianceCascades::DrawInterior(PassCB& cb)
{
	CS_GPU_PASS("RadianceCascades::InteriorLayer");
	auto context = globals::d3d::context;

	// The caches hold world positions; another cell can reuse the same coordinates.
	const void* owner = nullptr;
	if (auto* tes = globals::game::tes)
		owner = tes->interiorCell ? (const void*)tes->interiorCell : (const void*)tes->GetRuntimeData2().worldSpace;
	if (owner != interiorOwner) {
		interiorOwner = owner;
		interiorNeedsReset = true;
		hasHistory = false;
	}

	const auto camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float cameraPosition[3] = { camera.x, camera.y, camera.z };
	for (int a = 0; a < 3; ++a)
		cb.InteriorBase[a] = (int)std::floor(cameraPosition[a] / kInteriorProbeSpacing) - (int)kInteriorProbeDim / 2;
	cb.InteriorReset = interiorNeedsReset ? 1u : 0u;
	interiorNeedsReset = false;
	passCB->Update(&cb, sizeof(cb));

	ID3D11UnorderedAccessView* nullUAVs[6] = {};
	ID3D11ShaderResourceView* nullSRVs[2] = {};
	const uint slots = kInteriorCacheLevels * kInteriorCacheSlots;
	const uint probeGroups = (kInteriorProbeDim + 3) / 4;

	// Age (and on reset, clear) the cache cells and probe records.
	{
		ID3D11UnorderedAccessView* uavs[] = { interiorKeys->UAV(), interiorAccums->UAV(), interiorEntries->UAV(), interiorProbes->UAV() };
		context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
		context->CSSetShader(interiorAgeCS.get(), nullptr, 0);
		context->Dispatch((slots + 63) / 64, 1, 1);
		context->CSSetUnorderedAccessViews(0, 4, nullUAVs, nullptr);
	}
	// Inject a sixteenth of this frame's pixels.
	{
		ID3D11ShaderResourceView* srvs[] = { texDepthNormal[current]->srv.get(), texRadiance->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { interiorKeys->UAV(), interiorAccums->UAV() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(interiorInjectCS.get(), nullptr, 0);
		context->Dispatch((cb.WorkSize[0] / 4 + 8) / 8, (cb.WorkSize[1] / 4 + 8) / 8, 1);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	}
	// Gather an eighth of the probes from the cache.
	{
		ID3D11ShaderResourceView* srvs[] = { interiorKeys->SRV(), interiorEntries->SRV() };
		ID3D11UnorderedAccessView* uavs[] = { interiorProbes->UAV() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(interiorProbeCS.get(), nullptr, 0);
		context->Dispatch(probeGroups, probeGroups, probeGroups);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	}
	// Publish the records to the face textures the resolve filters.
	{
		ID3D11ShaderResourceView* srvs[] = { interiorProbes->SRV() };
		ID3D11UnorderedAccessView* uavs[6];
		for (int f = 0; f < 6; ++f)
			uavs[f] = interiorFaces[f]->uav.get();
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
		context->CSSetShader(interiorPublishCS.get(), nullptr, 0);
		context->Dispatch(probeGroups, probeGroups, probeGroups);
		context->CSSetShaderResources(0, 1, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 6, nullUAVs, nullptr);
	}
}

void RadianceCascades::SetupFarResources(const SkylightingInputs& skylighting)
{
	const uint div = settings.ExteriorResolution == kExteriorQuarter ? 4u : 2u;
	const uint dims[3] = { std::max(1u, skylighting.dimensions[0] / div), std::max(1u, skylighting.dimensions[1] / div), std::max(1u, skylighting.dimensions[2] / div) };
	if (texFar && std::equal(std::begin(dims), std::end(dims), std::begin(farDims)))
		return;

	D3D11_TEXTURE3D_DESC desc = {
		.Width = dims[0],
		.Height = dims[1],
		.Depth = dims[2] * 6,
		.MipLevels = 1,
		.Format = DXGI_FORMAT_R11G11B10_FLOAT,
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
	};
	auto newFar = eastl::make_unique<Texture3D>(desc, "RadianceCascades::FarLayer");
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
	};
	newFar->CreateSRV(srvDesc);
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
		.Format = desc.Format,
		.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
		.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = desc.Depth }
	};
	newFar->CreateUAV(uavDesc);
	texFar = std::move(newFar);
	std::copy(std::begin(dims), std::end(dims), farDims);
	hasHistory = false;
}

bool RadianceCascades::FarLayerActive() const
{
	return settings.FarLayer && farCS && texFar && !Util::IsInterior() && skyAvailable;
}

void RadianceCascades::GameLoaded()
{
	queuedHistoryReset.store(true, std::memory_order_release);
}

void RadianceCascades::OnSceneTransitionReset(bool)
{
	GameLoaded();
}

void RadianceCascades::ClearShaderCache()
{
	hasHistory = false;
	packedReady = false;
	interiorNeedsReset = true;
	allocationFailed = false;
	if (!globals::game::isVR)
		CompileShaders();
}

void RadianceCascades::CompileShaders()
{
	auto compile = [](const wchar_t* path) {
		winrt::com_ptr<ID3D11ComputeShader> cs;
		if (auto raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path, {}, "cs_5_0")))
			cs.attach(raw);
		return cs;
	};
	prepCS = compile(L"Data\\Shaders\\RadianceCascades\\PrepCS.hlsl");
	cascadeCS = compile(L"Data\\Shaders\\RadianceCascades\\CascadeCS.hlsl");
	resolveCS = compile(L"Data\\Shaders\\RadianceCascades\\ResolveCS.hlsl");
	packCS = compile(L"Data\\Shaders\\RadianceCascades\\PackCS.hlsl");
	farCS = compile(L"Data\\Shaders\\RadianceCascades\\FarUpdateCS.hlsl");
	interiorAgeCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorAgeCS.hlsl");
	interiorInjectCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorInjectCS.hlsl");
	interiorProbeCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorProbeCS.hlsl");
	interiorPublishCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorPublishCS.hlsl");
	if (!(interiorAgeCS && interiorInjectCS && interiorProbeCS && interiorPublishCS))
		logger::warn("[RadianceCascades] An interior layer shader failed to compile; the near layer runs without it.");
	if (!farCS)
		logger::warn("[RadianceCascades] The far layer shader failed to compile; the near layer runs without it.");
	if (!ShadersReady())
		logger::warn("[RadianceCascades] A near layer shader failed to compile; the feature stays inactive.");
}

ID3D11ShaderResourceView* RadianceCascades::GetOutputSRV() const
{
	return (loaded && settings.Enabled && ShadersReady() && resourcesReady && hasHistory) ? texIrradianceAO[current ^ 1]->srv.get() : nullptr;
}

bool RadianceCascades::LightsScene() const
{
	return loaded && !globals::game::isVR && settings.Enabled && settings.LightScene && ShadersReady() && !ssgiActive;
}

ID3D11ShaderResourceView* RadianceCascades::GetCompositeSRV() const
{
	return packedReady && texPacked && LightsScene() ? texPacked->srv.get() : nullptr;
}

void RadianceCascades::Draw(bool a_ssgiActive, const SkylightingInputs& skylighting)
{
	ssgiActive = a_ssgiActive;
	skyAvailable = skylighting.probes && skylighting.shadows;
	packedReady = false;
	if (!settings.Enabled || globals::game::isVR) {
		if (resourcesReady)
			ReleaseResources();
		allocationFailed = false;
		return;
	}
	if (!ShadersReady() || globals::state->IsMainLoadingOrFlatMapOpen() || globals::state->isMapMenuOpen) {
		hasHistory = false;
		interiorNeedsReset = true;
		return;
	}
	D3D11_TEXTURE2D_DESC mainDesc{};
	auto* mainTexture = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture;
	if (!mainTexture)
		return;
	mainTexture->GetDesc(Util::AsW32(&mainDesc));
	if (Util::IsMinimizedExtent(mainDesc.Width, mainDesc.Height)) {
		hasHistory = false;
		return;
	}
	if (resourcesReady && (texPacked->desc.Width != mainDesc.Width || texPacked->desc.Height != mainDesc.Height)) {
		ReleaseResources();
		allocationFailed = false;
	}
	if (!EnsureResources())
		return;
	if (queuedHistoryReset.exchange(false, std::memory_order_acq_rel) || globals::state->ShouldResetHistory()) {
		hasHistory = false;
		interiorNeedsReset = true;
	}

	CS_GPU_PASS("RadianceCascades::Draw");

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto rts = renderer->GetRuntimeData().renderTargets;

	// Dynamic resolution: the engine draws into the top-left of its targets.
	const float2 fullSize{ (float)texPacked->desc.Width, (float)texPacked->desc.Height };
	const float2 fullDyn = Util::ConvertToDynamic(fullSize, true);
	const uint fullW = std::clamp((uint)std::ceil(fullDyn.x), 1u, texPacked->desc.Width);
	const uint fullH = std::clamp((uint)std::ceil(fullDyn.y), 1u, texPacked->desc.Height);
	const uint workW = (fullW + 1) / 2;
	const uint workH = (fullH + 1) / 2;
	const uint frame = globals::state->frameCount;
	if (previousWorkSize[0] != workW || previousWorkSize[1] != workH ||
		previousFullSize[0] != fullW || previousFullSize[1] != fullH || frame != previousFrame + 1)
		hasHistory = false;
	previousWorkSize[0] = workW;
	previousWorkSize[1] = workH;
	previousFullSize[0] = fullW;
	previousFullSize[1] = fullH;
	previousFrame = frame;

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
	cb.CascadeCount = (uint)settings.CascadeCount;
	cb.StepCount = (uint)settings.StepCount;
	cb.Thickness = settings.Thickness;
	cb.Strength = settings.Strength;
	cb.AOCascades = (uint)settings.AOCascades;
	cb.FrameIndex = globals::state->frameCount;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	// Probe grid offset and ray rotation from the R2 and golden-ratio sequences. Upscalers jitter
	// the camera along Halton(2,3); a different low-discrepancy sequence keeps the two from lining
	// up into a pattern the upscaler would accumulate.
	const double n = (double)(globals::state->frameCount % 1024);
	cb.ProbeJitter[0] = (float)std::fmod(0.5 + n * 0.7548776662466927, 1.0);
	cb.ProbeJitter[1] = (float)std::fmod(0.5 + n * 0.5698402909980532, 1.0);
	cb.DirectionOffset = 0.0f;  // per-frame ray rotation reads as swimming noise; kept fixed
	cb.RcpTextureSize[0] = 1.0f / outputSize[0];
	cb.RcpTextureSize[1] = 1.0f / outputSize[1];
	// Optional layers allocate only when used. On failure retain the near layer.
	if (settings.FarLayer && farCS && skyAvailable && !Util::IsInterior()) {
		try {
			SetupFarResources(skylighting);
		} catch (...) {
			texFar.reset();
			settings.FarLayer = false;
			logger::warn("[RadianceCascades] Far layer allocation failed; disabled");
		}
	} else if (!settings.FarLayer) {
		texFar.reset();
	}
	if (settings.InteriorLayer && interiorAgeCS && interiorInjectCS && interiorProbeCS && interiorPublishCS && Util::IsInterior() && !interiorKeys) {
		try {
			SetupInteriorResources();
		} catch (...) {
			interiorKeys.reset();
			interiorAccums.reset();
			interiorEntries.reset();
			interiorProbes.reset();
			for (auto& tex : interiorFaces)
				tex.reset();
			settings.InteriorLayer = false;
			logger::warn("[RadianceCascades] Interior layer allocation failed; disabled");
		}
	}
	const bool farActive = FarLayerActive();
	const bool farZenithActive = farActive && skylighting.zenithDepth;
	const bool farCoverageActive = farZenithActive && skylighting.coverage;
	std::copy(std::begin(farDims), std::end(farDims), cb.FarDims);
	cb.FarEnabled = farActive ? 1u : 0u;
	cb.FarBounce = settings.FarBounce;
	cb.FarSky = settings.FarSky;
	cb.FarZenithEnabled = farZenithActive ? 1u : 0u;
	cb.FarCoverageEnabled = farCoverageActive ? 1u : 0u;
	const bool interiorActive = InteriorLayerActive();
	const bool inInterior = Util::IsInterior();
	if (inInterior != previousInterior || farActive != previousFarActive || farZenithActive != previousFarZenithActive ||
		farCoverageActive != previousFarCoverageActive || interiorActive != previousInteriorActive)
		hasHistory = false;
	previousInterior = inInterior;
	previousFarActive = farActive;
	previousFarZenithActive = farZenithActive;
	previousFarCoverageActive = farCoverageActive;
	previousInteriorActive = interiorActive;
	cb.InteriorEnabled = interiorActive ? 1u : 0u;
	cb.InteriorStrength = settings.InteriorStrength;
	cb.InteriorBlend = settings.InteriorBlend;
	if (!interiorActive)
		interiorNeedsReset = true;
	else if (interiorNeedsReset)
		hasHistory = false;

	ID3D11Buffer* cbs[] = { passCB->CB() };
	ID3D11SamplerState* samplers[] = { pointSampler.get(), linearSampler.get(), wrapSampler.get() };
	context->CSSetConstantBuffers(1, 1, cbs);
	globals::state->BindSharedDataCS(context);
	context->CSSetSamplers(0, 3, samplers);

	auto* depthNormal = texDepthNormal[current].get();
	auto* prevDepthNormal = texDepthNormal[current ^ 1].get();
	auto* irradianceAO = texIrradianceAO[current].get();
	auto* prevIrradianceAO = texIrradianceAO[current ^ 1].get();

	ID3D11ShaderResourceView* nullSRVs[13] = {};
	ID3D11UnorderedAccessView* nullUAVs[2] = {};
	auto unbind = [&]() {
		context->CSSetShaderResources(0, ARRAYSIZE(nullSRVs), nullSRVs);
		context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	};

	// Prep: half-resolution depth, normal and radiance.
	{
		CS_GPU_PASS("RadianceCascades::Prep");
		passCB->Update(&cb, sizeof(cb));
		ID3D11ShaderResourceView* srvs[] = {
			Util::GetCurrentSceneDepthSRV(),
			Util::AsReal(rts[NORMALROUGHNESS].SRV),
			Util::AsReal(rts[globals::deferred->forwardRenderTargets[0]].SRV),
		};
		ID3D11UnorderedAccessView* uavs[] = { depthNormal->uav.get(), uavRadianceMip0.get() };
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		// Under dynamic resolution only the top-left WorkSize region is written; clear the rest so
		// its stale contents never reach the mip chain.
		if (workW < outputSize[0] || workH < outputSize[1]) {
			const float zero[4] = {};
			context->ClearUnorderedAccessViewFloat(uavRadianceMip0.get(), zero);
		}
		context->CSSetShader(prepCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
		context->GenerateMips(texRadiance->srv.get());
	}

	// Far layer: rebuilt from Skylighting's probes every frame.
	if (farActive) {
		CS_GPU_PASS("RadianceCascades::FarLayer");
		passCB->Update(&cb, sizeof(cb));
		ID3D11ShaderResourceView* srvs[] = {
			skylighting.probes,
			skylighting.shadows,
			farCoverageActive ? skylighting.zenithDepth : nullptr,
			farCoverageActive ? skylighting.coverage : nullptr,
		};
		ID3D11UnorderedAccessView* uavs[] = { texFar->uav.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(farCS.get(), nullptr, 0);
		context->Dispatch((farDims[0] + 3) / 4, (farDims[1] + 3) / 4, (farDims[2] + 3) / 4);
		unbind();
	}

	// Cascades, top down. Each merges the one above it, ping-ponging between two textures.
	int write = 0;
	{
		CS_GPU_PASS("RadianceCascades::Cascades");
		context->CSSetShader(cascadeCS.get(), nullptr, 0);
		for (int c = settings.CascadeCount - 1; c >= 0; --c) {
			const uint spacing = kProbeSpacing0 << c;
			const uint tile = kTile0 << c;
			const uint parentSpacing = spacing * 2;
			const float pow4 = std::pow(4.0f, (float)c);

			cb.CascadeIndex = (uint)c;
			cb.ProbeSpacing = spacing;
			cb.TileSize = tile;
			cb.IntervalStart = c == 0 ? 0.0f : settings.BaseInterval * (pow4 - 1.0f) / 3.0f;
			cb.IntervalLength = settings.BaseInterval * pow4;
			cb.ParentProbes[0] = (workW + parentSpacing - 1) / parentSpacing;
			cb.ParentProbes[1] = (workH + parentSpacing - 1) / parentSpacing;
			passCB->Update(&cb, sizeof(cb));

			const uint probesX = (workW + spacing - 1) / spacing;
			const uint probesY = (workH + spacing - 1) / spacing;
			const uint texW = std::min(probesX * tile, cascadeTexSize[0]);
			const uint texH = std::min(probesY * tile, cascadeTexSize[1]);

			ID3D11ShaderResourceView* srvs[] = { depthNormal->srv.get(), texRadiance->srv.get(), texCascade[write ^ 1]->srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { texCascade[write]->uav.get() };
			context->CSSetShaderResources(0, 3, srvs);
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->Dispatch((texW + 7) / 8, (texH + 7) / 8, 1);
			unbind();
			write ^= 1;
		}
	}

	if (interiorActive) {
		DrawInterior(cb);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	// Resolve cascade 0 (the last one written) into per-pixel irradiance and AO.
	{
		CS_GPU_PASS("RadianceCascades::Resolve");
		cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
		cb.CascadeIndex = 0;
		cb.ProbeSpacing = kProbeSpacing0;
		cb.TileSize = kTile0;
		passCB->Update(&cb, sizeof(cb));

		ID3D11ShaderResourceView* srvs[] = {
			depthNormal->srv.get(),
			texCascade[write ^ 1]->srv.get(),
			prevIrradianceAO->srv.get(),
			Util::AsReal(rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV),
			prevDepthNormal->srv.get(),
			farActive ? texFar->srv.get() : nullptr,
			interiorActive ? interiorFaces[0]->srv.get() : nullptr,
			interiorActive ? interiorFaces[1]->srv.get() : nullptr,
			interiorActive ? interiorFaces[2]->srv.get() : nullptr,
			interiorActive ? interiorFaces[3]->srv.get() : nullptr,
			interiorActive ? interiorFaces[4]->srv.get() : nullptr,
			interiorActive ? interiorFaces[5]->srv.get() : nullptr,
			farZenithActive ? skylighting.zenithDepth : nullptr,
		};
		ID3D11UnorderedAccessView* uavs[] = { irradianceAO->uav.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(resolveCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		unbind();
	}

	// Upsample to full resolution for the deferred composite.
	if (LightsScene()) {
		CS_GPU_PASS("RadianceCascades::Pack");
		ID3D11ShaderResourceView* srvs[] = { Util::GetCurrentSceneDepthSRV(), depthNormal->srv.get(), irradianceAO->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { texPacked->uav.get() };
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		if (fullW < texPacked->desc.Width || fullH < texPacked->desc.Height) {
			const float neutral[4] = { 0, 0, 0, 1 };
			context->ClearUnorderedAccessViewFloat(texPacked->uav.get(), neutral);
		}
		context->CSSetShader(packCS.get(), nullptr, 0);
		context->Dispatch((fullW + 7) / 8, (fullH + 7) / 8, 1);
		unbind();
		packedReady = true;
	}

	hasHistory = true;
	current ^= 1;

	ID3D11Buffer* nullCB[] = { nullptr };
	ID3D11SamplerState* nullSamplers[3] = {};
	context->CSSetConstantBuffers(1, 1, nullCB);
	context->CSSetSamplers(0, 3, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);
}

#undef I18N_KEY_PREFIX
