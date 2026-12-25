#include "Wind.h"

#include <algorithm>
#include <cmath>

#include "Features/RealRain.h"
#include "Features/Wind/WindStorm.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/WeatherStorm.h"

namespace
{
	// Rain and snow weather shares of the sky, blended across a weather change by how far it has progressed.
	void GetWeatherPrecipitation(const RE::Sky* a_sky, float& o_rain, float& o_snow)
	{
		o_rain = o_snow = 0.0f;
		// Interiors keep the last exterior weather, so only a full sky counts.
		if (!a_sky || a_sky->mode.get() != RE::Sky::Mode::kFull)
			return;
		using Flag = RE::TESWeather::WeatherDataFlag;
		const auto share = [](const RE::TESWeather* a_weather, Flag a_flag) {
			return a_weather && a_weather->data.flags.any(a_flag) ? 1.0f : 0.0f;
		};
		const auto* current = a_sky->currentWeather;
		const auto* previous = a_sky->lastWeather;
		const auto blend = [&](Flag a_flag) {
			const float now = share(current, a_flag);
			return previous ? Util::WeatherStorm::Blend(share(previous, a_flag), now, a_sky->currentWeatherPct) : now;
		};
		o_rain = blend(Flag::kRainy);
		o_snow = blend(Flag::kSnow);
	}
}

void Wind::UpdateStormShift()
{
	WindShift::Tuning tuning;
	windShiftActive = settings.enableStormWindShifts && !runtimeState.treeWindTest.enabled &&
	                  runtimeState.windFieldUseRealDirection && ShouldUseRealWindSpeed();
	tuning.enabled = windShiftActive;
	tuning.turbulence = settings.stormWindShiftTurbulence;
	tuning.turnChance = settings.stormWindShiftTurnChance;
	tuning.maxAngle = settings.stormWindShiftMaxAngle;
	tuning.snapMix = settings.stormWindShiftSnapMix;
	tuning.lulls = settings.stormWindShiftLulls;

	const auto* sky = globals::game::sky;
	GetWeatherPrecipitation(sky, windRain, windSnow);
	windWeatherSpeed = sky && std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.0f, 1.0f) : 0.0f;

	const double seconds = globals::state ? static_cast<double>(globals::state->timer) : 0.0;
	windShiftRaw = WindShift::ShiftAt(seconds, { windStorminess, windRain, windSnow, windWeatherSpeed }, tuning);
	WindShift::Smooth(windShiftSmoothed, windShiftRaw, seconds, settings.stormWindShiftFoliageLag);
}

void Wind::ApplyStormShift(WindField::Field& a_field) const
{
	WindField::SetFieldFlowOffset(a_field, windShiftSmoothed.angle);
	a_field.speed = WindShift::ApplySpeedScale(a_field.speed, windShiftSmoothed.speedScale);
}

Wind::PrecipitationWind Wind::GetPrecipitationWind() const noexcept
{
	std::shared_lock lock(publishedWindMutex);
	return publishedWindState.precipitation;
}

std::function<void()> Wind::BeginPrecipitationPass(const RE::BSRenderPass* a_pass)
{
	if (!loaded || !a_pass || !a_pass->shader || !a_pass->shaderProperty ||
		a_pass->shader->shaderType.get() != RE::BSShader::Type::Particle)
		return nullptr;
	auto* state = globals::state;
	if (!state)
		return nullptr;
	const auto wind = GetPrecipitationWind();
	const bool active = wind.gustPush || wind.shifts;
	auto& drift = runtimeState.precipitationDrift;
	if (!active && !drift.hasOffset)
		return nullptr;
	const auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(a_pass->shaderProperty);
	auto* candidate = property ? property->particleEmitter : nullptr;
	if (!candidate)
		return nullptr;

	// Only the engine's snow and rain emitter classes, both derived from BSParticleShaderCubeEmitter, whose layout is read here.
	static const std::uintptr_t snowVtable = RE::VTABLE_BSParticleShaderSnowEmitter[0].address();
	static const std::uintptr_t rainVtable = RE::VTABLE_BSParticleShaderRainEmitter[0].address();
	const auto vtable = *reinterpret_cast<const std::uintptr_t*>(candidate);
	const auto emitterType = candidate->emitterType.get();
	const bool isSnow = vtable == snowVtable && emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kSnow;
	const bool isRain = vtable == rainVtable && emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain;
	if (!isSnow && !isRain)
		return nullptr;

	auto* cube = static_cast<RE::BSParticleShaderCubeEmitter*>(candidate);
	const int type = isRain ? 1 : 0;
	if (isRain && globals::shaderCache->IsEnabled() && globals::features::realRain.loaded && globals::features::realRain.GetCommonBufferData().Enable) {
		drift.lastTime[type] = -1.0;
		drift.extra[type][0] = drift.extra[type][1] = 0.0;
		drift.step[type][0] = drift.step[type][1] = 0.0;
		return nullptr;
	}
	const double cubeSize = std::max(static_cast<double>(cube->cubeSize), 1.0);
	// One step per frame and emitter type.
	if (state->frameCount != drift.lastFrame[type]) {
		drift.lastFrame[type] = state->frameCount;
		const double now = static_cast<double>(state->timer);
		const double dt = drift.lastTime[type] < 0.0 ? 0.0 : std::clamp(now - drift.lastTime[type], 0.0, 0.1);
		drift.lastTime[type] = now;
		// The engine's own horizontal wind for this emitter turned by the shift and scaled by its speed, minus the engine's wind.
		double vx = 0.0, vy = 0.0;
		if (wind.shifts) {
			const double wx = cube->windVelocity.x, wy = cube->windVelocity.y;
			const double cosine = std::cos(wind.shiftAngle), sine = std::sin(wind.shiftAngle);
			const double scale = wind.shiftSpeedScale;
			vx = (wx * cosine - wy * sine) * scale - wx;
			vy = (wx * sine + wy * cosine) * scale - wy;
		}
		const double gate = WindShift::PrecipitationGate(wind.weatherSpeed, isRain);
		const double push = WindShift::PrecipitationGustSpeed(wind.precipitationGust, gate, wind.cameraGust);
		vx += wind.shiftDirection.x * push;
		vy += wind.shiftDirection.y * push;
		if (!std::isfinite(vx) || !std::isfinite(vy) || !active) {
			vx = vy = 0.0;
		} else {
			drift.hasOffset = true;
		}
		drift.step[type][0] = vx * dt;
		drift.step[type][1] = vy * dt;
		// Kept unwrapped: the outgoing and incoming weather's emitters of one type can differ in cube size, so each draw wraps its own.
		drift.extra[type][0] += drift.step[type][0];
		drift.extra[type][1] += drift.step[type][1];
	}

	const RE::NiPoint3 savedComposite = cube->compositeOffsetVector;
	const RE::NiPoint3 savedFrameVelocity = cube->frameVelocityVector;
	cube->compositeOffsetVector.x += WindShift::WrapEmitterOffset(drift.extra[type][0], savedComposite.x, cubeSize);
	cube->compositeOffsetVector.y += WindShift::WrapEmitterOffset(drift.extra[type][1], savedComposite.y, cubeSize);
	cube->frameVelocityVector.x += static_cast<float>(drift.step[type][0]);
	cube->frameVelocityVector.y += static_cast<float>(drift.step[type][1]);
	return [cube, savedComposite, savedFrameVelocity]() {
		cube->compositeOffsetVector = savedComposite;
		cube->frameVelocityVector = savedFrameVelocity;
	};
}
