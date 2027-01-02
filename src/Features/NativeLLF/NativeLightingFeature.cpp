#include "NativeLightingFeature.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Globals.h"
#include "NativeLLF.h"
#include "NativeLightRenderer.h"
#include "Utils/ClusteredLightGeometry.h"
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

namespace LightAttach
{
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		Settings,
		SkipRedundantLightAttach,
		LightAttachRefreshFrames)
}

namespace NativeLLF
{
	void LightingFeature::LoadSettings(json& input)
	{
		particleSettings = input.value("ParticleLights", ParticleLighting::Settings{});
		placedSettings = input.value("PlacedLights", Util::PlacedLightSettings{});
		attachSettings = input.value("LightUpdates", LightAttach::Settings{});
		ApplySettings();
	}

	void LightingFeature::SaveSettings(json& output, const LightingFeature* instance)
	{
		output = { { "ParticleLights", instance ? instance->particleSettings : ParticleLighting::Settings{} },
			{ "PlacedLights", instance ? instance->placedSettings : Util::PlacedLightSettings{} },
			{ "LightUpdates", instance ? instance->attachSettings : LightAttach::Settings{} } };
	}

	void LightingFeature::DrawSettings()
	{
		LightAttach::DrawSettings(attachSettings);
	}

	void LightingFeature::EnforceFixedSettings()
	{
		particleSettings.EnableParticleLights = true;
		particleSettings.EnableParticleLightsCulling = true;
		particleSettings.EnableParticleLightsDetection = true;
		particleSettings.EnableParticleLightsOptimization = true;
	}

	void LightingFeature::ApplySettings()
	{
		EnforceFixedSettings();
		ParticleLighting::Sanitize(particleSettings);
		Util::SanitizePlacedLightSettings(placedSettings);
		LightAttach::Sanitize(attachSettings);
		Get().ConfigureInputs(particleSettings, placedSettings);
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

	void LightingFeature::PreShadowMaps()
	{
		if (auto* graphics = globals::game::graphicsState)
			Get().ObserveFrame(graphics->GetFrameCount());
		GetRenderer().PrepareClusters();
	}

	void LightingFeature::Prepass()
	{
		GetRenderer().Prepass();
	}

	void LightingFeature::Reset()
	{
		Get().AdvanceParticleInput();
		if (!globals::features::dx12NativeScene().AllowsNativeSceneWork())
			Get().InvalidateInventory();
		GetRenderer().Reset();
	}

	void LightingFeature::OnSceneTransitionReset(bool opening)
	{
		if (opening) {
			Get().Reset();
			LightAttach::ResetTracking();
		}
	}

}
