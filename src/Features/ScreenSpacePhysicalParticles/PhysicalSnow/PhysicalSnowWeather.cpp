#include "PhysicalSnow.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Globals.h"
#include "Utils/FileSystem.h"
#include "Utils/Form.h"
#include "Utils/MathUtils.h"

#include <cctype>
#include <fstream>
#include <optional>

namespace
{
	using PrecipitationData = RE::BGSShaderParticleGeometryData;

	// Excludes snow-typed records below 60 (spores, stardust, ash) from falling snow.
	constexpr float kMinimumSnowGravityVelocity = 60.0F;

	std::optional<PrecipitationData::SETTING_VALUE> Precipitation(RE::TESWeather* weather, PrecipitationData::DataID id)
	{
		auto* precipitation = weather ? weather->precipitationData : nullptr;
		if (!precipitation)
			return std::nullopt;
		const auto count = globals::game::isVR ? precipitation->GetVRRuntimeData().data.size() : precipitation->GetRuntimeData().data.size();
		if (count <= static_cast<unsigned>(id))
			return std::nullopt;
		return precipitation->GetSettingValue(id);
	}

	bool SnowParticles(RE::TESWeather* weather)
	{
		const auto type = Precipitation(weather, PrecipitationData::DataID::kParticleType);
		return type && type->i == static_cast<unsigned>(PrecipitationData::ParticleType::kSnow);
	}

	bool Snowy(RE::TESWeather* weather)
	{
		if (!weather)
			return false;
		const bool snowParticles = SnowParticles(weather);
		if (snowParticles) {
			const auto gravity = Precipitation(weather, PrecipitationData::DataID::kGravityVelocity);
			if (gravity && gravity->f < kMinimumSnowGravityVelocity)
				return false;
		}
		return snowParticles || weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow);
	}

	PhysicalSnowWeather::Properties ScaleToWeather(const PhysicalSnowWeather::Properties& base, RE::TESWeather* weather)
	{
		if (!SnowParticles(weather))
			return base;
		const auto density = Precipitation(weather, PrecipitationData::DataID::kParticleDensity);
		const auto gravity = Precipitation(weather, PrecipitationData::DataID::kGravityVelocity);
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

void PhysicalSnow::DataLoaded()
{
	LoadWeatherProfiles();
}

void PhysicalSnow::LoadWeatherProfiles()
{
	weatherProfiles.clear();
	const auto directory = Util::PathHelpers::GetCommunityShaderPath() / "Configs" / "PhysicalSnow";
	try {
		std::vector<std::filesystem::path> files;
		if (std::filesystem::is_directory(directory))
			for (const auto& entry : std::filesystem::directory_iterator(directory))
				if (entry.is_regular_file() && entry.path().extension() == ".json")
					files.push_back(entry.path());
		std::sort(files.begin(), files.end());
		for (const auto& file : files) {
			try {
				std::ifstream stream(file);
				const auto document = json::parse(stream);
				const auto& entries = document.at("Weathers");
				if (!entries.is_array())
					throw std::invalid_argument("Weathers must be an array");
				for (std::size_t index = 0; index < entries.size(); ++index) {
					try {
						const auto& entry = entries[index];
						const auto plugin = entry.at("Plugin").get<std::string>();
						if (plugin.empty())
							throw std::invalid_argument("Plugin is empty");
						const auto& form = entry.at("FormID");
						std::string hex = form.is_string() ? form.get<std::string>() : std::format("{:X}", form.get<std::uint32_t>());
						if (hex.starts_with("0x") || hex.starts_with("0X"))
							hex.erase(0, 2);
						if (hex.empty() || hex.size() > 6 || !std::all_of(hex.begin(), hex.end(), [](unsigned char c) { return std::isxdigit(c); }))
							throw std::invalid_argument("FormID must be a plugin-local hexadecimal ID (not a load-order ID)");
						const auto id = Util::SpidToFormId("0x" + hex + "~" + plugin);
						if (!id || !RE::TESForm::LookupByID<RE::TESWeather>(id))
							throw std::invalid_argument("Weather not found");
						const auto overrides = PhysicalSnowWeather::Parse(entry.at("Settings"));
						auto& profile = weatherProfiles[id];
						for (std::size_t field = 0; field < overrides.values.size(); ++field)
							if (overrides.values[field])
								profile.overrides.values[field] = overrides.values[field];
					} catch (const std::exception& error) {
						logger::warn("[PhysicalSnow] {} entry {} ignored: {}", file.filename().string(), index, error.what());
					}
				}
			} catch (const std::exception& error) {
				logger::warn("[PhysicalSnow] {} ignored: {}", file.filename().string(), error.what());
			}
		}
	} catch (const std::exception& error) {
		logger::warn("[PhysicalSnow] Cannot scan {}: {}", directory.string(), error.what());
	}
	logger::info("[PhysicalSnow] Loaded {} weather profiles from {}", weatherProfiles.size(), directory.string());
	configured = false;
}

void PhysicalSnow::UpdateWeather()
{
	const auto* sky = globals::game::sky;
	currentWeather = sky ? sky->currentWeather : nullptr;
	previousWeather = sky ? sky->lastWeather : nullptr;
	weatherProgress = previousWeather ? Util::ClampFinite(sky->currentWeatherPct, 0.0F, 1.0F, 1.0F) : 1.0F;
	const auto resolve = [&](RE::TESWeather* endpoint) {
		const auto found = endpoint ? weatherProfiles.find(endpoint->GetFormID()) : weatherProfiles.end();
		const auto scaled = ScaleToWeather(settings, endpoint);
		return found != weatherProfiles.end() ? found->second.overrides.Resolve(scaled) : PhysicalSnowWeather::Overrides{}.Resolve(scaled);
	};
	PhysicalSnowWeather::Overrides sceneOverrides;
	const auto* scene = SceneSettingsManager::GetSingleton();
	for (std::size_t i = 0; i < PhysicalSnowWeather::fields.size(); ++i) {
		const auto& field = PhysicalSnowWeather::fields[i];
		if (scene->FindAppliedBaseline({ GetShortName(), {}, field.key }))
			sceneOverrides.values[i] = settings.*field.member;
	}
	const bool previousSnowy = Snowy(previousWeather);
	const bool currentSnowy = Snowy(currentWeather);
	weatherSnowy = currentSnowy || (previousSnowy && weatherProgress < 1.0F);
	const auto next = PhysicalSnowWeather::Blend(resolve(previousWeather), previousSnowy,
		resolve(currentWeather), currentSnowy, weatherProgress, sceneOverrides);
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
