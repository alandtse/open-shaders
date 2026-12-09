#include "RadianceCascades.h"

#include <DDSTextureLoader.h>

#include "Deferred.h"
#include "Features/IBL.h"
#include "Features/TerrainShadows.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"
#include "Utils/RadiancePassBindings.h"
#include "Utils/RenderExtent.h"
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
	AOPower,
	AOSource,
	AOQuality,
	AORadius,
	LightScene,
	Temporal,
	FarLayer,
	FarBounce,
	FarSky,
	FarMeasureAlbedo,
	TracedAmbient,
	ReplaceAmbient,
	InteriorAmbient,
	ExteriorAmbient,
	MultiBounce,
	InteriorLayer,
	InteriorStrength,
	InteriorBlend,
	InteriorScreenReach,
	InteriorAmbientBounce)

#define I18N_KEY_PREFIX "feature.radiance_cascades."

namespace
{
	eastl::unique_ptr<Texture2D> MakeTexture(uint w, uint h, DXGI_FORMAT fmt, uint mips, const char* name, bool rt = false)
	{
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
	}

	constexpr const char* kAOSampleCounts[RadianceCascades::kAOQualityCount] = { "8", "12", "16", "24" };
	constexpr float kAOMaxScreenRadius = 0.2f;
	constexpr float kAOMipBias = -4.0f;
	constexpr float kAOMaxSlopeCompensation = 4.0f;
	constexpr float kAOBackfaceThreshold = 0.5f;
	constexpr float kAOFilterDepthSensitivity = 512.0f;
	constexpr float kAOFilterNormalSensitivity = 128.0f;

	uint AOMipCount(uint width, uint height, uint maxMips)
	{
		uint mips = 1;
		while (mips < maxMips && (std::min(width, height) >> mips) >= 32)
			++mips;
		return mips;
	}

	uint HashFrame(uint frame)
	{
		uint seed = frame * 0x9E3779B9u;
		seed ^= seed >> 16;
		seed *= 0x85EBCA6Bu;
		seed ^= seed >> 13;
		seed *= 0xC2B2AE35u;
		return seed ^ (seed >> 16);
	}
}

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
	settings.AOPower = Util::ClampFinite(settings.AOPower, 0.0f, 6.0f, Settings{}.AOPower);
	settings.AOSource = std::clamp(settings.AOSource, (int)kAOCascades, (int)kAOSourceCount - 1);
	settings.AOQuality = std::clamp(settings.AOQuality, (int)kAOQualityLow, (int)kAOQualityCount - 1);
	settings.AORadius = Util::ClampFinite(settings.AORadius, 16.0f, 1000.0f, Settings{}.AORadius);
	settings.Temporal = std::clamp(settings.Temporal, 0.0f, 0.95f);
	settings.FarBounce = std::clamp(settings.FarBounce, 0.0f, 1.0f);
	settings.FarSky = std::clamp(settings.FarSky, 0.0f, 1.0f);
	settings.TracedAmbient = Util::ClampFinite(settings.TracedAmbient, 0.0f, 1.0f, Settings{}.TracedAmbient);
	settings.InteriorAmbient = Util::ClampFinite(settings.InteriorAmbient, 0.0f, 1.0f, Settings{}.InteriorAmbient);
	settings.ExteriorAmbient = Util::ClampFinite(settings.ExteriorAmbient, 0.0f, 1.0f, Settings{}.ExteriorAmbient);
	settings.MultiBounce = Util::ClampFinite(settings.MultiBounce, 0.0f, 1.0f, Settings{}.MultiBounce);
	settings.InteriorStrength = std::clamp(settings.InteriorStrength, 0.0f, 10.0f);
	settings.InteriorBlend = std::clamp(settings.InteriorBlend, 0.02f, 1.0f);
	settings.InteriorScreenReach = Util::ClampFinite(settings.InteriorScreenReach, 0.0f, 2048.0f, Settings{}.InteriorScreenReach);
	settings.InteriorAmbientBounce = Util::ClampFinite(settings.InteriorAmbientBounce, 0.0f, 1.0f, Settings{}.InteriorAmbientBounce);
}

void RadianceCascades::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Indirect lighting and ambient occlusion."));

	ImGui::Checkbox(T(TKEY("light_scene"), "Light the Scene"), &settings.LightScene);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("light_scene_tooltip"), "Applies this indirect light and AO to the scene. Off, it still runs so the debug views can be inspected."));

	ImGui::SeparatorText(T(TKEY("ambient"), "Ambient"));
	ImGui::SliderFloat(T(TKEY("indirect_lighting"), "Indirect Lighting"), &settings.Strength, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("indirect_lighting_tooltip"), "Brightness of all bounced light: from surfaces on screen, from off screen outdoors and from the interior probes. 1 is one physical bounce. Does not change the AO."));
	ImGui::Checkbox(T(TKEY("replace_ambient"), "Replace Ambient"), &settings.ReplaceAmbient);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("replace_ambient_tooltip"), "The game's flat ambient gives way to light bounced from lamps, fires and lit surfaces, down to the kept shares below. Outdoors the ambient is the sky's light, so it stays whole until Exterior Ambient Kept is lowered."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("interior_ambient"), "Interior Ambient Kept"), &settings.InteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_tooltip"), "How much of the game's ambient stays indoors while Replace Ambient is on. 0 leaves rooms lit by bounced light alone."));
	{
		auto replaceGuard = Util::DisableGuard(!settings.ReplaceAmbient);
		ImGui::SliderFloat(T(TKEY("exterior_ambient"), "Exterior Ambient Kept"), &settings.ExteriorAmbient, 0.0f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("exterior_ambient_tooltip"), "How much of the game's ambient stays outdoors while Replace Ambient is on. Lower it and shade is lit by bounced sunlight instead. Raise Sky Light in the Far Layer to bring the sky back through the traced light."));
	ImGui::SliderFloat(T(TKEY("multi_bounce"), "Extra Bounces"), &settings.MultiBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("multi_bounce_tooltip"), "How much of the indirect light bounces again. Higher carries light further around corners and deeper into rooms."));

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
	ImGui::RadioButton(T(TKEY("ao_source_traced"), "Ray-Traced AO"), &settings.AOSource, kAOTraced);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_traced_tooltip"), "CORTAO by Daniel Isheden: traces rays against the depth buffer for every pixel at full resolution. Sharper contact shadows and cleaner AO on curved surfaces such as skin."));
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("ao_source_cascades"), "Cascade AO"), &settings.AOSource, kAOCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_source_cascades_tooltip"), "Reuses the indirect light trace at half resolution. Costs nothing extra but is coarser."));
	if (settings.AOSource == kAOTraced && !TracedAOAvailable())
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("ao_traced_unavailable"), "Ray-traced AO inactive: its shaders or occluder table failed to load. Cascade AO is used instead."));
	{
		auto qualityGuard = Util::DisableGuard(settings.AOSource != kAOTraced);
		const char* qualityNames[kAOQualityCount] = {
			T(TKEY("ao_quality_low"), "Low (8 samples)"),
			T(TKEY("ao_quality_medium"), "Medium (12 samples)"),
			T(TKEY("ao_quality_high"), "High (16 samples)"),
			T(TKEY("ao_quality_ultra"), "Ultra (24 samples)"),
		};
		ImGui::SliderInt(T(TKEY("ao_quality"), "AO Quality"), &settings.AOQuality, 0, kAOQualityCount - 1, qualityNames[settings.AOQuality], ImGuiSliderFlags_NoInput);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_quality_tooltip"), "Depth samples per pixel for ray-traced AO. The main cost of the AO; higher is smoother."));
	ImGui::SliderFloat(T(TKEY("ao_power"), "AO Strength"), &settings.AOPower, 0.0f, 6.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_power_tooltip"), "How dark the AO is. 1 leaves it as traced, higher deepens it, 0 removes it."));
	ImGui::SliderFloat(T(TKEY("ao_radius"), "AO Radius"), &settings.AORadius, 16.0f, 1000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_radius_tooltip"), "How far away a surface can be and still darken the AO, in game units."));
	ImGui::SliderInt(T(TKEY("ao_cascades"), "AO Range"), &settings.AOCascades, 1, kMaxCascades);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("ao_cascades_tooltip"), "How many cascades darken the AO. Higher spreads it further from corners."));
	ImGui::SliderFloat(T(TKEY("temporal"), "Temporal Smoothing"), &settings.Temporal, 0.0f, 0.95f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("temporal_tooltip"), "How much of the previous frame is kept. Higher hides the probe grid but trails more in motion."));
	ImGui::SliderFloat(T(TKEY("traced_ambient"), "Traced Ambient"), &settings.TracedAmbient, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("traced_ambient_tooltip"), "Dims the game's ambient by how much of the sky and surroundings each surface can see, in place of plain AO. Follows IBL or the directional ambient, and Skylighting. 0 turns it off."));

	ImGui::SeparatorText(T(TKEY("far_layer"), "Far Layer"));
	ImGui::Checkbox(T(TKEY("far_enabled"), "Outdoor Far Layer"), &settings.FarLayer);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_enabled_tooltip"), "Light from beyond the screen-space reach, from probes on Skylighting's grid. Needs Skylighting; outdoors only."));
	if (settings.Enabled && settings.FarLayer && !skyAvailable)
		ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], "%s", T(TKEY("far_needs_skylighting"), "Far layer inactive: Skylighting probe data is unavailable."));
	ImGui::Checkbox(T(TKEY("far_measure_albedo"), "Measure Albedo From Screen"), &settings.FarMeasureAlbedo);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_measure_albedo_tooltip"), "Uses a smoothed screen-wide ground albedo for diffuse far lighting. The spatial cache is retained for terrain reflections. Bounce Albedo is used when this is off."));
	ImGui::SliderFloat(T(TKEY("far_bounce"), "Bounce Albedo"), &settings.FarBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("far_bounce_tooltip"), "How bright the sunlit surroundings are assumed to be. Sets the strength of sunlight bounced in from off screen, such as sunlit ground lighting the underside of a cliff."));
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
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_strength_tooltip"), "Brightness of light arriving from off screen indoors."));
	ImGui::SliderFloat(T(TKEY("interior_screen_reach"), "Interior Screen Reach"), &settings.InteriorScreenReach, 0.0f, 2048.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_screen_reach_tooltip"), "Indoors, how far in game units light is gathered from what is on screen. Past it, light comes from the interior probes, so it no longer changes with where the camera looks. 0 gathers from the whole screen."));
	ImGui::SliderFloat(T(TKEY("interior_ambient_bounce"), "Ambient Bounce"), &settings.InteriorAmbientBounce, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("interior_ambient_bounce_tooltip"), "How much of the game's ambient light bounces indoors. At 0 only light from lamps and fires does; higher brightens rooms evenly."));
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
	BUFFER_VIEWER_NODE(texAO[current ^ 1], debugRescale)
	BUFFER_VIEWER_NODE(texAORaw, debugRescale)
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
	probeSources = {};
	passCB.reset();
	compositeCB.reset();
	for (auto& item : texDepthNormal)
		item.reset();
	texDepthSlope.reset();
	texRadiance.reset();
	for (auto& item : uavRadianceMips)
		item = nullptr;
	for (auto& item : srvRadianceMips)
		item = nullptr;
	for (auto& item : texCascade)
		item.reset();
	for (auto& item : texCascadeMoment)
		item.reset();
	for (auto& item : texCascadeShare)
		item.reset();
	for (auto& item : texIrradianceAO)
		item.reset();
	for (auto& item : texHistoryStats)
		item.reset();
	for (auto& item : texMoment)
		item.reset();
	texPacked.reset();
	for (auto& item : texCascadeEnv)
		item.reset();
	for (auto& item : texAmbient)
		item.reset();
	texPackedAmbient.reset();
	aoCB.reset();
	texAOPacked.reset();
	for (auto& item : uavAOPackedMips)
		item = nullptr;
	texAORaw.reset();
	texAOFiltered.reset();
	for (auto& item : texAO)
		item.reset();
	aoOccluderTable = nullptr;
	pointSampler = nullptr;
	linearSampler = nullptr;
	texAlbedoSplat.reset();
	for (auto& item : texAlbedoMap)
		item.reset();
	texFar.reset();
	interiorKeys.reset();
	interiorAccums.reset();
	interiorBins.reset();
	interiorProbes.reset();
	interiorCycles.reset();
	for (auto& item : interiorFaces)
		item.reset();
	interiorInfo.reset();
	wrapSampler = nullptr;
	resourcesReady = packedReady = ambientReady = ambientHasHistory = hasHistory = false;
	ambientAllocationFailed = false;
	drawFailed = lastTracedAO = lastOptionalFallback = false;
	albedoMapValid = false;
	albedoOwner = nullptr;
	interiorNeedsReset = true;
	interiorOwner = nullptr;
	aoSetupDone = false;
	aoHistoryFrame = 0;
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
		compositeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CommonBufferData>(), "RadianceCascades::CompositeCB");

		D3D11_TEXTURE2D_DESC mainDesc{};
		globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN].texture->GetDesc(Util::AsW32(&mainDesc));
		outputSize[0] = std::max(1u, (mainDesc.Width + 1) / 2);
		outputSize[1] = std::max(1u, (mainDesc.Height + 1) / 2);

		texDepthNormal[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, "RadianceCascades::DepthNormalA");
		texDepthNormal[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R32G32B32A32_FLOAT, 1, "RadianceCascades::DepthNormalB");
		texDepthSlope = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16_FLOAT, 1, "RadianceCascades::DepthSlope");
		texIrradianceAO[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::IrradianceAOA");
		texIrradianceAO[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::IrradianceAOB");
		texHistoryStats[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R11G11B10_FLOAT, 1, "RadianceCascades::HistoryStatsA");
		texHistoryStats[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R11G11B10_FLOAT, 1, "RadianceCascades::HistoryStatsB");
		texMoment[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::MomentA");
		texMoment[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::MomentB");
		texPacked = MakeTexture(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::Packed");

		// Radiance keeps a render-target binding so GenerateMips can stand in for the downsample shader;
		// its per-mip views are made by hand.
		radianceMips = Util::MipChainLength(outputSize[0], outputSize[1], kRadianceMips);
		texRadiance = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, radianceMips, "RadianceCascades::Radiance", true);
		for (uint mip = 0; mip < radianceMips; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = mip }
			};
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiance->resource.get(), &uavDesc, uavRadianceMips[mip].put()));
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 }
			};
			DX::ThrowIfFailed(device->CreateShaderResourceView(texRadiance->resource.get(), &srvDesc, srvRadianceMips[mip].put()));
			const std::string viewName = "RadianceCascades::Radiance mip" + std::to_string(mip);
			Util::SetResourceName(uavRadianceMips[mip].get(), (viewName + " UAV").c_str());
			Util::SetResourceName(srvRadianceMips[mip].get(), (viewName + " SRV").c_str());
		}

		// Fixed-point splat sums, including a row for the screen-wide average.
		texAlbedoSplat = MakeTexture(kAlbedoCells * 5, kAlbedoCells + 1, DXGI_FORMAT_R32_UINT, 1, "RadianceCascades::AlbedoSplat");
		texAlbedoMap[0] = MakeTexture(kAlbedoCells, kAlbedoCells + 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::AlbedoMapA");
		texAlbedoMap[1] = MakeTexture(kAlbedoCells, kAlbedoCells + 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::AlbedoMapB");
		albedoMapValid = false;

		// Every cascade fills the same texel count: probes halve per axis as directions double per axis.
		// Cascade 0's grid, plus one extra tile of the widest cascade for the rounding at the edges.
		const uint tileMax = kTile0 << (kMaxCascades - 1);
		cascadeTexSize[0] = ((outputSize[0] + kProbeSpacing0 - 1) / kProbeSpacing0) * kTile0 + tileMax;
		cascadeTexSize[1] = ((outputSize[1] + kProbeSpacing0 - 1) / kProbeSpacing0) * kTile0 + tileMax;
		texCascade[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeA");
		texCascade[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeB");
		texCascadeMoment[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeMomentA");
		texCascadeMoment[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeMomentB");
		texCascadeShare[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16_FLOAT, 1, "RadianceCascades::CascadeShareA");
		texCascadeShare[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16_FLOAT, 1, "RadianceCascades::CascadeShareB");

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
	struct alignas(16) Accum
	{
		uint r, g, b, count;
	};
	struct Bin
	{
		uint radiance, state;
	};
	struct alignas(16) Probe
	{
		uint words[12];
		uint tag;
		float valid;
		uint offset[2];
	};
	static_assert(sizeof(Probe) == 64);

	const uint slots = kInteriorCacheLevels * kInteriorCacheSlots;
	const uint bins = slots * kInteriorCacheFaces;
	const uint probes = kInteriorProbeDim * kInteriorProbeDim * kInteriorProbeDim;
	auto make = [](uint count, D3D11_BUFFER_DESC desc, const char* name) {
		auto buffer = eastl::make_unique<StructuredBuffer>(desc, count, name);
		buffer->CreateSRV();
		buffer->CreateUAV();
		return buffer;
	};
	interiorKeys = make(slots, StructuredBufferDesc<uint>((uint64_t)slots, true, false), "RadianceCascades::InteriorCacheKeys");
	interiorAccums = make(bins, StructuredBufferDesc<Accum>((uint64_t)bins, true, false), "RadianceCascades::InteriorCacheAccums");
	interiorBins = make(bins, StructuredBufferDesc<Bin>((uint64_t)bins, true, false), "RadianceCascades::InteriorCacheBins");
	interiorProbes = make(probes, StructuredBufferDesc<Probe>((uint64_t)probes, true, false), "RadianceCascades::InteriorProbes");
	interiorCycles = make(probes, StructuredBufferDesc<Probe>((uint64_t)probes, true, false), "RadianceCascades::InteriorProbeCycles");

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
	desc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	interiorInfo = eastl::make_unique<Texture3D>(desc, "RadianceCascades::InteriorProbeInfo");
	interiorInfo->CreateSRV(srvDesc);
	interiorInfo->CreateUAV(uavDesc);
	interiorNeedsReset = true;
}

void RadianceCascades::SetupAmbientResources()
{
	if (texPackedAmbient)
		return;
	texCascadeEnv[0] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeEnvA");
	texCascadeEnv[1] = MakeTexture(cascadeTexSize[0], cascadeTexSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::CascadeEnvB");
	texAmbient[0] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::AmbientA");
	texAmbient[1] = MakeTexture(outputSize[0], outputSize[1], DXGI_FORMAT_R16G16B16A16_FLOAT, 1, "RadianceCascades::AmbientB");
	texPackedAmbient = MakeTexture(texPacked->desc.Width, texPacked->desc.Height, DXGI_FORMAT_R10G10B10A2_UNORM, 1, "RadianceCascades::PackedAmbient");
}

void RadianceCascades::SetupAOResources()
{
	if (aoSetupDone)
		return;
	aoSetupDone = true;

	auto device = globals::d3d::device;
	winrt::com_ptr<ID3D11Resource> table;
	if (FAILED(DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\RadianceCascades\\CORTAO\\OccluderLUT16.dds", table.put(), aoOccluderTable.put()))) {
		aoOccluderTable = nullptr;
		logger::warn("[RadianceCascades] The traced AO's occluder table failed to load; AO falls back to the cascades.");
		return;
	}
	Util::SetResourceName(table.get(), "RadianceCascades::AOOccluderTable");
	Util::SetResourceName(aoOccluderTable.get(), "RadianceCascades::AOOccluderTable SRV");

	const uint width = texPacked->desc.Width;
	const uint height = texPacked->desc.Height;
	aoMips = AOMipCount(width, height, kAOMaxMips);
	texAOPacked = MakeTexture(width, height, DXGI_FORMAT_R32_UINT, aoMips, "RadianceCascades::AOPacked");
	for (uint mip = 0; mip < aoMips; ++mip) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = DXGI_FORMAT_R32_UINT,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = mip }
		};
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(texAOPacked->resource.get(), &uavDesc, uavAOPackedMips[mip].put()));
		Util::SetResourceName(uavAOPackedMips[mip].get(), "RadianceCascades::AOPacked UAV mip%u", mip);
	}
	texAORaw = MakeTexture(width, height, DXGI_FORMAT_R8_UNORM, 1, "RadianceCascades::AORaw");
	texAOFiltered = MakeTexture(width, height, DXGI_FORMAT_R8_UNORM, 1, "RadianceCascades::AOFiltered");
	texAO[0] = MakeTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, 1, "RadianceCascades::AOA");
	texAO[1] = MakeTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, 1, "RadianceCascades::AOB");
	aoCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<AOCB>(), "RadianceCascades::AOCB");
}

bool RadianceCascades::TracedAOAvailable() const
{
	if (!aoPrepassCS || !aoFilterCS || !aoTemporalCS || (aoSetupDone && !aoOccluderTable))
		return false;
	return std::ranges::all_of(aoMainCS, [](const auto& shader) { return shader != nullptr; });
}

bool RadianceCascades::DrawTracedAO(PassCB& cb)
{
	if (settings.AOSource != kAOTraced || !TracedAOAvailable())
		return false;
	try {
		SetupAOResources();
	} catch (...) {
		aoCB.reset();
		for (auto& view : uavAOPackedMips)
			view = nullptr;
		texAOPacked.reset();
		texAORaw.reset();
		texAOFiltered.reset();
		for (auto& texture : texAO)
			texture.reset();
		aoOccluderTable = nullptr;
		aoMips = aoHistoryFrame = 0;
		logger::warn("[RadianceCascades] Traced AO allocation failed; AO falls back to the cascades.");
		return false;
	}
	if (!aoOccluderTable)
		return false;

	auto context = globals::d3d::context;
	auto rts = globals::game::renderer->GetRuntimeData().renderTargets;

	CS_GPU_PASS("RadianceCascades::TracedAO");
	const uint width = cb.FullSize[0];
	const uint height = cb.FullSize[1];
	const uint packedResolution = width | (height << 16);
	const auto& projMat = globals::game::frameBufferCached.GetCameraProj();
	const float projX = projMat(0, 0);
	const float projY = projMat(1, 1);
	const uint seed = HashFrame(globals::state->frameCount);
	const float apparentRadius = 2.0f * kAOMaxScreenRadius / projY;

	AOCB ao{};
	ao.PrepassPackedResolution = packedResolution;
	ao.DepthScale = 1.0f;
	ao.DepthOffset = 0.0f;
	ao.PrepassSeed = seed;
	ao.MipCount = AOMipCount(width, height, aoMips);
	ao.PackedResolution = packedResolution;
	ao.RandomSeed = seed;
	ao.NormalBias = std::sqrt(2.0f) / (projX * (float)width);
	ao.Radius = settings.AORadius;
	ao.UnprojectParams[0] = cb.NDCToViewMul[0];
	ao.UnprojectParams[1] = cb.NDCToViewMul[1];
	ao.UnprojectParams[2] = cb.NDCToViewAdd[0];
	ao.UnprojectParams[3] = cb.NDCToViewAdd[1];
	ao.ProjectionParams[0] = 0.5f * projX;
	ao.ProjectionParams[1] = -0.5f * projY;
	ao.ProjectionParams[2] = -0.5f;
	ao.ProjectionParams[3] = -0.5f;
	ao.MaxApparentCircleRadiusCoefficient = apparentRadius / std::sqrt(apparentRadius * apparentRadius + 1.0f);
	ao.MipBias = std::log2(projY * (float)height * 0.5f) + kAOMipBias;
	ao.InverseMaxSlopeCompensation = 1.0f / kAOMaxSlopeCompensation;
	ao.BackfaceThreshold = kAOBackfaceThreshold;
	ao.FilterPackedResolution = packedResolution;
	ao.DepthSensitivity = kAOFilterDepthSensitivity;
	ao.NormalSensitivity = kAOFilterNormalSensitivity;
	aoCB->Update(&ao, sizeof(ao));

	ID3D11Buffer* aoBuffers[] = { aoCB->CB() };
	context->CSSetConstantBuffers(1, 1, aoBuffers);

	ID3D11ShaderResourceView* nullSRVs[3] = {};
	ID3D11UnorderedAccessView* nullUAVs[kAOMaxMips] = {};
	{
		ID3D11ShaderResourceView* srvs[] = { Util::GetCurrentSceneDepthSRV(), Util::AsReal(rts[NORMALROUGHNESS].SRV) };
		ID3D11UnorderedAccessView* uavs[kAOMaxMips] = {};
		for (uint mip = 0; mip < ao.MipCount; ++mip)
			uavs[mip] = uavAOPackedMips[mip].get();
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, kAOMaxMips, uavs, nullptr);
		context->CSSetShader(aoPrepassCS.get(), nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, kAOMaxMips, nullUAVs, nullptr);
	}
	{
		ID3D11ShaderResourceView* srvs[] = { texAOPacked->srv.get(), Util::AsReal(rts[NORMALROUGHNESS].SRV), aoOccluderTable.get() };
		ID3D11UnorderedAccessView* uavs[] = { texAORaw->uav.get() };
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(aoMainCS[settings.AOQuality].get(), nullptr, 0);
		context->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
		context->CSSetShaderResources(0, 3, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	}
	{
		ID3D11ShaderResourceView* srvs[] = { texAOPacked->srv.get(), texAORaw->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { texAOFiltered->uav.get() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(aoFilterCS.get(), nullptr, 0);
		context->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	}

	const uint frame = globals::state->frameCount;
	cb.DetailAO = 1u;
	cb.DetailAOHistory = hasHistory && frame - aoHistoryFrame <= 1u ? settings.Temporal : 0.0f;
	aoHistoryFrame = frame;
	passCB->Update(&cb, sizeof(cb));
	ID3D11Buffer* passBuffers[] = { passCB->CB() };
	context->CSSetConstantBuffers(1, 1, passBuffers);
	{
		ID3D11ShaderResourceView* srvs[] = { texAOPacked->srv.get(), texAOFiltered->srv.get(), texAO[current ^ 1]->srv.get(), Util::AsReal(rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV) };
		ID3D11UnorderedAccessView* uavs[] = { texAO[current]->uav.get() };
		ID3D11ShaderResourceView* nullTemporalSRVs[4] = {};
		context->CSSetShaderResources(0, 4, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(aoTemporalCS.get(), nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		context->CSSetShaderResources(0, 4, nullTemporalSRVs);
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	}
	return true;
}

bool RadianceCascades::InteriorLayerActive() const
{
	return settings.InteriorLayer && Util::IsInterior() && interiorAgeCS && interiorInjectCS && interiorCoarsenCS[0] && interiorCoarsenCS[1] && interiorProbeCS && interiorPublishCS &&
	       interiorKeys && interiorAccums && interiorBins && interiorProbes && interiorCycles && interiorFaces[5] && interiorInfo;
}

void RadianceCascades::DrawInterior(PassCB& cb)
{
	auto context = globals::d3d::context;

	// The caches hold world positions; another cell can reuse the same coordinates.
	const void* owner = nullptr;
	if (auto tes = globals::game::tes)
		owner = tes->interiorCell ? (const void*)tes->interiorCell : (const void*)tes->GetRuntimeData2().worldSpace;
	if (owner != interiorOwner) {
		interiorOwner = owner;
		interiorNeedsReset = true;
	}

	const auto camera = globals::game::frameBufferCached.GetCameraPosAdjust();
	for (int a = 0; a < 3; ++a)
		cb.InteriorBase[a] = (int)std::floor((&camera.x)[a] / kInteriorProbeSpacing) - (int)kInteriorProbeDim / 2;
	cb.InteriorReset = interiorNeedsReset ? 1u : 0u;
	interiorNeedsReset = false;
	passCB->Update(&cb, sizeof(cb));

	ID3D11UnorderedAccessView* nullUAVs[7] = {};
	ID3D11ShaderResourceView* nullSRVs[2] = {};
	const uint slots = kInteriorCacheLevels * kInteriorCacheSlots;
	const uint probeGroups = (kInteriorProbeDim + 3) / 4;

	// Age (and on reset, clear) the cache bins and probe records.
	{
		ID3D11ShaderResourceView* srvs[] = { texDepthNormal[current]->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { interiorKeys->UAV(), interiorAccums->UAV(), interiorBins->UAV(), interiorProbes->UAV(), interiorCycles->UAV() };
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		context->CSSetShader(interiorAgeCS.get(), nullptr, 0);
		context->Dispatch((slots + 63) / 64, 1, 1);
		context->CSSetShaderResources(0, 1, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 5, nullUAVs, nullptr);
	}
	// Inject a sixteenth of this frame's pixels.
	{
		ID3D11ShaderResourceView* srvs[] = { texDepthNormal[current]->srv.get(), texRadiance->srv.get() };
		ID3D11UnorderedAccessView* uavs[] = { interiorKeys->UAV(), interiorAccums->UAV(), interiorBins->UAV() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		context->CSSetShader(interiorInjectCS.get(), nullptr, 0);
		context->Dispatch((cb.WorkSize[0] / 4 + 8) / 8, (cb.WorkSize[1] / 4 + 8) / 8, 1);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 3, nullUAVs, nullptr);
	}
	// Rebuild the coarse cache levels from the level below, finest first.
	{
		ID3D11ShaderResourceView* srvs[] = { interiorKeys->SRV() };
		ID3D11UnorderedAccessView* uavs[] = { interiorBins->UAV() };
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		for (auto& coarsen : interiorCoarsenCS) {
			context->CSSetShader(coarsen.get(), nullptr, 0);
			context->Dispatch((kInteriorCacheSlots + 63) / 64, 1, 1);
		}
		context->CSSetShaderResources(0, 1, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	}
	// Trace an eighth of the probes through the cache: one group per 2x2x2 block of them, one thread per ray.
	{
		ID3D11ShaderResourceView* srvs[] = { interiorKeys->SRV(), interiorBins->SRV() };
		ID3D11UnorderedAccessView* uavs[] = { interiorProbes->UAV(), interiorCycles->UAV() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(interiorProbeCS.get(), nullptr, 0);
		context->Dispatch(probeGroups, probeGroups, probeGroups);
		context->CSSetShaderResources(0, 2, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	}
	// Publish the records to the face textures the cascades filter.
	{
		ID3D11ShaderResourceView* srvs[] = { interiorProbes->SRV() };
		ID3D11UnorderedAccessView* uavs[7];
		for (int f = 0; f < 6; ++f)
			uavs[f] = interiorFaces[f]->uav.get();
		uavs[6] = interiorInfo->uav.get();
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 7, uavs, nullptr);
		context->CSSetShader(interiorPublishCS.get(), nullptr, 0);
		context->Dispatch(probeGroups, probeGroups, probeGroups);
		context->CSSetShaderResources(0, 1, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 7, nullUAVs, nullptr);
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

bool RadianceCascades::TerrainHeightmapReady() const
{
	auto& terrainShadows = globals::features::terrainShadows;
	return !Util::IsInterior() && terrainShadows.loaded && terrainShadows.IsHeightMapReady() &&
	       terrainShadows.texHeightMap && terrainShadows.texHeightMap->srv;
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
	ambientAllocationFailed = false;
	probeSources = {};
	ambientReady = lastTracedAO = lastOptionalFallback = drawFailed = false;
	if (!globals::game::isVR)
		CompileShaders();
}

void RadianceCascades::CompileShaders()
{
	auto compile = [](const wchar_t* path, const std::vector<std::pair<const char*, const char*>>& defines = {}) {
		winrt::com_ptr<ID3D11ComputeShader> cs;
		if (auto raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path, defines, "cs_5_0")))
			cs.attach(raw);
		return cs;
	};
	std::vector<std::pair<const char*, const char*>> environmentDefines;
	if (EnvironmentLighting::HasProbeShaders())
		environmentDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::ibl.loaded)
		environmentDefines.push_back({ "IBL", "" });
	if (EnvironmentLighting::HasAtmosphereShaders())
		environmentDefines.push_back({ "PHYSICAL_SKY", "" });
	prepCS = compile(L"Data\\Shaders\\RadianceCascades\\PrepCS.hlsl", environmentDefines);
	cascadeCS = compile(L"Data\\Shaders\\RadianceCascades\\CascadeCS.hlsl", environmentDefines);
	resolveCS = compile(L"Data\\Shaders\\RadianceCascades\\ResolveCS.hlsl");
	packCS = compile(L"Data\\Shaders\\RadianceCascades\\PackCS.hlsl");
	downsampleCS = compile(L"Data\\Shaders\\RadianceCascades\\DownsampleCS.hlsl");
	if (!downsampleCS)
		logger::warn("[RadianceCascades] The radiance downsample shader failed to compile; mips fall back to GenerateMips.");
	farCS = compile(L"Data\\Shaders\\RadianceCascades\\FarUpdateCS.hlsl", environmentDefines);
	albedoSplatCS = compile(L"Data\\Shaders\\RadianceCascades\\AlbedoSplatCS.hlsl");
	albedoMapCS = compile(L"Data\\Shaders\\RadianceCascades\\AlbedoMapCS.hlsl");
	albedoMapValid = false;
	interiorAgeCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorAgeCS.hlsl");
	interiorInjectCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorInjectCS.hlsl");
	interiorCoarsenCS[0] = compile(L"Data\\Shaders\\RadianceCascades\\InteriorCoarsenCS.hlsl", { { "COARSE_LEVEL", "1" } });
	interiorCoarsenCS[1] = compile(L"Data\\Shaders\\RadianceCascades\\InteriorCoarsenCS.hlsl", { { "COARSE_LEVEL", "2" } });
	interiorProbeCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorProbeCS.hlsl");
	interiorPublishCS = compile(L"Data\\Shaders\\RadianceCascades\\InteriorPublishCS.hlsl");
	aoPrepassCS = compile(L"Data\\Shaders\\RadianceCascades\\CORTAO\\PrepassCS.hlsl");
	for (int quality = 0; quality < kAOQualityCount; ++quality)
		aoMainCS[quality] = compile(L"Data\\Shaders\\RadianceCascades\\CORTAO\\MainCS.hlsl", { { "CORTAO_SAMPLE_COUNT", kAOSampleCounts[quality] } });
	aoFilterCS = compile(L"Data\\Shaders\\RadianceCascades\\CORTAO\\FilterCS.hlsl");
	aoTemporalCS = compile(L"Data\\Shaders\\RadianceCascades\\CORTAO\\TemporalCS.hlsl");
	if (!TracedAOAvailable())
		logger::warn("[RadianceCascades] The traced AO cannot run (shader compile or occluder table); AO falls back to the cascades.");
	if (!(interiorAgeCS && interiorInjectCS && interiorCoarsenCS[0] && interiorCoarsenCS[1] && interiorProbeCS && interiorPublishCS))
		logger::warn("[RadianceCascades] An interior layer shader failed to compile; the near layer runs without it.");
	if (!farCS)
		logger::warn("[RadianceCascades] The far layer shader failed to compile; the near layer runs without it.");
	if (!(albedoSplatCS && albedoMapCS))
		logger::warn("[RadianceCascades] An albedo map shader failed to compile; off-screen bounce uses the Bounce Albedo setting.");
	if (!ShadersReady())
		logger::warn("[RadianceCascades] A near layer shader failed to compile; the feature stays inactive.");
}

void RadianceCascades::BuildRadianceMips()
{
	auto context = globals::d3d::context;
	if (!downsampleCS) {
		context->GenerateMips(texRadiance->srv.get());
		return;
	}
	context->CSSetShader(downsampleCS.get(), nullptr, 0);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	for (uint mip = 1; mip < radianceMips; ++mip) {
		const uint w = std::max(1u, (uint)texRadiance->desc.Width >> mip);
		const uint h = std::max(1u, (uint)texRadiance->desc.Height >> mip);
		ID3D11ShaderResourceView* source = srvRadianceMips[mip - 1].get();
		ID3D11UnorderedAccessView* output = uavRadianceMips[mip].get();
		context->CSSetShaderResources(0, 1, &source);
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
		context->CSSetShaderResources(0, 1, &nullSRV);
	}
}

ID3D11ShaderResourceView* RadianceCascades::GetOutputSRV() const
{
	return (loaded && settings.Enabled && ShadersReady() && hasHistory) ? texIrradianceAO[current ^ 1]->srv.get() : nullptr;
}

bool RadianceCascades::LightsScene() const
{
	return loaded && !globals::game::isVR && settings.Enabled && settings.LightScene && ShadersReady() && !ssgiActive;
}

ID3D11ShaderResourceView* RadianceCascades::GetCompositeSRV() const
{
	return packedReady ? texPacked->srv.get() : nullptr;
}

ID3D11ShaderResourceView* RadianceCascades::GetCompositeAmbientSRV() const
{
	return packedReady && ambientReady ? texPackedAmbient->srv.get() : nullptr;
}

ID3D11Buffer* RadianceCascades::GetCompositeConstants() const
{
	return packedReady ? compositeCB->CB() : nullptr;
}

RadianceCascades::CommonBufferData RadianceCascades::GetCommonBufferData() const
{
	const bool replace = settings.ReplaceAmbient && LightsScene() && !globals::state->isMapMenuOpen;
	const float kept = Util::IsInterior() ? settings.InteriorAmbient : settings.ExteriorAmbient;
	return { replace ? 1u : 0u, replace ? kept : 1.0f, { previousFullSize[0], previousFullSize[1] } };
}

bool RadianceCascades::PrepareFrame(bool a_ssgiActive, const SkylightingInputs& skylighting)
{
	probeSources = {};
	if (ssgiActive != a_ssgiActive) {
		hasHistory = false;
		interiorNeedsReset = true;
	}
	ssgiActive = a_ssgiActive;
	skyAvailable = skylighting.probes != nullptr;
	packedReady = false;
	ambientReady = false;
	lastTracedAO = lastOptionalFallback = false;
	if (!settings.Enabled || globals::game::isVR) {
		if (resourcesReady)
			ReleaseResources();
		allocationFailed = false;
		ambientAllocationFailed = false;
		drawFailed = false;
		return false;
	}
	if (!ShadersReady() || globals::state->IsMainLoadingOrFlatMapOpen() || globals::state->isMapMenuOpen) {
		hasHistory = false;
		interiorNeedsReset = true;
		return false;
	}
	D3D11_TEXTURE2D_DESC mainDesc{};
	auto* mainTexture = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture;
	if (!mainTexture)
		return false;
	mainTexture->GetDesc(Util::AsW32(&mainDesc));
	if (Util::IsMinimizedExtent(mainDesc.Width, mainDesc.Height)) {
		hasHistory = false;
		return false;
	}
	if (resourcesReady && (texPacked->desc.Width != mainDesc.Width || texPacked->desc.Height != mainDesc.Height)) {
		ReleaseResources();
		allocationFailed = false;
	}
	if (allocationExtent[0] != mainDesc.Width || allocationExtent[1] != mainDesc.Height) {
		allocationFailed = false;
		ambientAllocationFailed = false;
		allocationExtent[0] = mainDesc.Width;
		allocationExtent[1] = mainDesc.Height;
	}
	if (!EnsureResources())
		return false;
	if (queuedHistoryReset.exchange(false, std::memory_order_acq_rel) || globals::state->ShouldResetHistory()) {
		albedoMapValid = false;
		hasHistory = false;
		interiorNeedsReset = true;
	}
	return true;
}

void RadianceCascades::Draw(bool a_ssgiActive, const SkylightingInputs& skylighting)
{
	try {
		if (!PrepareFrame(a_ssgiActive, skylighting))
			return;
		DrawFrame(skylighting);
		drawFailed = false;
	} catch (...) {
		// Constant-buffer Map and resource setup can throw. Never escape into Deferred.
		if (globals::d3d::context)
			UnbindDraw();
		probeSources = {};
		packedReady = ambientReady = hasHistory = ambientHasHistory = false;
		lastTracedAO = lastOptionalFallback = false;
		albedoMapValid = false;
		interiorNeedsReset = true;
		aoHistoryFrame = 0;
		if (!drawFailed)
			logger::warn("[RadianceCascades] Draw failed; using the non-RC deferred path until a draw succeeds");
		drawFailed = true;
	}
}

void RadianceCascades::RegisterUxActions()
{
	FEATURE_RENDER_QUERY("runtimeStatus", "Last completed RC draw: frame, near layer, composition, far/interior probes, traced ambient/AO, optional fallback and failure state. Params: none.",
		([](const Feature* self, const json&) -> json {
			const auto& rc = *static_cast<const RadianceCascades*>(self);
			const bool ran = rc.loaded && rc.settings.Enabled && rc.probeSources.valid;
			return {
				{ "frame", rc.probeSources.frame },
				{ "nearRan", ran },
				{ "compositeActive", ran && rc.packedReady },
				{ "farActive", ran && rc.probeSources.farLayer != nullptr },
				{ "interiorActive", ran && rc.probeSources.interiorInfo != nullptr },
				{ "tracedAmbientActive", ran && rc.ambientReady },
				{ "tracedAOActive", ran && rc.lastTracedAO },
				{ "optionalFallback", ran && rc.lastOptionalFallback },
				{ "ambientAllocationFailed", rc.ambientAllocationFailed },
				{ "drawFailed", rc.drawFailed },
			};
		}));
}

void RadianceCascades::DrawFrame(const SkylightingInputs& skylighting)
{
	CS_GPU_PASS("RadianceCascades::Draw");

	auto context = globals::d3d::context;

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

	const bool wantsAmbient = settings.TracedAmbient > 0.0f && LightsScene();
	const bool wantsFar = settings.FarLayer && !Util::IsInterior();
	const bool wantsInterior = settings.InteriorLayer && Util::IsInterior();
	const bool wantsTracedAO = settings.AOSource == kAOTraced && LightsScene();
	bool ambientActive = wantsAmbient && !ambientAllocationFailed;
	if (ambientActive) {
		try {
			SetupAmbientResources();
		} catch (...) {
			ambientActive = false;
			ambientAllocationFailed = true;
			texPackedAmbient.reset();
			for (auto& tex : texCascadeEnv)
				tex.reset();
			for (auto& tex : texAmbient)
				tex.reset();
			logger::warn("[RadianceCascades] Traced ambient allocation failed; retry after extent change or feature re-enable");
		}
	}
	if (ambientActive != ambientHasHistory)
		hasHistory = false;
	ambientHasHistory = ambientActive;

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
	cb.CascadeCount = (uint)settings.CascadeCount;
	cb.StepCount = (uint)settings.StepCount;
	cb.Thickness = settings.Thickness;
	cb.Strength = settings.Strength;
	cb.AOCascades = (uint)settings.AOCascades;
	cb.FrameIndex = globals::state->frameCount;
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	// Probe grid offset: every work pixel of a cascade-0 probe cell is a probe once every four frames,
	// diagonal pairs back to back. An exact period leaves only a four-frame ripple, which the resolve's
	// history averages out; a sequence that never repeats drifts slowly, and that drift passes the
	// history as light crawling across surfaces.
	static constexpr float kProbeJitter[4][2] = { { 0.25f, 0.25f }, { 0.75f, 0.75f }, { 0.75f, 0.25f }, { 0.25f, 0.75f } };
	const auto& probeJitter = kProbeJitter[globals::state->frameCount % 4];
	cb.ProbeJitter[0] = probeJitter[0];
	cb.ProbeJitter[1] = probeJitter[1];
	cb.DirectionOffset = 0.0f;  // per-frame ray rotation reads as swimming noise; kept fixed
	cb.AOPower = settings.AOPower;
	cb.AORadius = settings.AORadius;
	cb.RcpTextureSize[0] = 1.0f / outputSize[0];
	cb.RcpTextureSize[1] = 1.0f / outputSize[1];
	cb.FullSize[0] = fullW;
	cb.FullSize[1] = fullH;
	SetupOptionalLayers(skylighting);
	const bool farActive = FarLayerActive();
	const bool farZenithActive = farActive && skylighting.zenithDepth;
	const bool farCoverageActive = RadiancePassBindings::FarCoverageActive(farActive, skylighting.zenithDepth != nullptr, skylighting.coverage != nullptr);
	std::copy(std::begin(farDims), std::end(farDims), cb.FarDims);
	cb.FarEnabled = farActive ? 1u : 0u;
	cb.FarBounce = settings.FarBounce;
	cb.FarSky = settings.FarSky;
	cb.FarZenithEnabled = farZenithActive;
	cb.FarCoverageEnabled = farCoverageActive;
	auto& terrainShadows = globals::features::terrainShadows;
	const bool terrainHeightmapReady = TerrainHeightmapReady();
	const bool terrainActive = farActive && terrainHeightmapReady;
	cb.TerrainBound = terrainActive ? 1u : 0u;
	if (terrainActive) {
		const auto terrainData = terrainShadows.GetCommonBufferData();
		cb.TerrainHeightRange[0] = terrainData.ZRange.x;
		cb.TerrainHeightRange[1] = terrainData.ZRange.y;
	}
	// Keep the spatial albedo map available for RR/water even when the diffuse far layer is off.
	const bool reflectionAlbedo = terrainHeightmapReady && EnvironmentLighting::NeedsReflectionAlbedo();
	cb.MeasureAlbedo = (farActive || reflectionAlbedo) && settings.FarMeasureAlbedo && AlbedoMapReady() ? 1u : 0u;
	const void* albedoWorld = nullptr;
	if (cb.MeasureAlbedo != 0) {
		if (auto tes = globals::game::tes)
			albedoWorld = tes->GetRuntimeData2().worldSpace;
		const auto camera = globals::game::frameBufferCached.GetCameraPosAdjust();
		const bool continues = albedoMapValid && albedoWorld == albedoOwner;
		if (!continues)
			hasHistory = false;
		for (int a = 0; a < 2; ++a) {
			cb.AlbedoOrigin[a] = (int)std::floor((&camera.x)[a] / kAlbedoCellSize) - kAlbedoCells / 2;
			// An origin a whole map away makes every texel start over.
			cb.AlbedoPrevOrigin[a] = continues ? albedoOrigin[a] : cb.AlbedoOrigin[a] + 4 * kAlbedoCells;
		}
	} else
		albedoMapValid = false;
	const bool interiorActive = InteriorLayerActive();
	const bool inInterior = Util::IsInterior();
	if (inInterior != previousInterior)
		interiorNeedsReset = true;
	const bool measureAlbedo = cb.MeasureAlbedo != 0;
	if (inInterior != previousInterior || farActive != previousFarActive || farZenithActive != previousFarZenithActive ||
		farCoverageActive != previousFarCoverageActive || interiorActive != previousInteriorActive || terrainActive != previousTerrainActive || measureAlbedo != previousMeasureAlbedo)
		hasHistory = false;
	previousInterior = inInterior;
	previousFarActive = farActive;
	previousFarZenithActive = farZenithActive;
	previousFarCoverageActive = farCoverageActive;
	previousInteriorActive = interiorActive;
	previousTerrainActive = terrainActive;
	previousMeasureAlbedo = measureAlbedo;
	cb.InteriorEnabled = interiorActive ? 1u : 0u;
	cb.InteriorStrength = settings.InteriorStrength;
	cb.InteriorBlend = settings.InteriorBlend;
	cb.InteriorReach = interiorActive ? settings.InteriorScreenReach : 0.0f;
	const bool replaceAmbient = settings.ReplaceAmbient && LightsScene();
	if (replaceAmbient)
		cb.AmbientBounce = Util::IsInterior() ? settings.InteriorAmbient : settings.ExteriorAmbient;
	else
		cb.AmbientBounce = interiorActive ? settings.InteriorAmbientBounce : 1.0f;
	if (LightsScene() != previousLightsScene || replaceAmbient != previousReplaceAmbient || cb.AmbientBounce != previousAmbientBounce) {
		hasHistory = false;
		interiorNeedsReset = true;
	}
	previousLightsScene = LightsScene();
	previousReplaceAmbient = replaceAmbient;
	previousAmbientBounce = cb.AmbientBounce;
	if (interiorActive && globals::game::tes) {
		auto* tes = globals::game::tes;
		const void* owner = tes->interiorCell ? (const void*)tes->interiorCell : (const void*)tes->GetRuntimeData2().worldSpace;
		if (owner != interiorOwner || interiorNeedsReset)
			hasHistory = false;
	}
	cb.HistoryWeight = hasHistory ? settings.Temporal : 0.0f;
	cb.MultiBounce = hasHistory && LightsScene() ? settings.MultiBounce / std::max(settings.Strength, 1.0f) : 0.0f;
	if (!interiorActive)
		interiorNeedsReset = true;

	const auto& ibl = globals::features::ibl;
	const bool envSkylighting = ambientActive && skylighting.probes && skylighting.zenithDepth && skylighting.coverage && !Util::IsInterior();
	const bool envIBL = ibl.loaded && ibl.dynamicIBLValid && ibl.envIBLTexture && ibl.skyIBLTexture;
	const bool prepSkylighting = skylighting.probes && skylighting.zenithDepth && skylighting.coverage;
	ID3D11ShaderResourceView* sunTransmittance = skylighting.sunTransmittance;
	cb.AmbientAmount = ambientActive ? settings.TracedAmbient : 0.0f;
	const uint envFlags = (envSkylighting ? 1u : 0u) | (envIBL ? 2u : 0u) | (sunTransmittance ? 4u : 0u);
	cb.EnvFlags = envFlags;
	ID3D11ShaderResourceView* iblSRVs[2] = { envIBL ? ibl.envIBLTexture->srv.get() : nullptr, envIBL ? ibl.skyIBLTexture->srv.get() : nullptr };

	ID3D11Buffer* cbs[] = { passCB->CB() };
	ID3D11SamplerState* samplers[] = { pointSampler.get(), linearSampler.get(), wrapSampler.get() };
	context->CSSetConstantBuffers(1, 1, cbs);
	globals::state->BindSharedDataCS(context);
	context->CSSetSamplers(0, 3, samplers);

	DrawPrepPass(cb, skylighting, iblSRVs, prepSkylighting, albedoWorld);
	DrawFarPass(cb, skylighting, iblSRVs, terrainActive ? terrainShadows.texHeightMap->srv.get() : nullptr);
	if (interiorActive) {
		CS_GPU_PASS("RadianceCascades::InteriorLayer");
		DrawInterior(cb);
	}

	const int write = DrawCascadePass(cb, skylighting, iblSRVs, ambientActive);
	const bool packed = DrawResolvePackPass(cb, write, ambientActive);
	UnbindDraw();

	if (interiorActive) {
		for (int f = 0; f < 6; ++f)
			probeSources.interiorFaces[f] = interiorFaces[f]->srv.get();
		probeSources.interiorInfo = interiorInfo->srv.get();
		probeSources.interiorStrength = settings.InteriorStrength;
	}
	if (farActive) {
		probeSources.farLayer = texFar->srv.get();
		probeSources.zenithDepth = farZenithActive ? skylighting.zenithDepth : nullptr;
		std::copy(std::begin(farDims), std::end(farDims), probeSources.farDims);
		probeSources.farSky = settings.FarSky;
	}
	probeSources.farBounce = settings.FarBounce;
	probeSources.frame = globals::state->frameCount;
	if (measureAlbedo && albedoMapValid) {
		probeSources.albedoMap = texAlbedoMap[albedoMapCurrent]->srv.get();
		std::copy(std::begin(albedoOrigin), std::end(albedoOrigin), probeSources.albedoOrigin);
	}
	// Publish only after all uploads/dispatches and cleanup have completed.
	packedReady = packed;
	ambientReady = packed && ambientActive;
	lastTracedAO = packed && cb.DetailAO != 0;
	lastOptionalFallback = (wantsAmbient && !ambientReady) || (wantsFar && !farActive) ||
	                       (wantsInterior && !interiorActive) || (wantsTracedAO && !lastTracedAO);
	hasHistory = true;
	current ^= 1;
	probeSources.valid = true;
}

void RadianceCascades::SetupOptionalLayers(const SkylightingInputs& skylighting)
{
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
	if (settings.InteriorLayer && Util::IsInterior() && interiorAgeCS && interiorInjectCS && interiorCoarsenCS[0] && interiorCoarsenCS[1] && interiorProbeCS && interiorPublishCS && !interiorKeys) {
		try {
			SetupInteriorResources();
		} catch (...) {
			interiorKeys.reset();
			interiorAccums.reset();
			interiorBins.reset();
			interiorProbes.reset();
			interiorCycles.reset();
			interiorInfo.reset();
			for (auto& tex : interiorFaces)
				tex.reset();
			settings.InteriorLayer = false;
			logger::warn("[RadianceCascades] Interior layer allocation failed; disabled");
		}
	}
}

void RadianceCascades::UnbindPass()
{
	auto context = globals::d3d::context;
	ID3D11ShaderResourceView* nullSRVs[25] = {};
	ID3D11UnorderedAccessView* nullUAVs[5] = {};
	context->CSSetShaderResources(0, ARRAYSIZE(nullSRVs), nullSRVs);
	context->CSSetUnorderedAccessViews(0, 5, nullUAVs, nullptr);
}

void RadianceCascades::UnbindDraw()
{
	UnbindPass();
	auto context = globals::d3d::context;
	ID3D11Buffer* nullCB[] = { nullptr };
	ID3D11SamplerState* nullSamplers[3] = {};
	context->CSSetConstantBuffers(1, 1, nullCB);
	context->CSSetSamplers(0, 3, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RadianceCascades::DrawPrepPass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, bool prepSkylighting, const void* albedoWorld)
{
	auto context = globals::d3d::context;
	const uint workW = cb.WorkSize[0];
	const uint workH = cb.WorkSize[1];
	auto rts = globals::game::renderer->GetRuntimeData().renderTargets;
	auto* depthNormal = texDepthNormal[current].get();
	auto* prevDepthNormal = texDepthNormal[current ^ 1].get();
	auto* prevIrradianceAO = texIrradianceAO[current ^ 1].get();
	ID3D11ShaderResourceView* nullPair[2] = {};
	const bool measureAlbedo = cb.MeasureAlbedo != 0;
	// Prep: half-resolution depth, normal and radiance.
	{
		CS_GPU_PASS("RadianceCascades::Prep");
		const uint envFlags = cb.EnvFlags;
		cb.EnvFlags = (envFlags & ~1u) | (prepSkylighting ? 1u : 0u);
		passCB->Update(&cb, sizeof(cb));
		cb.EnvFlags = envFlags;
		ID3D11ShaderResourceView* srvs[] = {
			Util::GetCurrentSceneDepthSRV(),
			Util::AsReal(rts[NORMALROUGHNESS].SRV),
			Util::AsReal(rts[globals::deferred->forwardRenderTargets[0]].SRV),
			Util::AsReal(rts[ALBEDO].SRV),
			Util::AsReal(rts[MASKS].SRV),
			prevIrradianceAO->srv.get(),
			Util::AsReal(rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV),
			prepSkylighting ? skylighting.probes : nullptr,
			prevDepthNormal->srv.get(),
			skylighting.coverage,
			skylighting.zenithDepth,
		};
		ID3D11UnorderedAccessView* uavs[] = { depthNormal->uav.get(), uavRadianceMips[0].get(), texDepthSlope->uav.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		context->CSSetShaderResources(76, 2, iblSRVs);
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		// Under dynamic resolution only the top-left WorkSize region is written; clear the rest so
		// its stale contents never reach the mip chain.
		if (workW < outputSize[0] || workH < outputSize[1]) {
			const float zero[4] = {};
			context->ClearUnorderedAccessViewFloat(uavRadianceMips[0].get(), zero);
		}
		context->CSSetShader(prepCS.get(), nullptr, 0);
		context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
		UnbindPass();
		context->CSSetShaderResources(76, 2, nullPair);
		BuildRadianceMips();
		if (measureAlbedo) {
			// Albedo map: splat this frame's surfaces into their world cells, then fold them into the running averages.
			const UINT zero[4] = {};
			context->ClearUnorderedAccessViewUint(texAlbedoSplat->uav.get(), zero);
			ID3D11ShaderResourceView* splatSRVs[] = { depthNormal->srv.get(), Util::AsReal(rts[ALBEDO].SRV) };
			ID3D11UnorderedAccessView* splatUAVs[] = { texAlbedoSplat->uav.get() };
			context->CSSetShaderResources(0, 2, splatSRVs);
			context->CSSetUnorderedAccessViews(0, 1, splatUAVs, nullptr);
			context->CSSetShader(albedoSplatCS.get(), nullptr, 0);
			context->Dispatch((workW + 7) / 8, (workH + 7) / 8, 1);
			UnbindPass();

			albedoMapCurrent ^= 1;
			ID3D11ShaderResourceView* mapSRVs[] = { texAlbedoMap[albedoMapCurrent ^ 1]->srv.get(), texAlbedoSplat->srv.get() };
			ID3D11UnorderedAccessView* mapUAVs[] = { texAlbedoMap[albedoMapCurrent]->uav.get() };
			context->CSSetShaderResources(0, 2, mapSRVs);
			context->CSSetUnorderedAccessViews(0, 1, mapUAVs, nullptr);
			context->CSSetShader(albedoMapCS.get(), nullptr, 0);
			context->Dispatch((kAlbedoCells + 7) / 8, (kAlbedoCells + 1 + 7) / 8, 1);
			UnbindPass();

			albedoOrigin[0] = cb.AlbedoOrigin[0];
			albedoOrigin[1] = cb.AlbedoOrigin[1];
			albedoOwner = albedoWorld;
			albedoMapValid = true;
		}
	}
}

void RadianceCascades::DrawFarPass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, ID3D11ShaderResourceView* terrainHeight)
{
	auto context = globals::d3d::context;
	const bool farActive = cb.FarEnabled != 0;
	ID3D11ShaderResourceView* sunTransmittance = skylighting.sunTransmittance;
	ID3D11ShaderResourceView* nullPair[2] = {};
	// Far layer: rebuilt from Skylighting's probes every frame.
	if (farActive) {
		CS_GPU_PASS("RadianceCascades::FarLayer");
		passCB->Update(&cb, sizeof(cb));
		const auto srvs = RadiancePassBindings::FarGenerationViews(skylighting.probes, skylighting.shadows,
			texAlbedoMap[albedoMapCurrent]->srv.get(), terrainHeight, skylighting.zenithDepth, skylighting.coverage, cb.FarCoverageEnabled != 0);
		ID3D11UnorderedAccessView* uavs[] = { texFar->uav.get() };
		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetShaderResources(61, 1, &sunTransmittance);
		context->CSSetShaderResources(76, 2, iblSRVs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(farCS.get(), nullptr, 0);
		context->Dispatch((farDims[0] + 3) / 4, (farDims[1] + 3) / 4, (farDims[2] + 3) / 4);
		UnbindPass();
		context->CSSetShaderResources(61, 1, nullPair);
		context->CSSetShaderResources(76, 2, nullPair);
	}
}

int RadianceCascades::DrawCascadePass(PassCB& cb, const SkylightingInputs& skylighting, ID3D11ShaderResourceView* const* iblSRVs, bool ambientActive)
{
	auto context = globals::d3d::context;
	const uint workW = cb.WorkSize[0];
	const uint workH = cb.WorkSize[1];
	auto* depthNormal = texDepthNormal[current].get();
	ID3D11ShaderResourceView* nullPair[2] = {};
	const bool interiorActive = cb.InteriorEnabled != 0;
	const bool envSkylighting = (cb.EnvFlags & 1u) != 0;
	const bool farActive = cb.FarEnabled != 0;
	const bool farZenithActive = cb.FarZenithEnabled != 0;
	ID3D11ShaderResourceView* sunTransmittance = skylighting.sunTransmittance;
	// Cascades, top down. Each merges the one above it, ping-ponging between two textures.
	int write = 0;
	{
		CS_GPU_PASS("RadianceCascades::Cascades");
		context->CSSetShader(cascadeCS.get(), nullptr, 0);
		context->CSSetShaderResources(61, 1, &sunTransmittance);
		context->CSSetShaderResources(76, 2, iblSRVs);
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

			const bool top = c == settings.CascadeCount - 1;
			ID3D11ShaderResourceView* srvs[25] = { depthNormal->srv.get(), texRadiance->srv.get(), texCascade[write ^ 1]->srv.get(), texDepthSlope->srv.get(), texCascadeMoment[write ^ 1]->srv.get() };
			if (interiorActive && (top || c == 0)) {
				for (int f = 0; f < 6; ++f)
					srvs[5 + f] = interiorFaces[f]->srv.get();
				srvs[11] = interiorInfo->srv.get();
			}
			if (ambientActive && !top)
				srvs[12] = texCascadeEnv[write ^ 1]->srv.get();
			if (envSkylighting && top)
				srvs[13] = skylighting.probes;
			if (farActive && (top || c == 0))
				srvs[14] = texFar->srv.get();
			srvs[21] = farZenithActive ? skylighting.zenithDepth : nullptr;
			srvs[22] = skylighting.coverage;
			srvs[23] = skylighting.zenithDepth;
			if (!top)
				srvs[20] = texCascadeShare[write ^ 1]->srv.get();
			ID3D11UnorderedAccessView* uavs[] = { texCascade[write]->uav.get(), texCascadeMoment[write]->uav.get(), ambientActive ? texCascadeEnv[write]->uav.get() : nullptr,
				nullptr, texCascadeShare[write]->uav.get() };
			context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
			context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
			context->Dispatch((texW + 7) / 8, (texH + 7) / 8, 1);
			UnbindPass();
			write ^= 1;
		}
		context->CSSetShaderResources(61, 1, nullPair);
		context->CSSetShaderResources(76, 2, nullPair);
	}
	return write;
}

bool RadianceCascades::DrawResolvePackPass(PassCB& cb, int write, bool ambientActive)
{
	auto context = globals::d3d::context;
	const uint workW = cb.WorkSize[0];
	const uint workH = cb.WorkSize[1];
	auto rts = globals::game::renderer->GetRuntimeData().renderTargets;
	auto* depthNormal = texDepthNormal[current].get();
	auto* prevDepthNormal = texDepthNormal[current ^ 1].get();
	auto* prevIrradianceAO = texIrradianceAO[current ^ 1].get();
	auto* irradianceAO = texIrradianceAO[current].get();
	// Resolve cascade 0 (the last one written) into per-pixel irradiance and AO.
	{
		CS_GPU_PASS("RadianceCascades::Resolve");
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
			texDepthSlope->srv.get(),
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			texHistoryStats[current ^ 1]->srv.get(),
			texCascadeMoment[write ^ 1]->srv.get(),
			texMoment[current ^ 1]->srv.get(),
			ambientActive ? texCascadeEnv[write ^ 1]->srv.get() : nullptr,
			nullptr,  // t17: native SharedData depth slot
			ambientActive ? texAmbient[current ^ 1]->srv.get() : nullptr,
		};
		ID3D11UnorderedAccessView* uavs[] = { irradianceAO->uav.get(), texHistoryStats[current]->uav.get(), texMoment[current]->uav.get(), ambientActive ? texAmbient[current]->uav.get() : nullptr };
		context->CSSetShaderResources(0, 19, srvs);
		context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
		context->CSSetShader(resolveCS.get(), nullptr, 0);
		context->Dispatch((workW + 5) / 6, (workH + 5) / 6, 1);
		UnbindPass();
	}

	// Upsample to full resolution for the deferred composite.
	if (LightsScene()) {
		const bool tracedAO = DrawTracedAO(cb);
		CS_GPU_PASS("RadianceCascades::Pack");
		cb.DetailAO = tracedAO ? 1u : 0u;
		passCB->Update(&cb, sizeof(cb));
		ID3D11ShaderResourceView* srvs[] = { Util::GetCurrentSceneDepthSRV(), depthNormal->srv.get(), irradianceAO->srv.get(), Util::AsReal(rts[NORMALROUGHNESS].SRV), texMoment[current]->srv.get(), ambientActive ? texAmbient[current]->srv.get() : nullptr, tracedAO ? texAO[current]->srv.get() : nullptr };
		ID3D11UnorderedAccessView* uavs[] = { texPacked->uav.get(), ambientActive ? texPackedAmbient->uav.get() : nullptr };
		context->CSSetShaderResources(0, 7, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(packCS.get(), nullptr, 0);
		context->Dispatch((cb.FullSize[0] + 7) / 8, (cb.FullSize[1] + 7) / 8, 1);
		UnbindPass();
		const auto composite = GetCommonBufferData();
		compositeCB->Update(&composite, sizeof(composite));
		return true;
	}
	return false;
}

#undef I18N_KEY_PREFIX
