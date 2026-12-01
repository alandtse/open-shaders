#pragma once

#include "Form.h"
#include "RainMath.h"

#include <array>

#include <RE/B/BGSShaderParticleGeometryData.h>
#include <RE/B/BSParticleShaderProperty.h>
#include <RE/B/BSParticleShaderRainEmitter.h>
#include <RE/T/TESWeather.h>

namespace Util::Rain
{
	struct WeatherRain
	{
		DetectedRain rain;
		const RE::BSParticleShaderRainEmitter* liveEmitter = nullptr;
		std::int8_t fadeIn = 0;
		std::int8_t fadeOut = 0;
	};

	inline WeatherNameHints GetWeatherNameHints(const RE::TESWeather& weather)
	{
		struct CachedName
		{
			const RE::TESWeather* weather = nullptr;
			RE::FormID id = 0;
			WeatherNameHints hints;
		};
		// Repeated frame updates can reuse EditorIDs without locking the form map.
		static thread_local std::array<CachedName, 4> names{};
		static thread_local std::size_t next = 0;
		const auto id = weather.GetFormID();
		for (const auto& cached : names) {
			if (cached.weather == &weather && cached.id == id)
				return cached.hints;
		}
		const auto hints = WeatherHints(Util::GetFormEditorID(&weather));
		names[next] = { &weather, id, hints };
		next = (next + 1) % names.size();
		return hints;
	}

	inline WeatherRain ReadWeatherRain(RE::TESWeather* weather, RE::BSGeometry* geometry, float liveDensity, bool isVR)
	{
		WeatherRain result;
		RainObservation observation;
		const auto* property = geometry ?
		                           netimmerse_cast<RE::BSParticleShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get()) :
		                           nullptr;
		if (const auto* emitter = property ? property->particleEmitter : nullptr) {
			using Emitter = RE::BSParticleShaderEmitter::EMITTER_TYPE;
			const auto type = emitter->emitterType.get();
			if (type == Emitter::kRain) {
				observation.live = PrecipitationKind::Rain;
				observation.liveDensity = liveDensity;
				result.liveEmitter = static_cast<const RE::BSParticleShaderRainEmitter*>(emitter);
			} else if (type == Emitter::kSnow) {
				observation.live = PrecipitationKind::Other;
			}
		}

		if (weather) {
			using Flag = RE::TESWeather::WeatherDataFlag;
			result.fadeIn = weather->data.precipitationBeginFadeIn;
			result.fadeOut = weather->data.precipitationEndFadeOut;
			observation.rainFlag = weather->data.flags.any(Flag::kRainy);
			observation.snowFlag = weather->data.flags.any(Flag::kSnow);
			if (auto* particles = weather->precipitationData) {
				using Particle = RE::BGSShaderParticleGeometryData;
				using Field = Particle::DataID;
				const auto count = isVR ? particles->GetVRRuntimeData().data.size() : particles->GetRuntimeData().data.size();
				observation.hasParticleData = count > 0;
				if (count > static_cast<std::uint32_t>(Field::kParticleType)) {
					const auto type = particles->GetSettingValue(Field::kParticleType).i;
					observation.authored = type == static_cast<std::uint32_t>(Particle::ParticleType::kRain) ?
					                           PrecipitationKind::Rain :
					                           PrecipitationKind::Other;
				}
				// Skyrim also uses the rain particle type for upward-blowing debris.
				if (count > static_cast<std::uint32_t>(Field::kGravityVelocity) &&
					particles->GetSettingValue(Field::kGravityVelocity).f < 0.0f)
					observation.authored = PrecipitationKind::Other;
				if (count > static_cast<std::uint32_t>(Field::kParticleDensity))
					observation.authoredDensity = particles->GetSettingValue(Field::kParticleDensity).f;
			}
			if (observation.live != PrecipitationKind::Other && observation.authored != PrecipitationKind::Other &&
				(observation.live == PrecipitationKind::Rain || observation.hasParticleData)) {
				const auto start = static_cast<std::uint8_t>(weather->data.thunderLightningBeginFadeIn);
				const auto end = static_cast<std::uint8_t>(weather->data.thunderLightningEndFadeOut);
				const auto frequency = static_cast<std::uint8_t>(weather->data.thunderLightningFrequency);
				observation.thunder = HasThunderTiming(start, end, frequency) ||
				                      std::ranges::any_of(weather->sounds, [](const auto* sound) {
										  return sound && sound->type.get() == RE::TESWeather::SoundType::kThunder;
									  });
				observation.name = GetWeatherNameHints(*weather);
			}
		}
		result.rain = DetectWeather(observation);
		return result;
	}
}
