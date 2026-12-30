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
#include "IlluminationMaterials.h"
#include "IlluminationShore.h"
#include "NativePipelineStartup.h"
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
	constexpr std::string_view kIlluminationCacheSuffix = "-NativeLLF-RTGI";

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
			for (const auto& program : kRays)
				requireShader(program.name);
			for (const auto& program : kDirect)
				requireShader(program.name);
			for (const auto& program : kRecurrent)
				requireShader(program.name);
			for (const auto& program : { kShadowFilter, kDenoise, kRegeneration })
				requireShader(program.name);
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
	return globals::state && GetSelectedMode() != GetActiveMode();
}

std::span<const Feature::FeatureReplacement> DX12Control::GetFeatureReplacements(ReplacementState state) const
{
	static constexpr auto indirect = []() -> const char* {
		return T("menu.dx12.master.illumination_replaced", "Raytraced Illumination replaces this feature for the current session.");
	};
	static const std::array replacements{
		FeatureReplacement{ "LightLimitFix", []() -> const char* { return T("menu.dx12.master.llf_replaced", "NativeLLF replaces Light Limit Fix for this session."); } },
		FeatureReplacement{ "ScreenSpaceGI", indirect },
		FeatureReplacement{ "DynamicCubemaps", indirect }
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
		return T("menu.dx12.illumination.replaces_volumetric_shadows", "Replaced in this interior by Raytraced Illumination, which traces these shadows. Active again outdoors.");
	if (feature == "InteriorSun")
		return T("menu.dx12.illumination.replaces_interior_sun", "Raytraced Illumination traces the sun shadows in this interior. Shadow distance, double-sided rendering and opening settings have no effect here. Light intensity and window glow still apply.");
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
		T("menu.dx12.master.mode_raytraced_illumination", "Raytraced Illumination")
	};
	int selected = static_cast<int>(GetSelectedMode());
	if (ImGui::Combo(T("menu.dx12.master.mode", "DX12 Mode"), &selected, modes, IM_ARRAYSIZE(modes))) {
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
	if (HasAnyPendingRestart())
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "Restart the game to apply this mode. The current renderer stays active until then."));
	if (GetSelectedMode() == RendererMode::RaytracedIllumination)
		ImGui::TextWrapped("%s", T("menu.dx12.master.illumination_summary", "Keeps DX11 rendering and PBR materials. Adds ray-traced shadows, direct light in interiors and indirect lighting, plus procedural water, ice and snow. Replaces Screen Space GI and Dynamic Cubemaps."));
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

	const auto nativeFilter = [&](DX12::NativeFilterSettings& native, const DX12::NativeFilterSettings& defaults = {}, bool useNormals = true) {
		bool edited = false;
		if (ImGui::TreeNode(T("menu.dx12.illumination.native_settings", "Native reconstruction"))) {
			ImGui::TextWrapped("%s", T("menu.dx12.illumination.native_help", "Raise edge protection to reduce blending across surfaces. More history smooths noise but can leave trails. Set history length or weight to zero to use only this frame."));
			edited |= slider(T("menu.dx12.illumination.native_spatial", "Spatial strength"), native.spatialStrength, native.kSpatial, "%.2f");
			const char* framesLabel = T("menu.dx12.illumination.native_frames", "Effective history (frames)");
			fitSlider(framesLabel);
			int frames = static_cast<int>(native.historyFrames);
			if (ImGui::SliderInt(framesLabel, &frames, native.kFrames.minimum, native.kFrames.maximum, "%d", ImGuiSliderFlags_AlwaysClamp)) {
				native.historyFrames = static_cast<uint32_t>(frames);
				edited = true;
			}
			ImGui::BeginDisabled(!native.historyFrames);
			edited |= slider(T("menu.dx12.illumination.native_history", "History weight"), native.historyWeight, native.kTemporal, "%.2f");
			ImGui::EndDisabled();
			edited |= slider(T("menu.dx12.illumination.native_edge", "Edge protection"), native.edgeStrength, native.kEdge, "%.2f");
			if (useNormals)
				edited |= slider(T("menu.dx12.illumination.native_normal", "Minimum normal agreement"), native.normalAgreement, native.kNormal, "%.3f");
			edited |= slider(T("menu.dx12.illumination.native_depth", "Relative depth tolerance"), native.depthTolerance, native.kDepth, "%.3f");
			if (ImGui::Button(T("menu.dx12.illumination.native_reset", "Reset signal to Native defaults"))) {
				native = defaults;
				edited = true;
			}
			ImGui::TreePop();
		}
		return edited;
	};

	const char* denoiserLabel = T("menu.dx12.illumination.denoiser", "Denoiser");
	const char* denoisers[]{
		T("menu.dx12.illumination.native", "Native universal"),
		T("menu.dx12.illumination.recurrent", "Recurrent"),
		T("menu.dx12.illumination.regenerate", "FSR Ray Regeneration")
	};
	const auto denoiser = [&](bool& recurrent) {
		int selection = recurrent ? 1 : 0;
		const bool edited = ImGui::Combo(denoiserLabel, &selection, denoisers, IM_ARRAYSIZE(denoisers) - 1);
		recurrent = selection != 0;
		Util::HoverTip(T("menu.dx12.illumination.recurrent_tip", "Recurrent builds each frame on the last cleaned one, which removes more grain than Native. Native uses only this signal's nearby samples and a short history."));
		return edited;
	};

	const auto nativeTrace = [&](const char* id, DX12::IlluminationSampling& signal, bool& recurrent, DX12::NativeFilterSettings& native) {
		ImGui::PushID(id);
		bool edited = sampling(signal);
		edited |= denoiser(recurrent);
		if (!recurrent)
			edited |= nativeFilter(native);
		ImGui::PopID();
		return edited;
	};

	const auto diffuseTrace = [&](DX12::IlluminationTrace& signal) {
		ImGui::PushID("GI");
		bool edited = sampling(signal);
		int selection = values.recurrentGI ? 1 : (signal.rayRegeneration ? 2 : 0);
		if (ImGui::Combo(denoiserLabel, &selection, denoisers, IM_ARRAYSIZE(denoisers))) {
			values.recurrentGI = selection == 1;
			signal.rayRegeneration = selection == 2;
			edited = true;
		}
		Util::HoverTip(T("menu.dx12.illumination.denoiser_tip", "Native filters this signal using surface motion and nearby samples. Recurrent builds each frame on the last cleaned one, which removes more grain. FSR uses its own history. Recurrent and FSR fall back to Native when unavailable."));
		if (selection == 0)
			edited |= nativeFilter(values.giNative, values.kGINative);
		if (selection == 2 && ImGui::TreeNode(T("menu.dx12.illumination.fsr_settings", "FSR Ray Regeneration settings"))) {
			auto& fsr = signal.fsr;
			const auto overrideValue = [&](const char* name, float& value, Util::Range range, float initial, const char* format) {
				ImGui::PushID(name);
				bool custom = value != fsr.kDefault;
				if (ImGui::Checkbox("##override", &custom)) {
					value = custom ? initial : fsr.kDefault;
					edited = true;
				}
				ImGui::SameLine();
				if (custom)
					edited |= slider(name, value, range, format);
				else
					ImGui::TextDisabled("%s", name);
				ImGui::PopID();
			};
			ImGui::TextWrapped("%s", T("menu.dx12.illumination.fsr_help", "Unchecked settings use the provider defaults. Enable an override to tune this signal."));
			overrideValue(T("menu.dx12.illumination.fsr_normal", "Cross-bilateral normal strength"), fsr.normalStrength, fsr.kNormal, 32.f, "%.2f");
			overrideValue(T("menu.dx12.illumination.fsr_stability", "Stability bias"), fsr.stabilityBias, fsr.kStability, 0.5f, "%.3f");
			overrideValue(T("menu.dx12.illumination.fsr_radiance", "Maximum radiance"), fsr.maxRadiance, fsr.kRadiance, 32.f, "%.2f");
			overrideValue(T("menu.dx12.illumination.fsr_clip", "Radiance clipping (standard deviations)"), fsr.radianceClip, fsr.kClip, 2.f, "%.2f");
			overrideValue(T("menu.dx12.illumination.fsr_relaxation", "Gaussian kernel relaxation"), fsr.kernelRelaxation, fsr.kRelaxation, 0.5f, "%.3f");
			overrideValue(T("menu.dx12.illumination.fsr_disocclusion", "Disocclusion threshold"), fsr.disocclusionThreshold, fsr.kDisocclusion, 0.01f, "%.4f");
			if (ImGui::Button(T("menu.dx12.illumination.fsr_reset", "Reset signal to FSR defaults"))) {
				fsr = {};
				edited = true;
			}
			ImGui::TreePop();
		}
		ImGui::PopID();
		return edited;
	};

	if (!Util::BeginPillTabBar("##IlluminationSignals"))
		return;
	bool changed = false;
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.direct", "Direct light (interiors)"))) {
		auto& direct = values.direct;
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_enabled", "Trace direct light"), &direct.enabled,
			T("menu.dx12.illumination.direct_enabled_tip", "Trace shadows from lamps and incoming sunlight in interiors. Shadow maps are not drawn there. Outdoor areas still use shadow maps."));
		ImGui::BeginDisabled(!direct.enabled);
		changed |= slider(T("menu.dx12.illumination.direct_samples", "Lamp rays per pixel"), direct.samples, direct.kSamples, "%.0f");
		Util::HoverTip(T("menu.dx12.illumination.direct_samples_tip", "More rays give steadier shadows where many lamps overlap, at a higher GPU cost."));
		changed |= slider(T("menu.dx12.illumination.direct_lamp_size", "Lamp size (game units)"), direct.lampSize, direct.kLampSize, "%.1f");
		Util::HoverTip(T("menu.dx12.illumination.direct_lamp_size_tip", "Larger lamps cast softer shadows. Lamps that define their own size ignore this."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_size_by_reach", "Size lamps by reach"), &direct.sizeByReach,
			T("menu.dx12.illumination.direct_size_by_reach_tip", "Lamps that light a small area, such as candles, get a smaller size and sharper shadows. Large fires get a bigger size and softer shadows."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_coloured", "Coloured shadows"), &direct.colouredShadows,
			T("menu.dx12.illumination.direct_coloured_tip", "Let glass and other see-through surfaces dim and tint the light of lamps and the sun. Stained windows colour the sunlight they let in."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_glow", "Glowing surfaces light the room"), &direct.glowLamps,
			T("menu.dx12.illumination.direct_glow_tip", "Bright windows, embers, lava and other glowing meshes cast light and soft shadows. A glowing surface is skipped where the game already placed a lamp beside it."));
		ImGui::BeginDisabled(!direct.glowLamps);
		changed |= slider(T("menu.dx12.illumination.direct_glow_strength", "Glowing surface strength"), direct.glowStrength, direct.kGlowStrength, "%.2f");
		ImGui::EndDisabled();
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_contact", "Contact shadows"), &direct.contactShadows,
			T("menu.dx12.illumination.direct_contact_tip", "Find the small shadows where objects touch, which a ray starts too far away to see. Applies to lamps and the sun."));
		ImGui::BeginDisabled(!direct.contactShadows);
		changed |= slider(T("menu.dx12.illumination.direct_contact_length", "Contact shadow length (game units)"), direct.contactLength, direct.kContactLength, "%.0f");
		ImGui::EndDisabled();
		changed |= slider(T("menu.dx12.illumination.direct_micro", "Surface detail shadows"), direct.microShadows, direct.kMicroShadows, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.direct_micro_tip", "Let bumps in a texture shade each other. Surfaces with a height map use Extended Materials for this, so its shadow setting must be on. PBR materials without one use their own micro shadow setting."));
		changed |= slider(T("menu.dx12.illumination.direct_sun_softness", "Sun softness (degrees)"), direct.sunSoftness, direct.kSunSoftness, "%.2f");
		changed |= slider(T("menu.dx12.illumination.direct_clearance", "Lamp fixture clearance (game units)"), direct.fixtureClearance, direct.kFixtureClearance, "%.0f");
		Util::HoverTip(T("menu.dx12.illumination.direct_clearance_tip", "The most of a lamp's own holder that may be ignored when it boxes the lamp in. Each lamp ignores only as much as it needs to shine, so open candles still shadow their own foot. Lower it if light passes through thin objects near lamps."));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_all_lamps", "All lamps cast shadows"), &direct.allLampsCastShadows,
			T("menu.dx12.illumination.direct_all_lamps_tip", "When off, only lamps set to cast shadows by the game or a mod do. Other lamps can then shine through walls."));
		ImGui::BeginDisabled(!values.TraceGI());
		changed |= slider(T("menu.dx12.illumination.direct_fill", "Game ambient light"), direct.authoredFill, direct.kAuthoredFill, "%.2f");
		Util::HoverTip(T("menu.dx12.illumination.direct_fill_tip", "How much of the game's own ambient light stays in interiors. At 0 a room is lit only by lamps, sunlight, glowing surfaces and their bounced light, so places no light reaches are black. Needs diffuse GI."));
		ImGui::EndDisabled();
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.direct_denoise", "Smooth shadows"), &direct.denoise,
			T("menu.dx12.illumination.direct_denoise_tip", "Combine frames and neighboring pixels to remove grain."));
		ImGui::BeginDisabled(!direct.denoise);
		changed |= denoiser(direct.recurrent);
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		ImGui::TextDisabled("%s", Scene().DirectLightingFailed() ? T("menu.dx12.illumination.direct_failed", "Tracing failed, so shadow maps are in use. See the log.") :
								  ReplacesShadowMaps()           ? T("menu.dx12.illumination.direct_active", "Shadow maps: not drawn here.") :
																   T("menu.dx12.illumination.direct_inactive", "Shadow maps: in use here."));
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.shadows", "Shadows"))) {
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.sun", "Trace dominant light"), &values.dominantLight);
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.stochastic", "Stochastic emitter sampling"), &values.stochasticShadows,
			T("menu.dx12.illumination.stochastic_tip", "Sample the area of each light each frame. Local and directional shadows share one reconstruction pass."));
		ImGui::BeginDisabled(!values.stochasticShadows);
		changed |= slider(T("menu.dx12.illumination.emitter", "Local emitter radius (game units)"), values.emitterRadius, values.kEmitterRadius, "%.2f");
		ImGui::BeginDisabled(!values.dominantLight);
		changed |= slider(T("menu.dx12.illumination.angular", "Dominant light angular radius (degrees)"), values.angularRadius, values.kAngularRadius, "%.2f");
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		changed |= sampling(values.shadowTrace);
		changed |= nativeFilter(values.shadowNative, values.kShadowNative, false);

		ImGui::SeparatorText(T("menu.dx12.illumination.shared", "Offscreen lighting"));
		ImGui::BeginDisabled(!(values.enableGI && values.offscreenGI) && !(values.enableReflections && values.offscreenReflections));
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.secondary_shadows", "Trace shadows at secondary hits"), &values.secondaryShadows,
			T("menu.dx12.illumination.secondary_shadows_tip", "Trace additional visibility rays to reduce light leaking through walls in offscreen GI and reflections."));
		ImGui::EndDisabled();
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.illumination.gi", "Global illumination"))) {
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.enable_gi", "Enable diffuse GI"), &values.enableGI);
		ImGui::BeginDisabled(!values.enableGI);
		changed |= slider(T("menu.dx12.illumination.gi_strength", "GI strength"), values.giStrength, values.kStrength, "%.2f");
		changed |= slider(T("menu.dx12.illumination.gi_distance", "GI distance (game units)"), values.giDistance, values.kDistance, "%.0f");
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.offscreen_gi", "Offscreen GI"), &values.offscreenGI,
			T("menu.dx12.illumination.offscreen_gi_tip", "Use each material's average color for indirect light when a surface has no recent screen sample."));
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!values.TraceGI());
		changed |= diffuseTrace(values.giTrace);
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
			changed |= nativeTrace("Occlusion", values.aoTrace, values.recurrentAO, values.aoNative);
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
			T("menu.dx12.illumination.offscreen_reflections_tip", "Use low-resolution diffuse textures for reflected surfaces with no recent screen sample."));
		changed |= nativeTrace("Reflections", values.reflectionTrace, values.recurrentReflections, values.reflectionNative);
		ImGui::BeginDisabled(values.recurrentReflections);
		changed |= Util::CheckboxTip(T("menu.dx12.illumination.edge_glow", "Soften isolated highlights into a glow"), &values.reflectionEdgeGlow,
			T("menu.dx12.illumination.edge_glow_tip", "Native filtering already limits isolated bright points. Enable glow to soften them further while retaining their color. Mirrors and water stay sharp."));
		ImGui::EndDisabled();
		changed |= ImGui::Checkbox(T("menu.dx12.illumination.water", "Trace water reflections"), &values.waterReflections);
		Util::HoverTip(T("menu.dx12.illumination.water_tip", "Water shares the sampling pattern and native filter with opaque reflections. It takes priority over the surface beneath it."));
		ImGui::BeginDisabled(!values.waterReflections);
		if (slider(T("menu.dx12.illumination.water_strength", "Water reflection strength"), values.waterReflectionStrength, values.kRoughness, "%.2f")) {
			values.waterReflectionStrength = Util::QuantizeFloat(values.waterReflectionStrength, values.kReflectionStep);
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
			const auto gloss = GetIlluminationSettings().MinimumReflectionGloss(budget.appliedPressure);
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
		return a_type == RE::BSShader::Type::Lighting ? "-NativeLLF-RTGI-Od" : kIlluminationCacheSuffix;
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
	FEATURE_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature*, const json&) -> json { return globals::features::dx12NativeScene().GetStatus(); });
	FEATURE_QUERY("illumination", "Current DXR sampling and native reconstruction settings for interior direct light, shadows, GI, reflections and AO, plus diffuse GI ray regeneration settings. recurrentGI, recurrentAO, recurrentReflections and direct.recurrent select the recurrent denoiser per signal.",
		[](const Feature*, const json&) -> json { return globals::features::dx12Control.GetIlluminationSettings(); });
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
	if (ExecutesRaytracedIllumination())
		stl::write_vfunc<0x7, RestoreWater>(RE::VTABLE_BSWaterShader[0]);
}

void DX12Control::DataLoaded()
{
	if (!IsActive())
		return;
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
	return ExecutesRaytracedIllumination() && GetIlluminationSettings().direct.enabled && globals::game::tes && globals::game::tes->interiorCell;
}

bool DX12Control::ReplacesShadowMaps() const
{
	return ExecutesRaytracedIllumination() && services && services->scene.ReplacesShadowMaps();
}

float DX12Control::AuthoredFill() const
{
	const auto values = GetIlluminationSettings();
	return values.TraceGI() && ReplacesShadowMaps() ? values.direct.authoredFill : 1.0f;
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
