#include "PhysicalSnow.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Globals.h"
#include "Utils/Form.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"

#include <cmath>

namespace
{
	using PrecipitationData = RE::BGSShaderParticleGeometryData;

	// Excludes snow-typed records below 60 (spores, stardust, ash) from falling snow.
	constexpr float kMinimumSnowGravityVelocity = 60.0F;

	bool SnowParticles(RE::TESWeather* weather)
	{
		const auto type = Util::GetPrecipitationSetting(weather, PrecipitationData::DataID::kParticleType);
		return type && type->i == static_cast<unsigned>(PrecipitationData::ParticleType::kSnow);
	}

	bool Snowy(RE::TESWeather* weather)
	{
		if (!weather)
			return false;
		const bool snowParticles = SnowParticles(weather);
		if (snowParticles) {
			const auto gravity = Util::GetPrecipitationSetting(weather, PrecipitationData::DataID::kGravityVelocity);
			if (gravity && gravity->f < kMinimumSnowGravityVelocity)
				return false;
		}
		return snowParticles || weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow);
	}

	PhysicalSnowWeather::Properties ScaleToWeather(const PhysicalSnowWeather::Properties& base, RE::TESWeather* weather)
	{
		if (!SnowParticles(weather))
			return base;
		const auto density = Util::GetPrecipitationSetting(weather, PrecipitationData::DataID::kParticleDensity);
		const auto gravity = Util::GetPrecipitationSetting(weather, PrecipitationData::DataID::kGravityVelocity);
		return PhysicalSnowWeather::ScaleToPrecipitation(base, density ? density->f : 0.0F, gravity ? gravity->f : 0.0F);
	}

	struct SnowTechnique
	{
		// SetupTechnique receives the render-pass ID, not the decoded EnvCubeSnow descriptor.
		static constexpr std::uint32_t kSnowRenderPass = 0x5C000069;
		static bool thunk(RE::BSShader* shader, std::uint32_t technique)
		{
			if (technique == kSnowRenderPass &&
				globals::features::physicalSnow.SuppressNativeSnow())
				return false;
			return func(shader, technique);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void PhysicalSnow::PostPostLoad()
{
	stl::write_vfunc<0x2, SnowTechnique>(RE::VTABLE_BSParticleShader[0]);
}

void PhysicalSnow::UpdateWeather()
{
	const auto* sky = globals::game::sky;
	currentWeather = sky ? sky->currentWeather : nullptr;
	previousWeather = sky ? sky->lastWeather : nullptr;
	weatherProgress = previousWeather ? Util::ClampFinite(sky->currentWeatherPct, 0.0F, 1.0F, 1.0F) : 1.0F;
	const auto previousScaled = ScaleToWeather(settings, previousWeather);
	const auto currentScaled = ScaleToWeather(settings, currentWeather);
	const bool previousSnowy = Snowy(previousWeather);
	const bool currentSnowy = Snowy(currentWeather);
	weatherSnowy = currentSnowy || (previousSnowy && weatherProgress < 1.0F);
	auto next = currentSnowy || !previousSnowy ? currentScaled : previousScaled;
	if (previousSnowy && currentSnowy)
		for (const auto& field : PhysicalSnowWeather::fields)
			next.*field.member = std::lerp(previousScaled.*field.member, currentScaled.*field.member, weatherProgress);
	next.emissionDensity = std::lerp(previousSnowy ? previousScaled.emissionDensity : 0.0F,
		currentSnowy ? currentScaled.emissionDensity : 0.0F, weatherProgress);
	const auto* scene = SceneSettingsManager::GetSingleton();
	for (const auto& field : PhysicalSnowWeather::fields) {
		if (!scene->FindAppliedBaseline({ GetShortName(), {}, field.key }))
			continue;
		next.*field.member = settings.*field.member;
		if (field.member == &PhysicalSnowWeather::Properties::emissionDensity)
			next.emissionDensity *= std::lerp(previousSnowy ? 1.0F : 0.0F, currentSnowy ? 1.0F : 0.0F, weatherProgress);
	}
	if (next != activeSettings) {
		emitterDirty = true;
		auto previous = activeSettings;
		previous.emissionDensity = next.emissionDensity;
		if (previous != next)
			configured = false;
		activeSettings = next;
	}
}

void PhysicalSnow::DrawWeatherSettings()
{
	const auto show = [&](RE::TESWeather* weather, const char* role) {
		if (!weather)
			return;
		ImGui::TextWrapped("%s: %s | %s", role, Util::GetFormFileKey(weather).c_str(), Snowy(weather) ? T("feature.physical_snow.weather_snowy", "Snow") : T("feature.physical_snow.weather_not_snowy", "No snow"));
	};
	show(currentWeather, T("feature.physical_snow.weather_incoming", "Incoming/current"));
	if (weatherProgress < 1.0F)
		show(previousWeather, T("feature.physical_snow.weather_outgoing", "Outgoing"));
	ImGui::Text(T("feature.physical_snow.weather_transition", "Transition: %.1f%% | Effective density: %.3f flakes/m3/s"), weatherProgress * 100.0F, activeSettings.emissionDensity);
	ImGui::TextWrapped(T("feature.physical_snow.native_snow_state", "Native snow technique: %s. Covers mod-provided precipitation; rain and untyped mesh effects are unchanged."), SuppressNativeSnow() ? T("feature.physical_snow.native_snow_suppressed", "suppressed") : T("feature.physical_snow.native_snow_kept", "not suppressed"));
}
