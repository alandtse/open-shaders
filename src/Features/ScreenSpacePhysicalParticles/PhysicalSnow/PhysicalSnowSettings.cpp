#include "../Utils/ParticleCapacity.h"
#include "../Utils/SettingsUI.h"
#include "Features/SnowTransport.h"
#include "PhysicalSnow.h"
#include "Utils/MathUtils.h"

namespace UI = ScreenSpacePhysicalParticles::SettingsUI;

void PhysicalSnow::DrawSettings()
{
	if (UI::Checkbox(T("feature.physical_snow.enabled", "Enable Physical Snow"), &settings.enabled)) {
		if (!settings.enabled) {
			suppressNativeSnow.store(false, std::memory_order_release);
			resetPending.store(true, std::memory_order_release);
		}
		emitterDirty = true;
	}
	Util::AddTooltip(T("feature.physical_snow.enabled_tooltip", "Replaces native snowfall with wind-driven particles for the current weather."));
	static int page{};
	const std::array pages{
		T("feature.physical_snow.page_snow", "Snow"),
		T("feature.physical_snow.page_accumulation", "Snow Accumulation"),
		T("feature.physical_snow.page_performance", "Performance"),
		UI::DeveloperPage(T("feature.physical_snow.page_diagnostics", "Diagnostics"))
	};
	UI::Pages("##SnowSettings", page, pages);
	if (page == 0) {
		static int defaultsPage{};
		const std::array defaultsPages{ T("feature.physical_snow.page_snowfall", "Snowfall"), T("feature.physical_snow.page_flight_physics", "Flight physics"), T("feature.physical_snow.page_appearance", "Appearance"), T("feature.physical_snow.page_contact_melting", "Contact & melting") };
		UI::Pages("##SnowDefaults", defaultsPage, defaultsPages);
		for (const auto& f : PhysicalSnowWeather::fields) {
			if (f.page != unsigned(defaultsPage) || f.member == &PhysicalSnowWeather::Properties::lifetime)
				continue;
			UI::SliderFloat(f.label(),
				&(settings.*f.member), f.minimum, f.maximum, f.format, ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(f.tooltip());
		}
	}
	if (page == 1) {
		auto& snow = settings.accumulation;
		const auto option = [](const char* label, bool& value, const char* description, const char* tooltip) {
			UI::Checkbox(label, &value);
			Util::AddTooltip(tooltip);
			const float indent = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x;
			ImGui::Indent(indent);
			ImGui::TextWrapped("%s", description);
			ImGui::Unindent(indent);
			ImGui::Spacing();
		};

		option(T("feature.physical_snow.snowbanks", "Wind-driven snowbanks"), snow.snowbanks,
			T("feature.physical_snow.snowbanks_help", "Wind piles snow against obstacles and in sheltered spots, changing the snow depth."),
			T("feature.physical_snow.snowbanks_tip", "Requires Wind and a raised snow blanket in Snow Deformation. Turning this off clears the wind-built banks."));
		UI::SliderFloat(T("feature.physical_snow.simulation_speed", "Simulation speed"), &snow.simulationSpeed,
			SnowTransport::Options::minSpeed, SnowTransport::Options::maxSpeed, "%.1fx", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_snow.simulation_speed_tip", "1x is normal. Higher speeds move existing snow faster and can increase GPU load. Snowfall and game time stay the same."));
		ImGui::TextWrapped("%s", T("feature.physical_snow.simulation_speed_help", "Speeds up wind-driven snowbank buildup and erosion wherever there is loose snow."));
		ImGui::Spacing();

		option(T("feature.physical_snow.ground_drift", "Blowing ground snow"), snow.groundDrift,
			T("feature.physical_snow.ground_drift_help", "Flakes and wisps skim across snowy ground. Snowbanks can still form with this off."),
			T("feature.physical_snow.ground_drift_tip", "Controls airborne flakes and wisps near your feet independently of the snowbank switch."));
		option(T("feature.physical_snow.spindrift", "Roof and rock spindrift"), snow.spindrift,
			T("feature.physical_snow.spindrift_help", "Gusts lift loose snow from exposed roofs, rocks and ledges."),
			T("feature.physical_snow.spindrift_tip", "Requires Snow Cover. Spindrift resumes when its snow map is available, even if blowing ground snow is off."));

		if (ImGui::Button(T("feature.physical_snow.restore_accumulation", "Restore accumulation defaults")))
			snow = {};
		Util::AddTooltip(T("feature.physical_snow.restore_accumulation_tip", "Resets only the options on this tab."));
		ImGui::TextWrapped("%s", T("feature.physical_snow.restore_accumulation_help", "Turns all three effects back on and restores normal simulation speed."));
	}
	if (page == 2) {
		if (ScreenSpacePhysicalParticles::DrawParticleCapacity(T("feature.physical_snow.maximum_airborne", "Maximum airborne snow (SSPP)"), settings.maximumParticles))
			configured = false;
		Util::AddTooltip(T("feature.physical_snow.maximum_airborne_tooltip", "Global airborne snow budget. Fade/melt storage is separate. Capacity applies to all weathers."));
		ScreenSpacePhysicalParticles::DrawParticleCapacity(T("feature.physical_snow.maximum_settled", "Maximum settled snow per surface"), settings.maximumSettledParticles);
		Util::AddTooltip(T("feature.physical_snow.maximum_settled_tooltip", "Limits each ground and water pool. Both pools together use at most 96 MiB at the highest setting. Excess landings fade immediately. Lowering the limit clears any pool above the new budget."));
		for (const auto& f : PhysicalSnowWeather::fields) {
			if (f.member != &PhysicalSnowWeather::Properties::lifetime)
				continue;
			UI::SliderFloat(f.label(), &(settings.*f.member), f.minimum, f.maximum, f.format, ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(f.tooltip());
		}
		emitterDirty |= UI::SliderFloat(T("feature.physical_snow.spawn_radius", "Spawn radius"), &settings.spawnRadiusMeters, 2.0F, 30.0F, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_snow.spawn_radius_tooltip", "Global radius around the camera. Births concentrate in front of the view and thin out behind it. Doubling it about quadruples emission at the same density. Roof captures reject covered births."));
		emitterDirty |= UI::SliderFloat(T("feature.physical_snow.spawn_height", "Spawn height"), &settings.spawnHeightMeters, 2.0F, 30.0F, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.physical_snow.spawn_height_tooltip", "Global spawn height above player position. Doubling it doubles emission at the same density."));
		ImGui::Text(T("feature.physical_snow.requested_emission", "Requested emission: %.0f flakes/s before budget and roof rejection"), SnowfallRate());
	}
	if (page == 3) {
		DrawWeatherSettings();
		const auto& runtime = ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton();
		for (const auto& info : runtime.FeatureInfos())
			if (info.id == ownerFeature)
				ImGui::Text(T("feature.physical_snow.airborne_count", "Airborne: %u | budget: %u"), info.liveParticles, info.maximumLiveParticles);
		for (const auto& info : runtime.RendererInfos())
			if (info.id == renderClass)
				ImGui::Text(T("feature.physical_snow.visible_count", "Visible airborne: %u"), info.visibleCount);
		ImGui::Text(T("feature.physical_snow.emitter_state", "Emitter: %s | density: %.3f flakes/m3/s"), emitter.Valid() ? T("feature.physical_snow.emitter_active", "active") : T("feature.physical_snow.emitter_inactive", "inactive"), activeSettings.emissionDensity);
		ImGui::Text(T("feature.physical_snow.terminal_storage", "Fade/melt storage: %.1f MiB"), terminalStorage ? terminalStorage->MemoryMiB() : 0.0F);
	}
}

void PhysicalSnow::LoadSettings(json& object)
{
	const auto previousCapacity = settings.maximumParticles;
	Settings next = settings;
	try {
		PhysicalSnowWeather::LoadProperties(next, object);
		next.accumulation = SnowTransport::Options::Load(object.value("SnowAccumulation", json::object()));
		next.enabled = object.value("Enabled", settings.enabled);
		next.maximumParticles = std::bit_ceil(std::clamp(object.value("MaximumParticles", settings.maximumParticles),
			ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMinimumCapacity, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity));
		next.maximumSettledParticles = std::bit_ceil(std::clamp(object.value("MaximumSettledParticles", settings.maximumSettledParticles),
			ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMinimumCapacity, ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity));
		const auto dimension = [&](const char* key, float fallback) {
			const float value = object.value(key, fallback);
			return Util::ClampFinite(value, 2.0F, 30.0F, fallback);
		};
		next.spawnRadiusMeters = dimension("SpawnRadiusMeters", settings.spawnRadiusMeters);
		next.spawnHeightMeters = dimension("SpawnHeightMeters", settings.spawnHeightMeters);
		settings = next;
	} catch (const std::exception& error) {
		logger::warn("[PhysicalSnow] Invalid saved settings: {}", error.what());
	}
	if (settings.maximumParticles != previousCapacity)
		configured = false;
	emitterDirty = true;
}

void PhysicalSnow::SaveSettings(json& object)
{
	object = { { "Enabled", settings.enabled }, { "SnowAccumulation", settings.accumulation.Save() }, { "MaximumParticles", settings.maximumParticles },
		{ "MaximumSettledParticles", settings.maximumSettledParticles },
		{ "SpawnRadiusMeters", settings.spawnRadiusMeters }, { "SpawnHeightMeters", settings.spawnHeightMeters } };
	for (const auto& f : PhysicalSnowWeather::fields) object[f.key] = settings.*f.member;
}

void PhysicalSnow::RestoreDefaultSettings()
{
	settings = {};
	configured = false;
	emitterDirty = true;
	resetPending.store(true, std::memory_order_release);
}
