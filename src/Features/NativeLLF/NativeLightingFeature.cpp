#include "NativeLightingFeature.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Globals.h"
#include "NativeLLF.h"
#include "NativeLightRenderer.h"
#include "Utils/ClusteredLightGeometry.h"
#include "Utils/DevBenchUx.h"
#include "Utils/MathUtils.h"

#include <algorithm>

namespace ParticleLighting
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		ParticleLighting::Settings,
		EnableParticleLights,
		EnableParticleLightsCulling,
		EnableParticleLightsDetection,
		EnableParticleLightsOptimization,
		ParticleLightsSaturation,
		ParticleBrightness,
		ParticleRadius,
		BillboardBrightness,
		BillboardRadius,
		ParticleClusterThreshold,
		MaxParticlesPerEmitter,
		MaxParticleDistance)
}

namespace Util
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		PlacedLightSettings,
		JsonPlacedLightIntensity,
		JsonPlacedLightsInteriorsOnly,
		JsonPlacedLightsPortalStrictOnly)
}

namespace NativeLLF
{
	std::vector<std::pair<std::string_view, std::string_view>> LightingFeature::GetShaderDefineOptions()
	{
		return { { "NATIVE_LLF", "1" } };
	}

	void LightingFeature::LoadSettings(json& input)
	{
		particleSettings = input.value("ParticleLights", ParticleLighting::Settings{});
		placedSettings = input.value("PlacedLights", Util::PlacedLightSettings{});
		sunLitHair = input.value("SunLitHair", true);
		hasNativeSettings = input.contains("ParticleLights") || input.contains("PlacedLights") || input.contains("SunLitHair");
		loaded = globals::features::dx12Control.UsesNativeLLF();
		if (loaded)
			ApplySettings();
	}

	void LightingFeature::SaveSettings(json& output)
	{
		if (!loaded && !hasNativeSettings) {
			output = json::object();
			return;
		}
		output = { { "ParticleLights", particleSettings }, { "PlacedLights", placedSettings }, { "SunLitHair", sunLitHair } };
	}

	void LightingFeature::RestoreDefaultSettings()
	{
		json defaults = json::object();
		LoadSettings(defaults);
	}

	void LightingFeature::ImportLegacySettings(const ParticleLighting::Settings& particles,
		const Util::PlacedLightSettings& placed, bool directionalHair)
	{
		if (!loaded || hasNativeSettings)
			return;
		particleSettings = particles;
		placedSettings = placed;
		sunLitHair = directionalHair;
		hasNativeSettings = true;
		ApplySettings();
	}

	void LightingFeature::ApplySettings()
	{
		ParticleLighting::Sanitize(particleSettings);
		Util::SanitizePlacedLightSettings(placedSettings);
		Get().ConfigureInputs(particleSettings, placedSettings);
		GetRenderer().ConfigureDirectionalHair(sunLitHair);
	}

	void LightingFeature::DrawSettings()
	{
		bool changed = ImGui::Checkbox(T("feature.light_limit_fix.enable_particle_lights", "Enable Particle Lights"), &particleSettings.EnableParticleLights);
		changed |= ImGui::Checkbox(T("feature.light_limit_fix.enable_particle_culling", "Enable Culling"), &particleSettings.EnableParticleLightsCulling);
		changed |= ImGui::Checkbox(T("feature.light_limit_fix.enable_particle_detection", "Enable Detection"), &particleSettings.EnableParticleLightsDetection);
		changed |= ImGui::Checkbox(T("feature.light_limit_fix.enable_particle_optimization", "Enable Optimization"), &particleSettings.EnableParticleLightsOptimization);
		changed |= ImGui::Checkbox(T("feature.light_limit_fix.sun_lit_hair", "Sun-Lit Hair"), &sunLitHair);
		if (changed) {
			hasNativeSettings = true;
			ApplySettings();
		}
	}

	void LightingFeature::PostPostLoad()
	{
		InstallEngineLightHooks();
		GetRenderer().InstallHooks();
	}

	void LightingFeature::DataLoaded()
	{
		ClusteredLighting::UnlockMagicLightLimit();
	}

	void LightingFeature::SetupResources()
	{
		GetRenderer().SetupResources();
	}

	bool LightingFeature::WantsPreShadowMapsHook() const
	{
		return globals::features::dx12Control.UsesNativeLLF();
	}

	void LightingFeature::PreShadowMaps()
	{
		// The engine-owned observation hook feeds the native executor even
		// before DX11 requests the light buffer or a shadow consumer runs.
		if (auto* graphics = globals::game::graphicsState)
			Get().ObserveFrame(graphics->GetFrameCount());
		GetRenderer().PrepareClusters();
		if (auto* graphics = globals::game::graphicsState)
			globals::features::dx12NativeScene.RequestNativeShadows(graphics->GetFrameCount());
		globals::features::dx12NativeScene.PrepareFogVisibility();
	}

	void LightingFeature::Prepass()
	{
		GetRenderer().Prepass();
	}

	void LightingFeature::Reset()
	{
		Get().AdvanceParticleInput();
		GetRenderer().Reset();
	}

	void LightingFeature::OnSceneTransitionReset(bool opening)
	{
		if (opening)
			Get().Reset();
	}

	void LightingFeature::RegisterUxActions()
	{
		FEATURE_RENDER_QUERY("inventory",
			"Returns the current native light inventory counts and frame. Params: none.",
			([](const Feature*, const json&) {
				const auto snapshot = Get().GetLatest();
				if (!snapshot)
					return json::object();
				return json{
					{ "frame", snapshot->frame },
					{ "input", snapshot->inputCount },
					{ "lights", snapshot->sources.size() },
					{ "prepared", snapshot->preparedCount },
					{ "particles", snapshot->particleCount },
					{ "unified", snapshot->unifiedCount },
					{ "excluded", snapshot->excludedCount },
					{ "groupingPublications", snapshot->groupingPublications },
					{ "backgroundGroupingPublications", snapshot->backgroundGroupingPublications },
					{ "revision", snapshot->revision }, { "rasterRevision", snapshot->rasterRevision },
					{ "reusedInputs", snapshot->reusedInputs }, { "changedInputs", snapshot->changedInputs }
				};
			}));
	}
}
