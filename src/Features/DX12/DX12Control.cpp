#include "DX12Control.h"
#include "../LightLimitFix/ShadowCasterManager.h"
#include "../NativeLLF/NativeLLF.h"
#include "../NativeLLF/NativeLightingFeature.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "GraphicsBackend.h"
#include "IlluminationFire.h"
#include "IlluminationMaterialLoader.h"
#include "IlluminationMaterials.h"
#include "IlluminationPipeline.h"
#include "IlluminationShore.h"
#include "NativePipelineStartup.h"
#include "NativeSession.h"
#include "NativeShaders.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/ActiveClusteredLighting.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/StringUtils.h"
#include "Utils/UI.h"

#include <array>
#include <atomic>
#include <cassert>
#include <d3d12.h>
#include <dxgi1_2.h>

namespace
{
	constexpr std::string_view kIlluminationCacheSuffix = "-NativeLLF-RTGI-Owner";

	struct RestoreWater
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t flags)
		{
			globals::features::dx12Control.EndWater();
			func(shader, pass, flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	LUID ProbeEngineAdapter(bool illumination)
	{
		winrt::com_ptr<IDXGIFactory1> factory;
		DX::ThrowIfFailed(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
		winrt::com_ptr<IDXGIAdapter1> adapter;
		DX::ThrowIfFailed(factory->EnumAdapters1(0, adapter.put()));
		DXGI_ADAPTER_DESC1 desc{};
		DX::ThrowIfFailed(adapter->GetDesc1(&desc));
		winrt::com_ptr<ID3D12Device> device;
		DX::ThrowIfFailed(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())));
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
		DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
		if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
			throw std::runtime_error("the game's adapter has no DXR tier 1.1");
		using namespace DX12Native::Shaders;
		const auto requireShader = [](const char* name) {
			std::error_code ec;
			if (!std::filesystem::is_regular_file(Path(name), ec))
				throw std::runtime_error(std::format("missing native shader {}", name));
		};
		requireShader(kClusters.name);
		requireShader(kSkinning.name);
		if (illumination) {
			// Guides and per-light masks are optional when direct lighting supplies visibility.
			requireShader(kRays[size_t(DX12Native::IlluminationPipeline::Program::Indirect)].name);
			requireShader(kRays[size_t(DX12Native::IlluminationPipeline::Program::Shadow)].name);
			requireShader("PrepareIllumination.hlsl");
			requireShader("DeformIllumination.hlsl");
		} else {
			for (const auto& program : { kStaticGuide, kRawShadows, kSoftShadows })
				requireShader(program.name);
		}
		GraphicsBackend::AdoptSharedDevice(std::move(device));
		return desc.AdapterLuid;
	}
}

struct DX12Control::Services
{
	NativeLLF::LightingFeature lighting;
	DX12Resources resources;
	DX12NativeScene scene;
	DX12::IlluminationFire fire;
	DX12::IlluminationShore shore;
};

DX12Control::DX12Control() = default;

DX12Control::~DX12Control()
{
	// The services wait for worker jobs, which Windows ends before static destructors run.
	(void)services.release();
}

DX12Resources& DX12Control::Resources()
{
	assert(services);
	return services->resources;
}

DX12NativeScene& DX12Control::Scene()
{
	assert(services);
	return services->scene;
}

NativeLLF::LightingFeature& DX12Control::Lighting()
{
	assert(services);
	return services->lighting;
}

namespace globals::features
{
	DX12Resources& dx12Resources() { return dx12Control.Resources(); }
	DX12NativeScene& dx12NativeScene() { return dx12Control.Scene(); }
}

void DX12Control::SaveBootPreferences(json& general) const
{
	general["DX12 Mode"] = std::string(DX12Native::RendererModeName(GetPreferredMode()));
}

void DX12Control::LoadBootPreferences(const json& general)
{
	const auto mode = general.find("DX12 Mode");
	SetPreferredMode(mode != general.end() && mode->is_string() ?
						 DX12Native::PreferredRendererMode(mode->get_ref<const std::string&>()) :
						 DX12Native::RendererMode::RTShadows);
}

DX12Native::RendererMode DX12Control::GetSelectedMode() const
{
	return DX12Native::ResolveRendererMode(globals::state && !globals::state->IsFeatureDisabled("DX12"), GetPreferredMode());
}

DX12Native::RendererMode DX12Control::GetActiveMode() const
{
	if (!UsesNativeLLF())
		return DX12Native::RendererMode::Off;
	return modeBootSnapshot.Boot(&DX12Native::RendererModeSettings::mode);
}

bool DX12Control::HasAnyPendingRestart() const
{
#ifdef OS_NATIVE_RENDERER
	if (OSNative::Pending())
		return true;
#endif
	return globals::state && GetSelectedMode() != GetActiveMode();
}

std::span<const Feature::FeatureReplacement> DX12Control::GetFeatureReplacements(ReplacementState state) const
{
	static constexpr auto illuminationReplacement = []() -> const char* {
		return T("menu.dx12.master.illumination_replaced", "Raytraced Illumination replaces this feature for the current session.");
	};
	static const std::array replacements{
		FeatureReplacement{ "LightLimitFix", []() -> const char* { return T("menu.dx12.master.llf_replaced", "NativeLLF replaces Light Limit Fix for this session."); } },
		FeatureReplacement{ "ScreenSpaceGI", illuminationReplacement },
		FeatureReplacement{ "ScreenSpaceShadows", illuminationReplacement },
		FeatureReplacement{ "DynamicCubemaps", illuminationReplacement },
		FeatureReplacement{ "TruePBR", illuminationReplacement }
	};
	const auto mode = state == ReplacementState::Effective ? GetActiveMode() : GetSelectedMode();
	return std::span(replacements).first(mode == DX12Native::RendererMode::RaytracedIllumination ? replacements.size() : 1);
}

bool DX12Control::HasRequestedFeatureReplacements() const
{
	return !globals::game::isVR && globals::state && !globals::state->IsFeatureDisabled("DX12");
}

const char* DX12Control::GetPartialReplacementNote(std::string_view feature) const
{
	if (!ReplacesShadowMaps())
		return nullptr;
	if (feature == "VolumetricShadows")
		return T("menu.dx12.illumination.replaces_volumetric_shadows", "Raytraced Illumination controls direct light and shadows here.");
	if (feature == "InteriorSun" && globals::game::tes && globals::game::tes->interiorCell)
		return T("menu.dx12.illumination.replaces_interior_sun", "Raytraced Illumination controls direct sunlight here. Shadow distance and double-sided rendering have no effect. Light intensity and window glow still apply.");
	return nullptr;
}

void DX12Control::DrawUnloadedUI()
{
	DrawSimpleSettings();
	if (!failedLoadedMessage.empty())
		Feature::DrawUnloadedUI();
}

void DX12Control::DrawSimpleSettings()
{
	using DX12Native::RendererMode;
	const char* modes[] = {
		T("menu.dx12.master.mode_off", "Off"),
		T("menu.dx12.master.mode_rt_shadows", "RT Shadows"),
		T("menu.dx12.master.mode_raytraced_illumination", "Raytraced Illumination"),
#ifdef OS_NATIVE_RENDERER
		T("menu.dx12.master.mode_native", "Native Renderer (next launch)"),
#endif
	};
	int selected = static_cast<int>(GetSelectedMode());
	int modeCount = IM_ARRAYSIZE(modes);
#ifdef OS_NATIVE_RENDERER
	constexpr int native = IM_ARRAYSIZE(modes) - 1;
	if (globals::game::isVR)
		--modeCount;
	else if (OSNative::Pending())
		selected = native;
#endif
	if (ImGui::Combo(T("menu.dx12.master.mode", "DX12 Mode"), &selected, modes, modeCount)) {
#ifdef OS_NATIVE_RENDERER
		if (!OSNative::Queue(selected == native) || selected == native)
			return;
#endif
		const auto requested = static_cast<RendererMode>(selected);
		const auto previous = GetPreferredMode();
		const auto preferred = requested == RendererMode::Off ? previous : requested;
		// SetFeatureBootEnabled records the next shader cache's expected feature replacements.
		SetPreferredMode(preferred);
		json preferences;
		SaveBootPreferences(preferences["General"]);
		if (globals::state->SetFeatureBootEnabled(GetShortName(), requested != RendererMode::Off, preferences)) {
			globals::state->CheckSettingsChanged({ { "General", { { "DX12 Mode", true } } }, { "Disable at Boot", { { GetShortName(), true } } } });
		} else
			SetPreferredMode(previous);
	}
	ImGui::TextDisabled(T("menu.dx12.master.active_mode", "Current session: %s"), modes[static_cast<int>(GetActiveMode())]);
#ifdef OS_NATIVE_RENDERER
	if (OSNative::Pending())
		ImGui::TextWrapped("%s", T("menu.dx12.master.native_summary", "Restart to run DX12 inside Open Shaders for one session. Press Del for native settings. Your previous renderer returns on the following launch."));
	if (OSNative::QueueFailed())
		ImGui::TextWrapped("%s", T("menu.dx12.master.native_error", "Could not change the next launch. Check the native renderer bundle, write access and OpenShaders.log."));
#endif
	if (HasAnyPendingRestart())
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "Restart the game to apply this mode. The current renderer stays active until then."));
	if (GetSelectedMode() == RendererMode::RaytracedIllumination)
		ImGui::TextWrapped("%s", T("menu.dx12.master.illumination_summary", "Uses native DX12 materials and lighting with DX11 rendering. Replaces TruePBR, Screen Space GI and Dynamic Cubemaps in this mode."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
	bool changed = ImGui::Checkbox(T("menu.dx12.budget.enabled", "Enable dynamic budgeting"), &settings.Budget.enabled);
	ImGui::BeginDisabled(!settings.Budget.enabled);
	changed |= ImGui::SliderInt(T("menu.dx12.budget.target_fps", "Target pre-FG FPS"), &settings.Budget.targetFps, DX12::kMinTargetFps, DX12::kMaxTargetFps);
	ImGui::EndDisabled();
	if (changed)
		DX12::WorkloadBudget().Configure(settings.Budget);
	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	Scene().DrawSettings();
}

void DX12Control::DrawIlluminationSettings()
{
	auto values = GetIlluminationSettings();
	const auto fitSlider = [](const char* label) {
		const float available = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(label, nullptr, true).x - ImGui::GetStyle().ItemInnerSpacing.x;
		if (available > 0 && available < ImGui::CalcItemWidth())
			ImGui::SetNextItemWidth(available);
	};
	const auto slider = [&](const char* label, float& value, Util::Range range, const char* format) {
		const float previous = value;
		fitSlider(label);
		if (!ImGui::SliderFloat(label, &value, range.minimum, range.maximum, format, ImGuiSliderFlags_AlwaysClamp))
			return false;
		value = Util::ClampFinite(value, range.minimum, range.maximum, previous);
		return true;
	};

	const auto sampling = [](auto& signal) {
		bool edited = false;
		edited |= Util::CheckboxTip(T("menu.dx12.illumination.quarter", "Quarter trace"), &signal.quarter,
			T("menu.dx12.illumination.quarter_tip", "Trace one sample per 2 by 2 block, then upsample. Checkerboard can halve the remaining samples."));
		edited |= Util::CheckboxTip(T("menu.dx12.illumination.checker", "Checkerboard"), &signal.checkerboard,
			T("menu.dx12.illumination.checker_tip", "Trace alternating pixels on the selected trace grid. The pattern swaps each frame."));
		return edited;
	};

	const auto reconstruction = [&](DX12::ReconstructionMode& mode, DX12::NativeFilterSettings& native,
									const DX12::NativeFilterSettings& defaults, uint32_t maxFrames = DX12::NativeFilterSettings::kFrames.maximum) {
		const char* choices[]{
			T("menu.dx12.illumination.reconstruction_off", "Off"),
			T("menu.dx12.illumination.performance", "Performance"),
			T("menu.dx12.illumination.native", "Native reconstruction")
		};
		int selection = static_cast<int>(mode);
		bool edited = ImGui::Combo(T("menu.dx12.illumination.denoiser", "Denoiser"), &selection, choices, IM_ARRAYSIZE(choices));
		mode = static_cast<DX12::ReconstructionMode>(selection);
		Util::HoverTip(T("menu.dx12.illumination.denoiser_tip", "Off leaves tracing on and skips denoising. Performance uses fewer samples during filtering. Native reconstruction uses the full filter and feeds the cleaned result into the next frame."));
		if (mode != DX12::ReconstructionMode::Off && ImGui::TreeNode(T("menu.dx12.illumination.native_settings", "Reconstruction settings"))) {
			ImGui::TextWrapped("%s", T("menu.dx12.illumination.native_help", "Raise edge protection to reduce blending across surfaces. A history weight of 0.50 uses a running average. Set history length or weight to zero to use only this frame."));
			edited |= slider(T("menu.dx12.illumination.native_spatial", "Spatial strength"), native.spatialStrength, native.kSpatial, "%.2f");
			const char* framesLabel = T("menu.dx12.illumination.native_frames", "History limit (samples)");
			fitSlider(framesLabel);
			int frames = static_cast<int>(native.historyFrames);
			if (ImGui::SliderInt(framesLabel, &frames, native.kFrames.minimum, static_cast<int>(maxFrames), "%d", ImGuiSliderFlags_AlwaysClamp)) {
				native.historyFrames = static_cast<uint32_t>(frames);
				edited = true;
			}
			ImGui::BeginDisabled(!native.historyFrames);
			edited |= slider(T("menu.dx12.illumination.native_history", "History weight"), native.historyWeight, native.kTemporal, "%.2f");
			ImGui::EndDisabled();
			edited |= slider(T("menu.dx12.illumination.native_edge", "Edge protection"), native.edgeStrength, native.kEdge, "%.2f");
			edited |= slider(T("menu.dx12.illumination.native_normal", "Minimum normal agreement"), native.normalAgreement, native.kNormal, "%.3f");
			edited |= slider(T("menu.dx12.illumination.native_depth", "Relative depth tolerance"), native.depthTolerance, native.kDepth, "%.3f");
			if (ImGui::Button(T("menu.dx12.illumination.native_reset", "Reset filter for this signal"))) {
				native = defaults;
				edited = true;
			}
			ImGui::TreePop();
		}
		return edited;
	};

	const auto indirect = [&](const char* id, DX12::IlluminationSampling& signal, DX12::ReconstructionMode& mode,
							  DX12::NativeFilterSettings& native, const DX12::NativeFilterSettings& defaults,
							  uint32_t maxFrames = DX12::NativeFilterSettings::kFrames.maximum) {
		ImGui::PushID(id);
		bool edited = sampling(signal);
		edited |= reconstruction(mode, native, defaults, maxFrames);
		ImGui::PopID();
		return edited;
	};

	if (!Util::BeginPillTabBar("##IlluminationSignals"))
		return;
	bool changed = false;
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.direct", "Direct light and shadows"))) {
		auto& direct = values.direct;
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_enabled", "Direct lighting"), &direct.enabled,
			T("menu.dx12.illumination.direct_enabled_tip", "Use a shared visibility pass for lamps and sunlight indoors and outdoors. Disable to return to the fallback lighting path."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.cast_shadows", "Cast shadows"), &direct.shadows,
			T("menu.dx12.illumination.cast_shadows_tip", "For an unshadowed comparison leave Direct lighting on and turn this off. Lamps and sunlight stay active. Secondary shadow rays also stop."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.character_receivers", "Character ray visibility"), &direct.characterReceivers,
			T("menu.dx12.illumination.character_receivers_tip", "Include the player and NPCs in primary hits, ray-traced AO, GI and reflections. Turning this off keeps the visible models and lets these rays reach the scene behind them."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.character_casters", "Character shadow casting"), &direct.characterCasters,
			T("menu.dx12.illumination.character_casters_tip", "Let the player and NPCs block lamp and sun rays. Turning this off while character hits are on also suppresses contact shadows from moving objects because they share one depth channel."));
		ImGui::BeginDisabled(!direct.enabled);
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_glow", "Glowing surfaces light the room"), &direct.glowLamps,
			T("menu.dx12.illumination.direct_glow_tip", "Bright windows, embers, lava and other glowing meshes cast light and soft shadows. A glowing surface is skipped where the game already placed a lamp beside it."));
		ImGui::BeginDisabled(!direct.glowLamps);
		changed |= slider(T("menu.dx12.illumination.direct_glow_strength", "Glowing surface strength"), direct.glowStrength, direct.kGlowStrength, "%.2f");
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!values.TraceGI());
		changed |= slider(T("menu.dx12.illumination.direct_fill", "Game ambient light"), direct.authoredFill, direct.kAuthoredFill, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.direct_fill_tip", "How much of the game's own ambient light stays in interiors. At 0 a room is lit only by lamps, sunlight, glowing surfaces and their bounced light, so places no light reaches are black. Needs diffuse GI."));
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!direct.shadows);
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.sun", "Trace dominant light"), &direct.dominantLight);
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.stochastic", "Stochastic emitter sampling"), &direct.stochastic,
			T("menu.dx12.illumination.stochastic_tip", "Sample the area of each light each frame. Local and directional shadows share one reconstruction pass."));
		changed |= reconstruction(direct.mode, direct.filter, direct.kFilter);
		ImGui::BeginDisabled(!direct.enabled);
		changed |= slider(T("menu.dx12.illumination.direct_samples", "Lamp rays per pixel"), direct.samples, direct.kSamples, "%.0f");
		Util::HoverTip(T("menu.dx12.illumination.direct_samples_tip", "More rays give steadier shadows where many lamps overlap, at a higher GPU cost."));
		changed |= slider(T("menu.dx12.illumination.direct_lamp_size", "Lamp size (game units)"), direct.lampSize, direct.kLampSize, "%.1f");
		Util::HoverTip(T("menu.dx12.illumination.direct_lamp_size_tip", "Larger lamps cast softer shadows. Lamps that define their own size ignore this."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_size_by_reach", "Size lamps by reach"), &direct.sizeByReach,
			T("menu.dx12.illumination.direct_size_by_reach_tip", "Lamps that light a small area, such as candles, get a smaller size and sharper shadows. Large fires get a bigger size and softer shadows."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_coloured", "Coloured shadows"), &direct.colouredShadows,
			T("menu.dx12.illumination.direct_coloured_tip", "Let glass and other see-through surfaces dim and tint the light of lamps and the sun. Stained windows colour the sunlight they let in."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_contact", "Contact shadows"), &direct.contactShadows,
			T("menu.dx12.illumination.direct_contact_tip", "Find the small shadows where objects touch, which a ray starts too far away to see. Applies to lamps and the sun."));
		ImGui::BeginDisabled(!direct.contactShadows);
		changed |= slider(T("menu.dx12.illumination.direct_contact_length", "Contact shadow length (game units)"), direct.contactLength, direct.kContactLength, "%.0f");
		ImGui::EndDisabled();
		changed |= slider(T("menu.dx12.illumination.direct_micro", "Surface detail shadows"), direct.microShadows, direct.kMicroShadows, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.direct_micro_tip", "Control how strongly surface normals, material occlusion and native height maps shade fine details."));
		changed |= slider(T("menu.dx12.illumination.direct_sun_softness", "Sun softness (degrees)"), direct.sunSoftness, direct.kSunSoftness, "%.2f");
		changed |= slider(T("menu.dx12.illumination.direct_clearance", "Lamp fixture clearance (game units)"), direct.fixtureClearance, direct.kFixtureClearance, "%.0f");
		Util::HoverTip(T("menu.dx12.illumination.direct_clearance_tip", "The most of a lamp's own holder that may be ignored when it boxes the lamp in. Each lamp ignores only as much as it needs to shine, so open candles still shadow their own foot. Lower it if light passes through thin objects near lamps."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_all_lamps", "All lamps cast shadows"), &direct.allLampsCastShadows,
			T("menu.dx12.illumination.direct_all_lamps_tip", "When off, only lamps set to cast shadows by the game or a mod do. Other lamps can then shine through walls."));
		ImGui::EndDisabled();
		ImGui::SeparatorText(T("menu.dx12.illumination.shared", "Offscreen lighting"));
		ImGui::BeginDisabled(!(values.enableGI && values.offscreenGI) && !(values.enableReflections && values.offscreenReflections));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.secondary_shadows", "Trace shadows at secondary hits"), &values.secondaryShadows,
			T("menu.dx12.illumination.secondary_shadows_tip", "Trace additional visibility rays to reduce light leaking through walls in offscreen GI and reflections."));
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		if (direct.enabled && !direct.shadows && ReplacesShadowMaps())
			ImGui::TextDisabled("%s", T("menu.dx12.illumination.unshadowed", "Direct lighting active without shadows."));
		else
			ImGui::TextDisabled("%s", Scene().DirectLightingFailed() ? T("menu.dx12.illumination.direct_failed", "Tracing failed. Check the log for details.") :
									  ReplacesShadowMaps()           ? T("menu.dx12.illumination.direct_active", "Direct lighting controls visibility.") :
																	   T("menu.dx12.illumination.direct_inactive", "Shadow maps are in use."));
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.gi", "Global illumination"))) {
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.enable_gi", "Enable diffuse GI"), &values.enableGI);
		ImGui::BeginDisabled(!values.enableGI);
		changed |= slider(T("menu.dx12.illumination.gi_strength", "GI strength"), values.giStrength, values.kStrength, "%.2f");
		changed |= slider(T("menu.dx12.illumination.gi_distance", "GI distance (game units)"), values.giDistance, values.kDistance, "%.0f");
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.offscreen_gi", "Offscreen GI"), &values.offscreenGI,
			T("menu.dx12.illumination.offscreen_gi_tip", "Shade offscreen surfaces with reduced texture detail, fading to average material values at distance."));
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!values.TraceGI());
		changed |= indirect("GI", values.giTrace, values.giMode, values.giNative, values.kDiffuseNative);
		ImGui::EndDisabled();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.ao", "Ambient occlusion"))) {
		const char* modes[]{
			T("menu.dx12.illumination.ao_off", "Off"),
			T("menu.dx12.illumination.ao_screen", "Screen space"),
			T("menu.dx12.illumination.ao_ray", "Ray traced")
		};
		int mode = int(values.occlusion);
		changed |= ImGui::Combo(T("menu.dx12.illumination.ao_method", "Occlusion method"), &mode, modes, IM_ARRAYSIZE(modes));
		values.occlusion = DX12::AmbientOcclusion(mode);
		Util::HoverTip(T("menu.dx12.illumination.ao_tip", "Screen space samples nearby depth. Ray traced reuses the GI ray or traces a short ray when GI is off. Both affect only ambient lighting."));
		ImGui::BeginDisabled(values.occlusion == DX12::AmbientOcclusion::Off);
		changed |= slider(T("menu.dx12.illumination.ao_radius", "AO radius (game units)"), values.aoRadius, values.kAORadius, "%.0f");
		changed |= slider(T("menu.dx12.illumination.ao_strength", "AO strength"), values.aoStrength, values.kAOStrength, "%.2f");
		ImGui::EndDisabled();

		if (values.occlusion == DX12::AmbientOcclusion::RayTraced)
			changed |= indirect("Occlusion", values.aoTrace, values.aoMode, values.aoNative, values.kAONative);
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.reflections", "Reflections"))) {
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.enable_reflections", "Enable reflections"), &values.enableReflections);
		ImGui::BeginDisabled(!values.enableReflections);
		changed |= slider(T("menu.dx12.illumination.reflection_strength", "Reflection strength"), values.reflectionStrength, values.kStrength, "%.2f");
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.glossy_only", "Focus on glossy reflections"), &values.glossyReflectionsOnly,
			T("menu.dx12.illumination.glossy_only_tip", "Skip weak, rough reflections. Dynamic budgeting raises the gloss threshold for weaker materials under load. Water is unaffected."));
		changed |= slider(T("menu.dx12.illumination.glossiness", "Reflection glossiness"), values.reflectionGlossiness, values.kRoughness, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.glossiness_tip", "Adjust opaque reflections from rough to polished. 0.50 keeps the material gloss."));
		changed |= slider(T("menu.dx12.illumination.reflection_distance", "Reflection distance (game units)"), values.reflectionDistance, values.kDistance, "%.0f");
		changed |= slider(T("menu.dx12.illumination.max_roughness", "Maximum surface roughness"), values.maxRoughness, values.kRoughness, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.max_roughness_tip", "Lower this to trace reflections only on smoother opaque surfaces."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.offscreen_reflections", "Offscreen reflections"), &values.offscreenReflections,
			T("menu.dx12.illumination.offscreen_reflections_tip", "Sample offscreen materials, including normals, emission and physical highlights, at reduced detail."));
		changed |= indirect("Reflections", values.reflectionTrace, values.reflectionMode, values.reflectionNative, values.kReflectionNative,
			DX12::NativeFilterSettings::kReflectionFrames);
		ImGui::BeginDisabled(values.reflectionMode == DX12::ReconstructionMode::Off);
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.edge_glow", "Soften isolated highlights into a glow"), &values.reflectionEdgeGlow,
			T("menu.dx12.illumination.edge_glow_tip", "Convert isolated reflection spikes into a softer glow while keeping their color. Available with Performance and Native reconstruction."));
		ImGui::EndDisabled();
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.water", "Trace water reflections"), &values.waterReflections);
		Util::HoverTip(T("menu.dx12.illumination.water_tip", "Water shares the reflection sampling and denoiser choice. Its history is limited to two samples to follow waves."));
		ImGui::BeginDisabled(!values.waterReflections);
		if (slider(T("menu.dx12.illumination.water_strength", "Water reflection strength"), values.waterReflectionStrength, values.kRoughness, "%.2f")) {
			values.QuantizeWaterStrength();
			changed = true;
		}
		Util::HoverTip(T("menu.dx12.illumination.water_strength_tip", "0.00 disables reflections. 1.00 makes water a mirror."));
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
	if (changed)
		illumination.store(values, std::memory_order_relaxed);
}

void DX12Control::DrawSettings()
{
	if (!IsActive()) {
		DrawSimpleSettings();
		return;
	}
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
		Resources().DrawResourceStatus();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (ExecutesRaytracedIllumination() && Util::BeginPillTabItem(T("menu.dx12.tab.illumination", "Illumination"))) {
		DrawIlluminationSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		const auto budget = DX12::WorkloadBudget().Snapshot();
		ImGui::SeparatorText(T("menu.dx12.budget.heading", "Dynamic workload budgeting"));
		ImGui::Text(T("menu.dx12.budget.fps_stats", "Pre-FG FPS %.1f / %d"), budget.fps, budget.settings.targetFps);
		ImGui::Text(T("menu.dx12.budget.stage_stats", "Workload stage %u / %u"), budget.stage, DX12::kMaximumWorkloadStage);
		ImGui::Text(T("menu.dx12.budget.pressure_stats", "Requested: %u | Applied pressure: %.2f"), budget.requestedStage, budget.appliedPressure);
		if (ExecutesRaytracedIllumination()) {
			auto values = GetIlluminationSettings();
			const char* views[]{ T("menu.dx12.illumination.material_view_off", "Rendered scene"),
			T("menu.dx12.illumination.material_view_base", "Base color"),
			T("menu.dx12.illumination.material_view_metallic", "Metallic"),
			T("menu.dx12.illumination.material_view_roughness", "Roughness"),
			T("menu.dx12.illumination.material_view_ao", "Material AO"),
			T("menu.dx12.illumination.material_view_emission", "Emission"),
			T("menu.dx12.illumination.material_view_resolution", "Resident texture size"),
			T("menu.dx12.illumination.material_view_mip", "Resident mip"),
			T("menu.dx12.illumination.material_view_fallback", "Residency and fallback"),
			T("menu.dx12.illumination.material_view_height", "Height"),
			T("menu.dx12.illumination.material_view_match", "Primary depth agreement") };
			static_assert(IM_ARRAYSIZE(views) == DX12::IlluminationSettings::kLastMaterialView + 1);
			int view = static_cast<int>(values.materialView);
			if (ImGui::Combo(T("menu.dx12.illumination.material_view", "Material view"), &view, views, IM_ARRAYSIZE(views))) {
				values.materialView = static_cast<uint32_t>(view);
				illumination.store(values, std::memory_order_relaxed);
			}
			Util::HoverTip(T("menu.dx12.illumination.material_view_tip", "Green shows detail tiles, blue shows base tiles and orange shows averages. Red means a missing map, yellow a missing marked set, cyan a feature without RMAOS and magenta an unavailable or mismatched hit."));
			const auto gloss = values.MinimumReflectionGloss(budget.appliedPressure);
			if (gloss > 0)
				ImGui::Text(T("menu.dx12.budget.gloss_stats", "Minimum gloss for weak reflections %.3f"), gloss);
		}
		ImGui::Text(T("menu.dx12.budget.frame_time_stats", "Fast / slow frame time: %.2f / %.2f ms"), budget.fastMs, budget.slowMs);
		ImGui::Text(T("menu.dx12.budget.skip_stats", "Skipped light updates %llu / rigid updates %llu"),
			static_cast<unsigned long long>(budget.skippedLights), static_cast<unsigned long long>(budget.skippedMovers));
		if (const auto inventory = NativeLLF::Get().GetLatest())
			ImGui::Text(T("menu.dx12.budget.admission_stats", "Visual lights %u admitted / %u excluded / %u eligible"),
				static_cast<unsigned>(inventory->sources.size()), inventory->adaptiveExcluded, inventory->adaptiveEligible);
		for (size_t i = 0; i < DX12::kEngineWorkCount; ++i) {
			const auto& work = budget.engineWork[i];
			ImGui::Text(T("menu.dx12.budget.engine_work_stats", "%s: %llu admitted / %llu skipped"),
				DX12::kEngineWorkNames[i], static_cast<unsigned long long>(work.admitted), static_cast<unsigned long long>(work.skipped));
		}
		if (budget.settings.enabled && budget.stage == DX12::kMaximumWorkloadStage && budget.fps < budget.settings.targetFps * DX12::kOverloadFpsFraction)
			ImGui::TextDisabled("%s", T("menu.dx12.budget.minimum_fps", "Maximum workload reduction; target not reached."));
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		Resources().DrawSettings();
		Resources().DrawDevResourceStatus();
		Scene().DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

std::vector<std::pair<std::string_view, std::string_view>> DX12Control::GetShaderDefineOptions()
{
	if (ExecutesRaytracedIllumination())
		return { { "NATIVE_LLF", "1" }, { DX12Native::kIlluminationDefine, "1" } };
	return { { "NATIVE_LLF", "1" } };
}

std::vector<std::string_view> DX12Control::GetPixelOnlyShaderDefines()
{
	return { "NATIVE_LLF", DX12Native::kIlluminationDefine };
}

std::string_view DX12Control::GetPixelShaderCacheSuffix(RE::BSShader::Type a_type)
{
	if (!loaded || !HasShaderDefine(a_type))
		return {};
	if (ExecutesRaytracedIllumination())
		return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-RTGI-Owner-Od" : kIlluminationCacheSuffix;
	return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-Od" : "-NativeLLF";
}

void DX12Control::LoadSettings(json& input)
{
	const Settings defaults{};
	illumination.store(input.value("RaytracedIllumination", DX12::IlluminationSettings{}), std::memory_order_relaxed);
	settings.Budget.enabled = input.value("DynamicBudget", defaults.Budget.enabled);
	settings.Budget.targetFps = std::clamp(input.value("TargetPreFGFPS", defaults.Budget.targetFps), DX12::kMinTargetFps, DX12::kMaxTargetFps);
	if (globals::game::isVR) {
		loaded = false;
		return;
	}
	if (!loaded)
		return;
	auto native = input.value("NativeLLF", json::object());
	auto resources = input.value("Resources", json::object());
	auto scene = input.value("NativeScene", json::object());
	const auto current = session.load(std::memory_order_acquire);
	if (current == SessionState::Stopped)
		return;
	if (current == SessionState::Inactive) {
		probedAdapter = ProbeEngineAdapter(GetPreferredMode() == DX12Native::RendererMode::RaytracedIllumination);
		auto candidate = std::make_unique<Services>();
		candidate->resources.LoadSettings(resources);
		candidate->scene.LoadSettings(scene);
		candidate->lighting.LoadSettings(native);
		DX12::WorkloadBudget().Configure(settings.Budget);
		ClusteredLighting::SelectNativeRenderer();
		services = std::move(candidate);
		modeBootSnapshot.LatchIfNeeded(modeSettings);
		session.store(SessionState::Active, std::memory_order_release);
	} else {
		DX12::WorkloadBudget().Configure(settings.Budget);
		Lighting().LoadSettings(native);
		Resources().LoadSettings(resources);
		Scene().LoadSettings(scene);
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "DynamicBudget", settings.Budget.enabled },
		{ "TargetPreFGFPS", settings.Budget.targetFps } };
	output["RaytracedIllumination"] = GetIlluminationSettings();
	NativeLLF::LightingFeature::SaveSettings(output["NativeLLF"], services ? &services->lighting : nullptr);
	DX12Resources::SaveSettings(output["Resources"], services ? &services->resources : nullptr);
	DX12NativeScene::SaveSettings(output["NativeScene"], services ? &services->scene : nullptr);
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	auto expected = SessionState::Active;
	if (!session.compare_exchange_strong(expected, SessionState::Stopped, std::memory_order_acq_rel))
		return;
	DX12Native::Startup::Stop();
	NativeLLF::Get().Reset();
	Scene().OnRuntimeDisabled();
	Resources().OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::OnGameWindowClose()
{
	DX12Native::Startup::Stop();
	DX12::ShutdownTaskScheduler();
}

void DX12Control::RegisterUxActions()
{
	if (!IsActive())
		return;
	FEATURE_QUERY("status", "Native shadow pipeline readiness, grid, published TLAS counts and last indirect reconstruction masks (GI 1, reflections 2, AO 256). Params: none.",
		[](const Feature*, const json&) -> json { return globals::features::dx12NativeScene().GetStatus(); });
	FEATURE_QUERY("illumination", "Current Raytraced Illumination settings. direct.mode, giMode, aoMode and reflectionMode select 0 Off, 1 Performance or 2 Native reconstruction. direct.enabled and direct.shadows control direct light and shadow casting independently. materialView selects the rendered scene (0) or a physical material diagnostic (1-10).",
		[](const Feature*, const json&) -> json { return globals::features::dx12Control.GetIlluminationSettings(); });
	if (ExecutesRaytracedIllumination()) {
		FEATURE_COMMAND("reconstruction", "Update Raytraced Illumination settings for comparison. Supply a partial settings object using the same fields as the illumination query, including materialView (0-10). Unspecified fields are preserved.",
			[](Feature*, const json& args) {
				auto& control = globals::features::dx12Control;
				if (!control.ExecutesRaytracedIllumination() || !args.is_object())
					return;
				json settings = control.GetIlluminationSettings();
				settings.update(args, true);
				control.illumination.store(settings.get<DX12::IlluminationSettings>(), std::memory_order_relaxed);
			});
	}
	FEATURE_QUERY("inventory", "Returns the current native light inventory counts and frame. Params: none.",
		([](const Feature*, const json&) {
			const auto snapshot = NativeLLF::Get().GetLatest();
			if (!snapshot)
				return json::object();
			auto status = NativeLLF::InventoryStatus(*snapshot);
			status["lights"] = snapshot->sources.size();
			status["particles"] = snapshot->particleCount;
			status["backgroundGroupingPublications"] = snapshot->backgroundGroupingPublications;
			return status;
		}));
}

void DX12Control::PostPostLoad()
{
	if (!IsActive())
		return;
	ShadowCasterManager::InstallEngineShadowGuards();
	Lighting().PostPostLoad();
	Scene().PostPostLoad();
	if (ExecutesRaytracedIllumination()) {
		DX12::InstallIlluminationMaterials();
		stl::write_vfunc<0x7, RestoreWater>(RE::VTABLE_BSWaterShader[0]);
	}
}

void DX12Control::DataLoaded()
{
	if (!IsActive())
		return;
	if (ExecutesRaytracedIllumination())
		DX12::IndexIlluminationLandMaterials();
	Lighting().DataLoaded();
	Resources().DataLoaded();
	DX12Native::Startup::Begin(ExecutesRaytracedIllumination());
}

void DX12Control::ClearShaderCache()
{
	ClearShaderCacheScoped();
	DX12Native::Startup::Reload();
}

void DX12Control::ClearShaderCacheScoped()
{
	if (ExecutesRaytracedIllumination()) {
		services->shore.ClearShaderCache();
		services->fire.ClearShaderCache();
	}
}

void DX12Control::OnShaderSourceChanged(const std::filesystem::path& path)
{
	if (Util::IEquals(Util::PathToUtf8(path.extension()), ".dxil") &&
		Util::IEquals(Util::PathToUtf8(path.parent_path().filename()), DX12Native::Shaders::kDirectory))
		DX12Native::Startup::RequestReload();
}

void DX12Control::SetupResources()
{
	if (UsesNativeLLF() && globals::d3d::device) {
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		winrt::com_ptr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) && SUCCEEDED(dxgiDevice->GetAdapter(adapter.put())) &&
			SUCCEEDED(adapter->GetDesc(&desc)) && (desc.AdapterLuid.LowPart != probedAdapter.LowPart || desc.AdapterLuid.HighPart != probedAdapter.HighPart))
			logger::warn("[DX12] The game's device is on another adapter than the one checked at start; native DX12 may fail on it");
	}
	if (UsesNativeLLF())
		Lighting().SetupResources();
	if (ExecutesRaytracedIllumination()) {
		Scene().PrepareIlluminationShader();
		services->shore.SetupResources();
		services->fire.SetupResources();
	}
}

void DX12Control::OnWorldRenderBegin()
{
	if (ExecutesRaytracedIllumination()) {
		services->shore.BeginWorld();
		services->fire.BeginWorld();
	}
}

void DX12Control::PostWorld()
{
	if (ExecutesRaytracedIllumination())
		services->fire.Draw();
}

void DX12Control::UpdateIlluminationMaterial(const RE::BSRenderPass* pass)
{
	if (!ExecutesRaytracedIllumination())
		return;
	DX12::UpdateIlluminationMaterial(pass, services->fire, services->shore);
	if (pass && pass->shader && pass->shader->shaderType == RE::BSShader::Type::Water) {
		EndWater();
		shoreDraw = services->shore.Begin(*pass);
	}
}

void DX12Control::OnDraw()
{
	if (shoreDraw)
		services->shore.Bind();
}

void DX12Control::EndWater()
{
	if (shoreDraw) {
		services->shore.End();
		shoreDraw = false;
	}
}

ID3D11Buffer* DX12Control::ShorePlacements() const
{
	return ExecutesRaytracedIllumination() ? services->shore.Placements() : nullptr;
}

void DX12Control::OnPreShadowMapsComplete()
{
	if (UsesNativeLLF())
		Scene().DispatchNativeVisibility();
}

void DX12Control::OnWorldCameraBuilt(RE::BSGraphics::CameraStateData& a_entry, bool a_jitter)
{
	if (globals::game::isVR || !UsesNativeLLF())
		return;
	if (auto entry = DX12Native::ReadCameraStateEntry(a_entry, a_jitter))
		Scene().OnWorldCameraBuilt(*entry, a_jitter);
}

void DX12Control::OnWorldCameraPublished()
{
	if (!globals::game::isVR && UsesNativeLLF())
		Scene().OnWorldCameraPublished();
}

void DX12Control::OnFrameJitterReady()
{
	if (!globals::game::isVR && UsesNativeLLF())
		Scene().OnFrameJitterReady();
}

void DX12Control::Prepass()
{
	if (UsesNativeLLF())
		Lighting().Prepass();
}

void DX12Control::Reset()
{
	if (services && GetActiveMode() == DX12Native::RendererMode::RaytracedIllumination)
		services->scene.UpdateRasterAO(false, false, false);
	if (!UsesNativeLLF())
		return;
	Lighting().Reset();
	if (IsActive())
		Resources().Reset();
}

void DX12Control::PreShadowMaps()
{
	if (!UsesNativeLLF())
		return;
	if (IsActive() && ExecutesRaytracedIllumination())
		Scene().LatchIllumination();
	Lighting().PreShadowMaps();
	if (IsActive()) {
		Resources().PreShadowMaps();
		Scene().PreShadowMaps();
	}
}

bool DX12Control::ShouldSkipRenderPass(const RE::BSRenderPass* pass)
{
	if (!pass)
		return false;
	if (!Util::IsShadowMapPass()) {
		using enum RE::BSShader::Type;
		return pass->shader && (pass->shader->shaderType == Effect || pass->shader->shaderType == Particle) &&
		       ExecutesRaytracedIllumination() && DX12::SkipShoreSplash(*pass, services->shore);
	}
	if (ShadowCasterManager::RejectCyclicPassChain(pass) || ShadowCasterManager::EngineShadowResetPending())
		return true;
	const bool freed = Util::IsRenderPassFreed(pass, Util::PassCheck::AttachedGeometry);
	if (freed) {
		static std::atomic<uint32_t> skipped{ 0 };
		if (const auto count = skipped.fetch_add(1, std::memory_order_relaxed) + 1; count <= 3 || count % 1000 == 0)
			logger::warn("[DX12] Skipped a shadow draw with freed geometry (total {})", count);
	}
	if (freed || !ExecutesRaytracedIllumination() || !Scene().SkipShadowMapDraw())
		return freed;
	// Shadow passes also reveal casters outside the view, which the ray scene still needs.
	if (const auto finish = OnRenderPassBegin(pass))
		finish();
	return true;
}

bool DX12Control::WantsDirectLighting() const
{
	return ExecutesRaytracedIllumination() && GetIlluminationSettings().direct.enabled && globals::game::tes;
}

bool DX12Control::ReplacesShadowMaps() const
{
	return ExecutesRaytracedIllumination() && services && services->scene.ReplacesShadowMaps();
}

float DX12Control::AuthoredFill() const
{
	const auto values = GetIlluminationSettings();
	return values.TraceGI() && ReplacesShadowMaps() && globals::game::tes && globals::game::tes->interiorCell ? values.direct.authoredFill : 1.0f;
}

void DX12Control::OnSkyAmbientColors(std::span<RE::NiColor> a_colors)
{
	const float fill = AuthoredFill();
	for (auto& color : a_colors)
		color = { color.red * fill, color.green * fill, color.blue * fill };
}

std::function<void()> DX12Control::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	return IsActive() ? Scene().OnRenderPassBegin(pass) : nullptr;
}

void DX12Control::OnOpaqueRasterReady()
{
	if (IsActive())
		Scene().OnOpaqueRasterReady();
}

void DX12Control::OnLoadingMenuEvent(bool opening)
{
	if (!IsActive())
		return;
	Resources().OnLoadingMenuEvent(opening);
	Scene().OnLoadingMenuEvent(opening);
}

void DX12Control::OnSceneTransitionReset(bool opening)
{
	if (!UsesNativeLLF())
		return;
	if (opening)
		ShadowCasterManager::InvalidateEngineShadowBatches();
	Lighting().OnSceneTransitionReset(opening);
	if (ExecutesRaytracedIllumination())
		services->shore.Reset();
	if (IsActive()) {
		Resources().OnSceneTransitionReset(opening);
		Scene().OnSceneTransitionReset(opening);
	}
}

void DX12Control::DrawOverlay()
{
	if (IsActive())
		Scene().DrawOverlay();
}

bool DX12Control::IsOverlayVisible() const
{
	return IsActive() && services->scene.IsOverlayVisible();
}
