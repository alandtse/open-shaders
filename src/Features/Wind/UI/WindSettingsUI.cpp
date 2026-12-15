#include "../Wind.h"

#include <format>

#include "Features/Wind/Trees/TreeWindPatcher.h"
#include "Features/Wind/Trees/TreeWindSettings.h"
#include "Features/Wind/WindMath.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu/Fonts.h"
#include "State.h"
#include "Utils/Format.h"
#include "Utils/UI.h"
#include "imgui_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <random>
#include <string_view>

#define I18N_KEY_PREFIX "feature.wind."

using namespace WindSettingsLimits;

namespace
{
	constexpr uint32_t kGrassWindSpringTextureCount = 4;
	constexpr uint32_t kGrassWindSpringBytesPerPixel = 8;
	constexpr double kBytesPerMiB = 1024.0 * 1024.0;
	constexpr float kDebugWindSpawnRadius = 1000.0f;
	constexpr float kWorstCaseInnerRadius = 2000.0f;
	constexpr float kWorstCaseOuterRadius = 24000.0f;
	constexpr float kWorstCaseSourceDistance = 12000.0f;
	constexpr float kWorstCaseWaveHalfWidth = 600.0f;
	constexpr float kWorstCasePropagationSpeed = 1200.0f;
	constexpr float kWorstCaseDecayTime = 3.0f;
	constexpr float kWorstCaseConeCosine = 0.85f;
	constexpr float kGoldenAngleRadians = 2.39996323f;
	bool TreeMeshSlider(const char* a_label, const char* a_id, float& a_value,
		TreeWindSettings::Range a_range, const char* a_format, float a_trailingWidth = 0.0f)
	{
		const float labelWidth = ImGui::CalcTextSize(a_label).x;
		const float minimumSliderWidth = ThemeManager::Constants::Em(ThemeManager::Constants::WIND_MESH_MIN_CONTROL_WIDTH_EM);
		if (labelWidth + ImGui::GetStyle().ItemInnerSpacing.x + minimumSliderWidth + a_trailingWidth <= ImGui::GetContentRegionAvail().x) {
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(a_label);
			ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		} else {
			ImGui::TextWrapped("%s", a_label);
		}
		ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - a_trailingWidth));
		return ImGui::SliderFloat(a_id, &a_value, a_range.minimum, a_range.maximum, a_format,
			ImGuiSliderFlags_AlwaysClamp);
	}
}

void Wind::DrawWindFieldSettings()
{
	ImGui::Checkbox(T(TKEY("visualize_wind_field"), "Visualize Wind Field"), &runtimeState.visualizeWindField);
	ImGui::TextWrapped("%s", T(TKEY("visualize_wind_field_tooltip"),
								 "Colors visible world geometry by GPU-sampled ambient gust pressure."));
	ImGui::Checkbox(T(TKEY("wind_field_use_real_speed"), "Wind Debug: Use Real Wind Speed"), &runtimeState.windFieldUseRealSpeed);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("wind_field_use_real_speed_tooltip"),
			"Use the current weather wind magnitude for air velocity and the base gust-front travel rate; otherwise use the override below."));
	}
	if (ImGui::SliderFloat(T(TKEY("wind_field_override_speed"), "Wind Debug: Override Speed"), &runtimeState.windFieldOverrideSpeed,
			0.0f, 2.0f, "%.3f"))
		runtimeState.windFieldUseRealSpeed = false;
	if (runtimeState.treeWindTest.enabled) {
		ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "%s",
			T(TKEY("tree_wind_test_active_notice"), "Tree Meshes runtime test conditions currently override wind speed and gust tuning."));
	}
	if (ImGui::Checkbox(T(TKEY("wind_field_use_real_direction"), "Wind Debug: Use Real Wind Direction"),
			&runtimeState.windFieldUseRealDirection) &&
		!runtimeState.windFieldUseRealDirection) {
		const float currentDirectionDegrees = DirectX::XMConvertToDegrees(
			std::atan2(-windFieldCurrent.crosswind.x, windFieldCurrent.crosswind.y));
		runtimeState.windFieldPendingDirectionDegrees = currentDirectionDegrees;
		runtimeState.windFieldAppliedDirectionDegrees = currentDirectionDegrees;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("wind_field_use_real_direction_tooltip"),
			"Use the current weather wind direction. Disable this to stage and apply a manual field direction."));
	}
	ImGui::SliderFloat(T(TKEY("wind_field_target_direction"), "Target Direction"),
		&runtimeState.windFieldPendingDirectionDegrees, -180.0f, 180.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
	if (Util::Button(T(TKEY("wind_field_apply_direction"), "Apply Direction"))) {
		runtimeState.windFieldAppliedDirectionDegrees = runtimeState.windFieldPendingDirectionDegrees;
		runtimeState.windFieldUseRealDirection = false;
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("wind_field_random_direction"), "New Random Wind Direction"))) {
		static std::mt19937 randomGenerator{ std::random_device{}() };
		static std::uniform_real_distribution<float> randomDirectionDegrees(-180.0f, 180.0f);
		runtimeState.windFieldPendingDirectionDegrees = randomDirectionDegrees(randomGenerator);
		runtimeState.windFieldAppliedDirectionDegrees = runtimeState.windFieldPendingDirectionDegrees;
		runtimeState.windFieldUseRealDirection = false;
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("wind_field_random_direction_tooltip"),
			"Choose and apply a new random fixed direction immediately."));
	ImGui::SliderFloat(T(TKEY("wind_field_transition_duration"), "Direction Blend Period"),
		&settings.windFieldDirectionTransitionDuration, kWindFieldDirectionTransitionDurationMin,
		kWindFieldDirectionTransitionDurationMax, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("wind_field_transition_duration_tooltip"),
			"A direction change creates a new, fixed-orientation noise field and lerps the old field into it over this period."));
	static constexpr const char* debugViewLabels[]{ "Blended Output", "Current Field", "Previous Field", "Both Fields", "Comparison", "Spring Field", "Transient Impulses" };
	if (Util::Combo(T(TKEY("wind_field_debug_view"), "Wind Debug View"), &runtimeState.windFieldDebugView, debugViewLabels))
		runtimeState.visualizeWindField = true;
	ImGui::SeparatorText(T(TKEY("wind_field_live_values"), "Wind Field Live Values"));
	const auto* sky = globals::game::sky;
	const auto* weather = sky ? sky->currentWeather : nullptr;
	const float ambientDirectionLength = std::hypot(ambientWindVelocity.x, ambientWindVelocity.y);
	const float ambientDirectionDegrees = ambientDirectionLength > 0.0001f ?
	                                          DirectX::XMConvertToDegrees(std::atan2(ambientWindVelocity.y, ambientWindVelocity.x)) :
	                                          0.0f;
	ImGui::Text("%s: (%.5f, %.5f, %.5f)", T(TKEY("wind_field_ambient_velocity"), "Ambient velocity"),
		ambientWindVelocity.x, ambientWindVelocity.y, ambientWindVelocity.z);
	ImGui::Text("%s: %.5f", T(TKEY("wind_field_ambient_speed"), "Selected ambient speed"), windFieldAmbientSpeed);
	ImGui::Text("%s: %.2f deg", T(TKEY("wind_field_ambient_direction"), "Ambient direction"), ambientDirectionDegrees);
	ImGui::Text("%s: %.6f s", T(TKEY("wind_field_frame_time"), "Frame delta"), windFieldFrameTime);
	ImGui::Text("%s: %.6f", T(TKEY("wind_field_travel_delta"), "Travel delta"), windFieldTravelDelta);
	ImGui::Text("%s: %.5f", T(TKEY("wind_field_travel_distance"), "Accumulated travel distance"), windFieldGustTravelDistance);
	ImGui::Text("%s: %.3f units/s", T(TKEY("wind_field_advection_speed"), "Gust advection speed"), windFieldAdvectionSpeed);
	ImGui::Text("%s: %.5f", T(TKEY("wind_field_global_time"), "Global timer"), globals::state->timer);
	ImGui::Text("Current field: direction (%.3f, %.3f), travel %.1f", windFieldCurrent.direction.x,
		windFieldCurrent.direction.y, windFieldCurrent.travelDistance);
	if (windFieldTransitionActive) {
		ImGui::Text("Previous field: direction (%.3f, %.3f), travel %.1f", windFieldTransition.direction.x,
			windFieldTransition.direction.y, windFieldTransition.travelDistance);
		ImGui::Text("Transition: %.0f%%", windFieldTransitionBlend * 100.0f);
	}
	if (sky)
		ImGui::Text("%s: speed %.5f, angle %.5f", T(TKEY("wind_field_sky_input"), "Sky wind input"), sky->windSpeed, sky->windAngle);
	if (weather)
		ImGui::Text("%s: %.3f (raw %u), direction raw %u", T(TKEY("wind_field_weather_input"), "Weather input"),
			static_cast<unsigned>(weather->data.windSpeed) / 255.0f, static_cast<unsigned>(weather->data.windSpeed),
			static_cast<unsigned>(weather->data.windDirection));
	const float selectedSpeed = windFieldSelectedSpeed;
	const float appliedDirectionRadians = DirectX::XMConvertToRadians(runtimeState.windFieldAppliedDirectionDegrees);
	const float selectedDirectionX = runtimeState.windFieldUseRealDirection && ambientDirectionLength > 0.0001f ?
	                                     ambientWindVelocity.x / ambientDirectionLength :
	                                     std::cos(appliedDirectionRadians);
	const float selectedDirectionY = runtimeState.windFieldUseRealDirection && ambientDirectionLength > 0.0001f ?
	                                     ambientWindVelocity.y / ambientDirectionLength :
	                                     std::sin(appliedDirectionRadians);
	const float weatherWindSpeed = std::sqrt(
		ambientWindVelocity.x * ambientWindVelocity.x +
		ambientWindVelocity.y * ambientWindVelocity.y +
		ambientWindVelocity.z * ambientWindVelocity.z);
	float localWindSpeed = windFieldSelectedSpeed;
	float ambientGust = 0.0f;
	ImGui::Text("%s: speed %.5f, direction (%.5f, %.5f, 0.00000)",
		T(TKEY("wind_field_selected_input"), "Selected sampler input"), selectedSpeed, selectedDirectionX, selectedDirectionY);
	ImGui::TextWrapped("%s", T(TKEY("wind_field_color_note"),
								 "The debug color represents normalized ambient gust pressure. Advection controls transport independently from gust amplitude."));
	if (globals::game::shadowState) {
		const auto eyePosition = Util::GetAverageEyePosition();
		const float3 samplePosition{ eyePosition.x, eyePosition.y, eyePosition.z };
		const float rawAmbientSpeed = std::sqrt(
			ambientWindVelocity.x * ambientWindVelocity.x +
			ambientWindVelocity.y * ambientWindVelocity.y +
			ambientWindVelocity.z * ambientWindVelocity.z);
		const auto eyeSample = SampleWind(samplePosition, ambientWindVelocity, rawAmbientSpeed);
		const auto selectedSample = SampleWind(samplePosition);
		localWindSpeed = std::sqrt(
			selectedSample.velocity.x * selectedSample.velocity.x +
			selectedSample.velocity.y * selectedSample.velocity.y +
			selectedSample.velocity.z * selectedSample.velocity.z);
		ambientGust = selectedSample.ambientGust;
		ImGui::Text("%s: (%.5f, %.5f, %.5f), gust %.5f",
			T(TKEY("wind_field_cpu_sample"), "CPU sample at camera"), eyeSample.velocity.x, eyeSample.velocity.y,
			eyeSample.velocity.z, eyeSample.ambientGust);
		ImGui::Text("%s: (%.5f, %.5f, %.5f), gust %.5f",
			T(TKEY("wind_field_selected_sample"), "Selected sample at camera"), selectedSample.velocity.x,
			selectedSample.velocity.y, selectedSample.velocity.z, selectedSample.ambientGust);
	}
	ImGui::SeparatorText(T(TKEY("wind_field_readout"), "Field Readout"));
	ImGui::Text("%s: %.2f", T(TKEY("wind_field_weather_wind"), "Weather Wind"), weatherWindSpeed);
	ImGui::Text("%s: %.2f", T(TKEY("wind_field_local_wind"), "Local Wind"), localWindSpeed);
	ImGui::Text("%s: %+.2f", T(TKEY("wind_field_ambient_gust"), "Ambient Gust"), ambientGust);
	ImGui::Text("%s: %.2f", T(TKEY("wind_field_storminess"), "Storminess"), windStorminess);
	ImGui::Text("%s: %.2f units/s", T(TKEY("wind_field_advection_speed_readout"), "Advection Speed"),
		windFieldAdvectionSpeed);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("wind_field_readout_tooltip"),
			"Weather Wind is the raw ambient input. Local Wind is the canonical sampled velocity magnitude at the camera. Ambient Gust is the normalized field value used to modulate it."));
	ImGui::SeparatorText(T(TKEY("wind_field_profile"), "Profile"));
	ImGui::Text("%s: %.2f", T(TKEY("wind_field_profile_amplitude"), "Amplitude"), settings.windFieldGustAmplitude);
	ImGui::Text("%s: %.0f / %.0f", T(TKEY("wind_field_profile_scale"), "Along-wind / crosswind scale"),
		settings.windFieldGustScale, settings.windFieldGustCrosswindScale);
	ImGui::Text("%s: %.2fx", T(TKEY("wind_field_profile_advection"), "Advection"), settings.windFieldGustAdvectionMultiplier);
	if (ImGui::TreeNodeEx(T(TKEY("wind_field_tuning"), "Sampler tuning"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("wind_field_gust_advection_multiplier"), "Gust Advection Multiplier"),
			&settings.windFieldGustAdvectionMultiplier, kWindFieldGustAdvectionMultiplierMin,
			kWindFieldGustAdvectionMultiplierMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_advection_multiplier_tooltip"),
				"Changes only how quickly gust structures move through world space; it does not increase local air velocity."));
		const char* advectionResponseLabels[]{
			T(TKEY("wind_field_advection_response_low"), "Low Wind Travel (0.1)"),
			T(TKEY("wind_field_advection_response_medium"), "Medium Wind Travel (0.5)"),
			T(TKEY("wind_field_advection_response_high"), "High Wind Travel (1.0)")
		};
		for (uint32_t index = 0; index < settings.windFieldGustAdvectionResponse.size(); ++index)
			ImGui::SliderFloat(advectionResponseLabels[index],
				&settings.windFieldGustAdvectionResponse[index], kWindResponseMin, kWindResponseMax,
				"%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_advection_response_tooltip"),
				"Sets gust travel speed at low, medium, and high wind. Values between these points are interpolated; zero wind remains stationary."));
		ImGui::SliderFloat(T(TKEY("wind_field_gust_scale"), "Gust Along-Wind Scale"), &settings.windFieldGustScale,
			kWindFieldGustScaleMin, kWindFieldGustScaleMax, "%.0f units",
			ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_scale_tooltip"),
				"Controls gust thickness along the wind direction."));
		ImGui::SliderFloat(T(TKEY("wind_field_gust_crosswind_scale"), "Gust Crosswind Scale"),
			&settings.windFieldGustCrosswindScale, kWindFieldGustCrosswindScaleMin,
			kWindFieldGustCrosswindScaleMax, "%.0f units",
			ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_crosswind_scale_tooltip"),
				"Controls gust length across the wind direction; lower values produce shorter, more compact blobs."));
		ImGui::SliderFloat(T(TKEY("wind_field_gust_coverage"), "Gust Coverage"), &settings.windFieldGustCoverage,
			kWindFieldGustCoverageMin, kWindFieldGustCoverageMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_coverage_tooltip"),
				"Controls how much of the field contains gust regions; lower values create larger calm gaps."));
		ImGui::SliderFloat(T(TKEY("wind_field_gust_edge_softness"), "Gust Edge Softness"), &settings.windFieldGustEdgeSoftness,
			kWindFieldGustEdgeSoftnessMin, kWindFieldGustEdgeSoftnessMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_edge_softness_tooltip"),
				"Controls the width of the transition between calm gaps and gust regions."));
		ImGui::Checkbox(T(TKEY("enable_wind_field_gust_distortion"), "Evolve Gust Shape"),
			&settings.enableWindFieldGustDistortion);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("enable_wind_field_gust_distortion_tooltip"),
				"Animates internal gust shapes while the field travels instead of translating a fixed pattern."));
		ImGui::BeginDisabled(!settings.enableWindFieldGustDistortion);
		ImGui::SliderFloat(T(TKEY("wind_field_gust_distortion_strength"), "Gust Distortion Strength"),
			&settings.windFieldGustDistortionStrength, kWindFieldGustDistortionStrengthMin,
			kWindFieldGustDistortionStrengthMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("wind_field_gust_distortion_scale"), "Gust Distortion Size"),
			&settings.windFieldGustDistortionScale, kWindFieldGustDistortionScaleMin,
			kWindFieldGustDistortionScaleMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("wind_field_gust_distortion_speed"), "Gust Distortion Rate"),
			&settings.windFieldGustDistortionSpeed, kWindFieldGustDistortionSpeedMin,
			kWindFieldGustDistortionSpeedMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndDisabled();
		ImGui::SliderFloat(T(TKEY("wind_field_gust_amplitude"), "Gust Amplitude"), &settings.windFieldGustAmplitude,
			kWindFieldGustAmplitudeMin, kWindFieldGustAmplitudeMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_gust_amplitude_tooltip"),
				"Fractional velocity deviation around the mean; 0.35 produces a 0.65x to 1.35x range."));
		ImGui::SliderFloat(T(TKEY("wind_field_storm_strength"), "Storm Response"), &settings.windFieldStormStrength,
			kWindFieldStormStrengthMin, kWindFieldStormStrengthMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_field_storm_strength_tooltip"),
				"How strongly rain, snow, clouds and windy weather add gusts. Storms bring more, longer and harder gusts; clear weather is unchanged. 0 turns it off."));
		ImGui::SeparatorText(T(TKEY("wind_shifts"), "Storm Wind Shifts"));
		ImGui::Checkbox(T(TKEY("wind_shifts_enable"), "Enable Storm Wind Shifts"), &settings.enableStormWindShifts);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_enable_tooltip"),
				"In rain and windy snow the wind wanders, gusts sometimes turn it, and it briefly drops now and then. Grass, trees, snow and rain follow. Clear weather is unchanged."));
		ImGui::BeginDisabled(!settings.enableStormWindShifts);
		ImGui::SliderFloat(T(TKEY("wind_shifts_turbulence"), "Turbulence"), &settings.stormWindShiftTurbulence,
			kStormWindShiftTurbulenceMin, kStormWindShiftTurbulenceMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_turbulence_tooltip"),
				"How much the wind direction and speed wander all the time in a storm. 0 = steady."));
		ImGui::SliderFloat(T(TKEY("wind_shifts_turn_chance"), "Turn Chance"), &settings.stormWindShiftTurnChance,
			kStormWindShiftTurnChanceMin, kStormWindShiftTurnChanceMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_turn_chance_tooltip"),
				"How often a gust turns the wind. 0 = never, 1 = typical, 2 = twice as often."));
		ImGui::SliderFloat(T(TKEY("wind_shifts_max_angle"), "Max Turn Angle"), &settings.stormWindShiftMaxAngle,
			kStormWindShiftMaxAngleMin, kStormWindShiftMaxAngleMax, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_max_angle_tooltip"),
				"The largest angle a gust turns the wind by."));
		ImGui::SliderFloat(T(TKEY("wind_shifts_snap_mix"), "Snap Mix"), &settings.stormWindShiftSnapMix,
			kStormWindShiftSnapMixMin, kStormWindShiftSnapMixMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_snap_mix_tooltip"),
				"How many turns are sudden snaps instead of slow ramps. 0 = all ramps, 1 = all snaps."));
		ImGui::SliderFloat(T(TKEY("wind_shifts_lulls"), "Lulls"), &settings.stormWindShiftLulls,
			kStormWindShiftLullsMin, kStormWindShiftLullsMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_lulls_tooltip"),
				"How often the wind briefly drops. 0 = never."));
		ImGui::SliderFloat(T(TKEY("wind_shifts_foliage_lag"), "Foliage Lag"), &settings.stormWindShiftFoliageLag,
			kStormWindShiftFoliageLagMin, kStormWindShiftFoliageLagMax, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_shifts_foliage_lag_tooltip"),
				"How slowly grass and trees follow the shifted wind, in seconds. Snow and rain follow it immediately."));
		ImGui::EndDisabled();
		const float shiftDegrees = DirectX::XMConvertToDegrees(windShiftRaw.angle);
		ImGui::TextUnformatted(std::vformat(T(TKEY("wind_shifts_status"), "Storm shift: {:+.0f} deg   speed x{:.2f}   turn {:.2f}"),
			std::make_format_args(shiftDegrees, windShiftRaw.speedScale, windShiftRaw.turn))
				.c_str());
		ImGui::SeparatorText(T(TKEY("wind_precipitation"), "Snow and Rain"));
		ImGui::SliderFloat(T(TKEY("wind_precipitation_gust"), "Precipitation Gust"), &settings.precipitationGust,
			kPrecipitationGustMin, kPrecipitationGustMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("wind_precipitation_gust_tooltip"),
				"How strongly gusts push snow and rain along the wind. 0 = off. Not in VR yet."));
		const auto& tuning = windFieldTuning;
		ImGui::Text("Base advection %.2f units/s at wind speed 1.0, front aspect %.2f",
			tuning.gustAdvectionBaseSpeed, tuning.frontAspectRatio);
		ImGui::Text("Detail ratios %.3f / %.3f, turbulence %.3f, skew %.3f", tuning.detailScaleRatio,
			tuning.detailCrosswindScaleRatio, tuning.turbulenceStrength, tuning.turbulenceSkew);
		ImGui::Text("Contrast %.3f - %.3f", tuning.contrastLow, tuning.contrastHigh);
		ImGui::Text("Seeds: broad 0x%08X, detail 0x%08X, mix 0x%08X", tuning.broadGustSeed,
			tuning.turbulentGustSeed, tuning.gradientSeedMix);
		ImGui::Text("PCG: multiplier %u, increment %u", tuning.pcgMultiplier, tuning.pcgIncrement);
		ImGui::TreePop();
	}
	ImGui::Separator();
}

void Wind::DrawTreeSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_trees"), "Trees")))
		return;

	uiState.activeSettingsPage = SettingsPage::Trees;
	ImGui::Checkbox(T(TKEY("enable_trunk_bend"), "Enable Trunk Bend"), &settings.enableTrunkBend);
	ImGui::SeparatorText(T(TKEY("trunk_wind_response"), "Tree Response"));
	ImGui::SliderFloat(T(TKEY("trunk_wind_bend_sensitivity"), "Trunk Wind Sensitivity"), &settings.trunkWindBendSensitivity,
		kTrunkWindSensitivityMin, kTrunkWindSensitivityMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::TextWrapped("%s", T(TKEY("tree_per_mesh_response_note"),
								 "Transient, displacement, and model response values are configured per tree in WindSettings JSONs."));
	ImGui::SliderFloat(T(TKEY("tree_wind_gust_scale"), "Tree Gust Scale"), &settings.treeWindGustScale,
		kTreeWindGustScaleMin, kTreeWindGustScaleMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("tree_wind_gust_scale_tooltip"),
			"Scales gust variation only for trees. Grass keeps the full shared gust amplitude."));
	ImGui::SliderFloat(T(TKEY("tree_wind_gust_soft_limit"), "Tree Gust Soft Limit"), &settings.treeWindGustSoftLimit,
		kTreeWindGustSoftLimitMin, kTreeWindGustSoftLimitMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("tree_wind_gust_soft_limit_tooltip"),
			"Smoothly compresses only the strongest tree gust peaks instead of clipping them. Set to 0 to disable."));
	ImGui::SliderFloat(T(TKEY("tree_wind_spring_frequency"), "Tree Spring Frequency"), &settings.treeWindSpringFrequency,
		kTreeWindSpringFrequencyMin, kTreeWindSpringFrequencyMax, "%.2f Hz",
		ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat(T(TKEY("tree_wind_spring_damping"), "Tree Spring Damping"), &settings.treeWindSpringDamping,
		kTreeWindSpringDampingMin, kTreeWindSpringDampingMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("tree_transient_spring_frequency"), "Transient Rebound Frequency"),
		&settings.treeTransientSpringFrequency, kTreeTransientSpringFrequencyMin,
		kTreeTransientSpringFrequencyMax, "%.2f Hz",
		ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat(T(TKEY("tree_transient_spring_damping"), "Transient Rebound Damping"),
		&settings.treeTransientSpringDamping, kTreeTransientSpringDampingMin,
		kTreeTransientSpringDampingMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SeparatorText(T(TKEY("tree_leaf_flutter"), "Leaf Flutter"));
	ImGui::SliderFloat(T(TKEY("tree_leaf_base_wind_flutter_gain"), "Base Wind Flutter Gain"),
		&settings.treeLeafBaseWindFlutterGain, kTreeLeafBaseWindFlutterGainMin,
		kTreeLeafBaseWindFlutterGainMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("tree_leaf_base_wind_flutter_gain_tooltip"),
			"Controls the direct leaf animation strength driven by shared base wind. Gust influence adds only local amplitude variation."));
	}
	Util::EndPillTabItem();
}

void Wind::DrawSettings()
{
	if (Util::BeginPillTabBar("##WindTabs")) {
		if (globals::state->IsDeveloperMode() && Util::BeginPillTabItem(T(TKEY("tab_wind_field"), "Wind Field"))) {
			uiState.activeSettingsPage = SettingsPage::WindField;
			DrawWindFieldSettings();
			Util::EndPillTabItem();
		}

		DrawWindEffectsSettings();
		DrawTreeSettings();
		DrawTreeMeshSettings();
		DrawGrassWindSettings();

		Util::EndPillTabBar();
	}
}

void Wind::DrawWindEffectsSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_wind_effects"), "Wind Effects")))
		return;

	uiState.activeSettingsPage = SettingsPage::WindEffects;
	ImGui::SeparatorText(T(TKEY("transient_field_coverage"), "Transient Field Coverage"));
	ImGui::Checkbox(T(TKEY("process_mid_range_transients"), "Process Mid Transients"),
		&settings.processMidRangeTransients);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("process_mid_range_transients_tooltip"),
			"Processes transient sources in the Mid tree and grass spring tiers. Ambient wind and gusts are unaffected."));
	ImGui::Checkbox(T(TKEY("process_far_range_transients"), "Process Far Transients"),
		&settings.processFarRangeTransients);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("process_far_range_transients_tooltip"),
			"Processes transient sources in the Far tree and grass spring tiers. Ambient wind and gusts are unaffected."));
	if (globals::state->IsDeveloperMode()) {
		ImGui::SeparatorText(T(TKEY("debug_wind_effects"), "Performance Test"));
		ImGui::Checkbox(T(TKEY("debug_wind_effect_worst_case"), "Worst-case coverage"),
			&uiState.debugWindEffectWorstCase);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("debug_wind_effect_worst_case_tooltip"),
				"Distributes broad, long-lived directional waves across the Near, Mid, and Far fields. This can be much harsher than normal gameplay."));
		ImGui::SliderInt(T(TKEY("debug_wind_effect_spawn_count"), "How many wind effects to spawn"),
			&uiState.debugWindEffectSpawnCount, 1, static_cast<int>(WindField::kTransientImpulseCapacity), "%d",
			ImGuiSliderFlags_AlwaysClamp);
		if (Util::Button(T(TKEY("debug_wind_effect_spawn"), "Spawn")))
			SpawnDebugWindEffects();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("debug_wind_effect_spawn_tooltip"),
				"Replaces active impulses with the selected performance-test pattern and enables transient visualization."));
	}
	ImGui::SeparatorText(T(TKEY("configured_wind_effects"), "Configured Wind Effects"));
	if (windEffects.empty()) {
		ImGui::TextUnformatted(T(TKEY("no_wind_effects"), "No wind effects are registered."));
	} else if (Util::BeginPillTabBar("##WindEffectTabs")) {
		for (std::size_t index = 0; index < windEffects.size(); ++index) {
			auto& effect = windEffects[index];
			const auto effectId = effect->GetId();
			const auto displayName = effect->GetDisplayName();
			ImGui::PushID(effectId.data(), effectId.data() + effectId.size());
			if (Util::BeginPillTabItem(displayName.c_str())) {
				uiState.activeWindEffectIndex = index;
				effect->DrawSettings();
				Util::EndPillTabItem();
			}
			ImGui::PopID();
		}
		Util::EndPillTabBar();
	}

	Util::EndPillTabItem();
}

void Wind::SpawnDebugWindEffects()
{
	auto* const player = globals::game::player;
	if (!player)
		return;

	static std::mt19937 randomGenerator{ std::random_device{}() };
	static std::uniform_real_distribution<float> unitDistribution(-1.0f, 1.0f);
	static std::uniform_real_distribution<float> strengthDistribution(1.25f, 2.5f);
	static std::uniform_real_distribution<float> distanceDistribution(450.0f, 800.0f);
	static std::uniform_real_distribution<float> widthDistribution(90.0f, 180.0f);
	static std::uniform_real_distribution<float> speedDistribution(650.0f, 1100.0f);
	static std::uniform_real_distribution<float> decayDistribution(0.35f, 0.75f);

	const auto playerPosition = player->GetPosition();
	const int spawnCount = std::clamp(uiState.debugWindEffectSpawnCount, 1,
		static_cast<int>(WindField::kTransientImpulseCapacity));
	ClearTransientWindImpulses();
	if (uiState.debugWindEffectWorstCase) {
		const float innerRadiusSquared = kWorstCaseInnerRadius * kWorstCaseInnerRadius;
		const float outerRadiusSquared = kWorstCaseOuterRadius * kWorstCaseOuterRadius;
		for (int index = 0; index < spawnCount; ++index) {
			const float distribution = (static_cast<float>(index) + 0.5f) / static_cast<float>(spawnCount);
			const float radius = std::sqrt(std::lerp(innerRadiusSquared, outerRadiusSquared, distribution));
			const float angle = static_cast<float>(index) * kGoldenAngleRadians;
			const float cosine = std::cos(angle);
			const float sine = std::sin(angle);
			const float heightOffset = static_cast<float>(index % 5 - 2) * 350.0f;
			const float3 origin{ playerPosition.x + cosine * radius, playerPosition.y + sine * radius,
				playerPosition.z + heightOffset };
			const float3 direction{ -cosine, -sine, -heightOffset / kWorstCaseSourceDistance };
			QueueTransientWindImpulse(WindField::MakeDirectionalWave(origin, direction, 2.5f,
				kWorstCaseSourceDistance, kWorstCaseWaveHalfWidth, kWorstCasePropagationSpeed,
				kWorstCaseConeCosine, kWorstCaseDecayTime));
		}
	} else {
		for (int index = 0; index < spawnCount; ++index) {
			float3 offset;
			do {
				offset = float3{ unitDistribution(randomGenerator), unitDistribution(randomGenerator),
					unitDistribution(randomGenerator) };
			} while (offset.x * offset.x + offset.y * offset.y + offset.z * offset.z > 1.0f);
			offset *= kDebugWindSpawnRadius;
			const float3 origin{ playerPosition.x + offset.x, playerPosition.y + offset.y,
				playerPosition.z + offset.z };
			QueueTransientWindImpulse({ origin,
				0.0f,
				{},
				strengthDistribution(randomGenerator),
				distanceDistribution(randomGenerator),
				widthDistribution(randomGenerator),
				speedDistribution(randomGenerator),
				0.0f,
				decayDistribution(randomGenerator),
				0.0f,
				0.0f,
				0.0f });
		}
	}
	runtimeState.windFieldDebugView = WindFieldDebugView::TransientImpulses;
	runtimeState.visualizeWindField = true;
}

void Wind::DrawTreeWindTestSettings()
{
	if (!runtimeState.treeWindTest.enabled) {
		runtimeState.treeWindTest.speed = Util::ClampFinite(windFieldSelectedSpeed, 0.0f, 2.0f, 1.0f);
		runtimeState.treeWindTest.gustScale = settings.windFieldGustScale;
		runtimeState.treeWindTest.gustAmplitude = settings.windFieldGustAmplitude;
		runtimeState.treeWindTest.gustAdvectionMultiplier = settings.windFieldGustAdvectionMultiplier;
	}

	if (!ImGui::TreeNodeEx(T(TKEY("tree_wind_test_conditions"), "Test Wind Conditions"), ImGuiTreeNodeFlags_DefaultOpen))
		return;

	bool testEnabled = runtimeState.treeWindTest.enabled;
	if (ImGui::Checkbox(T(TKEY("tree_wind_test_enable"), "Override Wind for Testing"), &testEnabled))
		SetTreeWindTestEnabled(testEnabled);
	ImGui::TextWrapped("%s", T(TKEY("tree_wind_test_runtime_note"),
								 "Runtime only. Disable this override to immediately return control to weather and the Wind Field settings."));

	ImGui::BeginDisabled(!runtimeState.treeWindTest.enabled);
	ImGui::SliderFloat(T(TKEY("tree_wind_test_speed"), "Wind Speed"), &runtimeState.treeWindTest.speed, 0.0f, 2.0f, "%.3f",
		ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("tree_wind_test_advection"), "Gust Advection Multiplier"),
		&runtimeState.treeWindTest.gustAdvectionMultiplier, kWindFieldGustAdvectionMultiplierMin,
		kWindFieldGustAdvectionMultiplierMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("tree_wind_test_scale"), "Gust Spatial Scale"), &runtimeState.treeWindTest.gustScale,
		kWindFieldGustScaleMin, kWindFieldGustScaleMax, "%.0f units",
		ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat(T(TKEY("tree_wind_test_amplitude"), "Gust Amplitude"), &runtimeState.treeWindTest.gustAmplitude,
		kWindFieldGustAmplitudeMin, kWindFieldTestGustAmplitudeMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	ImGui::TreePop();
}

void Wind::DrawTreeMeshSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_tree_meshes"), "Tree Meshes")))
		return;

	uiState.activeSettingsPage = SettingsPage::TreeMeshes;
	if (globals::state->IsDeveloperMode())
		DrawTreeWindTestSettings();
	DrawTreeMeshConflictWarning();
	if (globals::state->IsDeveloperMode())
		DrawTreeGlobalOverrideSettings();
	DrawTreeMeshRuleControls();
	DrawTreeMeshRulesTable();
	Util::EndPillTabItem();
}

void Wind::DrawTreeMeshConflictWarning()
{
	const auto conflicts = TreeWindPatcher::GetConflictingFiles();
	if (!conflicts.empty()) {
		std::string fileList;
		for (const auto& file : conflicts) {
			if (!fileList.empty())
				fileList += ", ";
			fileList += file;
		}
		ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.25f, 1.0f), "%s: %s",
			T(TKEY("tree_response_conflict_warning"),
				"Duplicate tree responses found, trees may not behave as intended"),
			fileList.c_str());
	}
}

void Wind::DrawTreeGlobalOverrideSettings()
{
	auto [universalOverrideEnabled, universalValues] = TreeWindPatcher::GetUniversalOverride();
	if (ImGui::TreeNodeEx(T(TKEY("tree_global_override"), "Global Override"), ImGuiTreeNodeFlags_DefaultOpen)) {
		bool overrideChanged = ImGui::Checkbox(
			T(TKEY("tree_global_override_enabled"), "Enable Global Override"),
			&universalOverrideEnabled);
		ImGui::TextWrapped("%s", T(TKEY("tree_global_override_note"),
									 "Runtime only. While enabled, every value below overrides the matching response for all trees, including all custom responses loaded from WindSettings JSONs. Disable it to immediately restore each tree's custom or coded-default response."));
		ImGui::BeginDisabled(!universalOverrideEnabled);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_bend"), "Bend Sensitivity"),
			&universalValues.bend, TreeWindSettings::kBend.minimum, TreeWindSettings::kBend.maximum,
			"%.2f", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_leaf"), "Leaf Ambient Sensitivity"),
			&universalValues.leafAmbient, TreeWindSettings::kLeafAmbient.minimum,
			TreeWindSettings::kLeafAmbient.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_trunk_gust"), "Trunk Gust Influence"),
			&universalValues.trunkGustInfluence, TreeWindSettings::kGustInfluence.minimum,
			TreeWindSettings::kGustInfluence.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_leaf_gust"), "Leaf Gust Influence"),
			&universalValues.leafGustInfluence, TreeWindSettings::kGustInfluence.minimum,
			TreeWindSettings::kGustInfluence.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_upper_bend"), "Upper Bend Range (%)"),
			&universalValues.upperBendRange, TreeWindSettings::kUpperBendPercent.minimum,
			TreeWindSettings::kUpperBendPercent.maximum, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_displacement"), "Maximum Displacement (%)"),
			&universalValues.maximumDisplacementPercent, TreeWindSettings::kMaximumDisplacementPercent.minimum,
			TreeWindSettings::kMaximumDisplacementPercent.maximum, "%.2f%%", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_transient_influence"), "Trunk Transient Wind Influence"),
			&universalValues.transientWindInfluence, TreeWindSettings::kTransientInfluence.minimum,
			TreeWindSettings::kTransientInfluence.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_leaf_transient_influence"), "Leaf Transient Wind Influence"),
			&universalValues.leafTransientWindInfluence, TreeWindSettings::kTransientInfluence.minimum,
			TreeWindSettings::kTransientInfluence.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_transient_flutter_cap"), "Transient Flutter Cap"),
			&universalValues.leafTransientFlutterMaximum, TreeWindSettings::kLeafTransientFlutterMaximum.minimum,
			TreeWindSettings::kLeafTransientFlutterMaximum.maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		overrideChanged |= ImGui::SliderFloat(T(TKEY("tree_override_transient_bend"), "Transient Maximum Bend Multiplier"),
			&universalValues.transientMaximumBendMultiplier,
			TreeWindSettings::kTransientMaximumBendMultiplier.minimum,
			TreeWindSettings::kTransientMaximumBendMultiplier.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndDisabled();
		if (overrideChanged)
			TreeWindPatcher::SetUniversalOverride(universalOverrideEnabled, universalValues);

		if (!uiState.treeWindSaveStatus.empty()) {
			const ImVec4 statusColor = uiState.treeWindSaveSucceeded ?
			                               ImVec4(0.45f, 0.85f, 0.45f, 1.0f) :
			                               ImVec4(1.0f, 0.45f, 0.45f, 1.0f);
			ImGui::TextColored(statusColor, "%s", uiState.treeWindSaveStatus.c_str());
		}
		ImGui::TreePop();
	}
}

void Wind::DrawTreeMeshRuleControls()
{
	const std::size_t ruleCount = TreeWindPatcher::GetRuleCount();
	const std::size_t unsavedCount = TreeWindPatcher::GetUnsavedRuleCount();
	ImGui::TextWrapped("%s", T(TKEY("tree_mesh_live_note"),
								 "Changes apply immediately to every loaded instance of the selected mesh. Save writes only changed values to the last-scanned JSON containing that tree."));
	ImGui::Text("%s: %zu    %s: %zu", T(TKEY("tree_mesh_rule_count"), "Meshes"), ruleCount,
		T(TKEY("tree_mesh_unsaved_count"), "Unsaved"), unsavedCount);

	ImGui::SetNextItemWidth(-1.0f);
	const bool searchChanged = ImGui::InputTextWithHint("##TreeMeshSearch",
		T(TKEY("tree_mesh_search_hint"), "Search mesh paths..."), uiState.treeMeshSearch.data(), uiState.treeMeshSearch.size());
	const std::string normalizedSearch = Util::FixFilePath(std::string(uiState.treeMeshSearch.data()));
	if (searchChanged || uiState.filteredTreeRuleCount != ruleCount || uiState.appliedTreeMeshSearch != normalizedSearch) {
		uiState.filteredTreeRuleIndices.clear();
		uiState.filteredTreeRuleIndices.reserve(ruleCount);
		for (std::size_t index = 0; index < ruleCount; ++index) {
			const auto rule = TreeWindPatcher::GetRule(index);
			if (normalizedSearch.empty() || rule.mesh.find(normalizedSearch) != std::string_view::npos)
				uiState.filteredTreeRuleIndices.push_back(index);
		}
		uiState.filteredTreeRuleCount = ruleCount;
		uiState.appliedTreeMeshSearch = normalizedSearch;
		uiState.treeMeshNameWidth = 0.0f;
	}

	ImGui::BeginDisabled(unsavedCount == 0);
	if (Util::Button(T(TKEY("tree_mesh_save"), "Save JSON"))) {
		const auto result = TreeWindPatcher::SaveRules();
		uiState.treeWindSaveSucceeded = result.success;
		uiState.treeWindSaveStatus = result.success ?
		                                 std::format("Saved {} meshes to {}", result.savedRuleCount, result.path) :
		                                 std::format("Save failed: {}", result.error);
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("tree_mesh_revert"), "Revert Unsaved"))) {
		TreeWindPatcher::RevertUnsavedChanges();
		uiState.treeWindSaveStatus.clear();
	}
	ImGui::EndDisabled();

	if (!uiState.treeWindSaveStatus.empty()) {
		const ImVec4 statusColor = uiState.treeWindSaveSucceeded ? ImVec4(0.45f, 0.85f, 0.45f, 1.0f) : ImVec4(1.0f, 0.45f, 0.45f, 1.0f);
		ImGui::TextColored(statusColor, "%s", uiState.treeWindSaveStatus.c_str());
	}
}

void Wind::DrawTreeMeshRulesTable()
{
	ImGui::Text("%s: %zu", T(TKEY("tree_mesh_search_results"), "Matches"), uiState.filteredTreeRuleIndices.size());
	const float footerHeight = ImGui::GetFrameHeightWithSpacing();
	MenuFonts::FontRoleGuard tableFont(Menu::FontRole::Subtext);
	const auto& style = ImGui::GetStyle();
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, style.CellPadding);
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemInnerSpacing.x, style.CellPadding.y));
	const SKSE::stl::scope_exit restoreStyle([]() noexcept { ImGui::PopStyleVar(2); });
	const char* headings[]{ T(TKEY("tree_mesh_path"), "Mesh"),
		T(TKEY("tree_mesh_bending_group"), "Bending"),
		T(TKEY("tree_mesh_trunk_group"), "Trunk"),
		T(TKEY("tree_mesh_leaves_group"), "Leaves") };
	const char* labels[]{ T(TKEY("tree_mesh_bend"), "Bend"),
		T(TKEY("tree_mesh_upper_bend_range"), "Upper Range"),
		T(TKEY("tree_mesh_maximum_displacement"), "Top Displacement"),
		T(TKEY("tree_mesh_trunk_gust"), "Gust"),
		T(TKEY("tree_mesh_transient_influence"), "Transient"),
		T(TKEY("tree_mesh_transient_bend"), "Transient Bend"),
		T(TKEY("tree_mesh_leaf"), "Flutter"),
		T(TKEY("tree_mesh_leaf_gust"), "Gust"),
		T(TKEY("tree_mesh_leaf_transient_influence"), "Transient"),
		T(TKEY("tree_mesh_transient_flutter_cap"), "Flutter Cap") };
	const char* controlsHeading = T(TKEY("tree_mesh_controls"), "Controls");
	const float checkboxWidth = ImGui::GetFrameHeight() + style.ItemSpacing.x;
	const float minimumSliderWidth = ThemeManager::Constants::Em(ThemeManager::Constants::WIND_MESH_MIN_CONTROL_WIDTH_EM);
	std::array<float, 4> minimumWidths{};
	minimumWidths[0] = std::max(ThemeManager::Constants::Em(ThemeManager::Constants::WIND_MESH_MIN_NAME_WIDTH_EM), ImGui::CalcTextSize(headings[0]).x);
	for (std::size_t index = 1; index < minimumWidths.size(); ++index) {
		minimumWidths[index] = std::max(ImGui::CalcTextSize(headings[index]).x,
			minimumSliderWidth + (index == 1 ? checkboxWidth : 0.0f));
	}
	const float availableWidth = ImGui::GetContentRegionAvail().x - style.ScrollbarSize;
	const float groupedMinimumWidth = minimumWidths[0] + minimumWidths[1] + minimumWidths[2] + minimumWidths[3] +
	                                  style.CellPadding.x * 2.0f * static_cast<float>(std::size(headings)) +
	                                  style.ItemInnerSpacing.x * static_cast<float>(std::size(headings) - 1);
	const bool stacked = availableWidth < groupedMinimumWidth;
	const int columnCount = stacked ? 2 : static_cast<int>(std::size(headings));
	const float minimumTableHeight = uiState.treeMeshHeaderHeight + ImGui::GetFrameHeightWithSpacing();
	const float tableHeight = std::max(minimumTableHeight,
		ImGui::GetWindowHeight() - style.WindowPadding.y - ImGui::GetCursorPosY() - footerHeight - style.ItemSpacing.y * 2.0f);
	const ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
	                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchSame;
	if (ImGui::BeginTable(stacked ? "##TreeMeshRulesEqualStacked" : "##TreeMeshRulesEqual", columnCount, tableFlags, ImVec2(0.0f, tableHeight))) {
		ImGui::TableSetupScrollFreeze(0, 1);
		auto* table = ImGui::GetCurrentTable();
		for (int index = 0; index < columnCount; ++index)
			ImGui::TableSetupColumn(stacked && index == 1 ? controlsHeading : headings[index], ImGuiTableColumnFlags_WidthStretch, 1.0f);
		ImGui::TableHeadersRow();
		ImGui::TableEndRow(table);
		uiState.treeMeshHeaderHeight = table->RowPosY2 - table->RowPosY1;
		const float nameWidth = table->Columns[0].WorkMaxX - table->Columns[0].WorkMinX;
		const auto& fontSignature = MenuFonts::GetAtlasState().cachedFontSignature;
		if (uiState.treeMeshNameWidth != nameWidth || uiState.treeMeshNameFontSignature != fontSignature || uiState.treeMeshNameFontSize != ImGui::GetFontSize()) {
			uiState.treeMeshNameWidth = nameWidth;
			uiState.treeMeshNameHeight = 0.0f;
			for (const auto ruleIndex : uiState.filteredTreeRuleIndices) {
				const auto rule = TreeWindPatcher::GetRule(ruleIndex);
				uiState.treeMeshNameHeight = std::max(uiState.treeMeshNameHeight,
					ImGui::CalcTextSize(rule.mesh.data(), rule.mesh.data() + rule.mesh.size(), false, nameWidth).y);
			}
			uiState.treeMeshNameFontSignature = fontSignature;
			uiState.treeMeshNameFontSize = ImGui::GetFontSize();
		}
		const auto beginGroup = [stacked, &headings](int index) {
			if (stacked) {
				if (index == 1)
					ImGui::TableSetColumnIndex(1);
				ImGui::SeparatorText(headings[index]);
			} else {
				ImGui::TableSetColumnIndex(index);
			}
		};

		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(uiState.filteredTreeRuleIndices.size()));
		while (clipper.Step()) {
			for (int visibleIndex = clipper.DisplayStart; visibleIndex < clipper.DisplayEnd; ++visibleIndex) {
				const auto ruleIndex = uiState.filteredTreeRuleIndices[static_cast<std::size_t>(visibleIndex)];
				const auto rule = TreeWindPatcher::GetRule(ruleIndex);
				float bend = rule.bend;
				float leafAmbient = rule.leafAmbient;
				float trunkGustInfluence = rule.trunkGustInfluence;
				float leafGustInfluence = rule.leafGustInfluence;
				float upperBendRange = rule.upperBendRange;
				float maximumDisplacementPercent = rule.maximumDisplacementPercent;
				float transientWindInfluence = rule.transientWindInfluence;
				float leafTransientWindInfluence = rule.leafTransientWindInfluence;
				float leafTransientFlutterMaximum = rule.leafTransientFlutterMaximum;
				float transientMaximumBendMultiplier = rule.transientMaximumBendMultiplier;
				bool changed = false;

				ImGui::PushID(static_cast<int>(rule.id));
				ImGui::TableNextRow(ImGuiTableRowFlags_None, uiState.treeMeshNameHeight + style.CellPadding.y * 2.0f);
				ImGui::TableSetColumnIndex(0);
				{
					ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
					ImGui::TextUnformatted(rule.mesh.data(), rule.mesh.data() + rule.mesh.size());
					ImGui::PopTextWrapPos();
				}
				beginGroup(1);
				bool bendEnabled = rule.bendEnabled;
				{
					auto disabled = Util::DisableGuard(!bendEnabled);
					changed |= TreeMeshSlider(labels[0], "##Bend", bend, TreeWindSettings::kBend, "%.2f", checkboxWidth);
				}
				ImGui::SameLine();
				if (ImGui::Checkbox("##BendEnabled", &bendEnabled)) {
					(void)TreeWindPatcher::SetBendEnabled(ruleIndex, bendEnabled);
					uiState.treeWindSaveStatus.clear();
				}
				Util::AddTooltip(T(TKEY("tree_mesh_bend_enabled"), "Enable Bend"));
				changed |= TreeMeshSlider(labels[1], "##UpperBend", upperBendRange, TreeWindSettings::kUpperBendPercent, "%.0f%%");
				changed |= TreeMeshSlider(labels[2], "##MaximumDisplacement", maximumDisplacementPercent,
					TreeWindSettings::kMaximumDisplacementPercent, "%.2f%%");
				beginGroup(2);
				changed |= TreeMeshSlider(labels[3], "##TrunkGust", trunkGustInfluence, TreeWindSettings::kGustInfluence, "%.2f");
				changed |= TreeMeshSlider(labels[4], "##TrunkTransientInfluence", transientWindInfluence, TreeWindSettings::kTransientInfluence, "%.2f");
				changed |= TreeMeshSlider(labels[5], "##TransientBend", transientMaximumBendMultiplier,
					TreeWindSettings::kTransientMaximumBendMultiplier, "%.2f");
				beginGroup(3);
				changed |= TreeMeshSlider(labels[6], "##Leaf", leafAmbient, TreeWindSettings::kLeafAmbient, "%.2f");
				changed |= TreeMeshSlider(labels[7], "##LeafGust", leafGustInfluence, TreeWindSettings::kGustInfluence, "%.2f");
				changed |= TreeMeshSlider(labels[8], "##LeafTransientInfluence", leafTransientWindInfluence, TreeWindSettings::kTransientInfluence, "%.2f");
				changed |= TreeMeshSlider(labels[9], "##TransientFlutterCap", leafTransientFlutterMaximum,
					TreeWindSettings::kLeafTransientFlutterMaximum, "%.2f");
				if (changed) {
					(void)TreeWindPatcher::SetRule(ruleIndex, bend, leafAmbient, upperBendRange,
						maximumDisplacementPercent, trunkGustInfluence, leafGustInfluence,
						transientWindInfluence, leafTransientWindInfluence,
						leafTransientFlutterMaximum,
						transientMaximumBendMultiplier);
					uiState.treeWindSaveStatus.clear();
				}
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
	}
}

void Wind::DrawGrassTransientSettings()
{
	ImGui::SliderFloat(T(TKEY("grass_transient_bend_strength"), "Transient Bend Strength"),
		&settings.grassTransientBendStrength, kGrassWindResponseMin, kGrassWindResponseMax,
		"%.1f deg/unit", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_transient_bend_strength_tooltip"),
			"Controls bending from dragon wind, shouts, and other wind impulses independently of ambient Bend Strength. Zero disables their bend input without disabling their flutter."));
	ImGui::SliderFloat(T(TKEY("grass_transient_flutter_strength"), "Grass Impulse Flutter"),
		&settings.grassTransientFlutterStrength, kGrassTransientFlutterStrengthMin,
		kGrassTransientFlutterStrengthMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_transient_flutter_strength_tooltip"),
			"Controls the separate flutter oscillation excited by shouts and impacts. Zero disables it without changing ambient flutter or spring bending."));
	ImGui::SliderFloat(T(TKEY("grass_transient_flutter_frequency"), "Grass Impulse Flutter Rate"),
		&settings.grassTransientFlutterFrequency, kGrassTransientFlutterFrequencyMin,
		kGrassTransientFlutterFrequencyMax, "%.2f Hz", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_transient_flutter_frequency_tooltip"),
			"Sets the rate of the separate impulse flutter oscillation; it does not change ambient gust flutter."));
	ImGui::SliderFloat(T(TKEY("grass_transient_flutter_half_life"), "Flutter Decay Half-Life"),
		&settings.grassTransientFlutterHalfLife, kGrassTransientFlutterHalfLifeMin, kGrassTransientFlutterHalfLifeMax,
		"%.2f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_transient_flutter_half_life_tooltip"),
			"Time for the extra flutter amplitude to halve after an impulse stops driving it. This does not change the wind event's own duration."));
	ImGui::TextWrapped("%s", T(TKEY("grass_transient_shared_settings"),
								 "Maximum Bend Angle, Tip Flexibility, Downward Wind Bend Share, Physical Spring, and overall Flutter Strength are shared with ambient grass wind. Event size, strength, and duration are configured under Wind Effects."));
}

void Wind::DrawGrassWindSettings()
{
	if (!Util::BeginPillTabItem(T(TKEY("tab_grass"), "Grass")))
		return;
	uiState.activeSettingsPage = SettingsPage::Grass;

	ImGui::Checkbox(T(TKEY("enable_ambient_grass_wind"), "Enable Ambient Grass Wind"), &settings.enableAmbientGrassWind);
	ImGui::Checkbox(T(TKEY("enable_grass_wind_spring"), "Enable Physical Spring"), &settings.enableGrassWindSpring);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("enable_grass_wind_spring_tooltip"), "Adds spring inertia and rebound to the grass wind response. Disable for an immediate response while keeping bend and flutter active."));
	ImGui::Checkbox(T(TKEY("enable_grass_wind_spring_bend"), "Enable Wind Bend"), &settings.enableGrassWindSpringBend);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("enable_grass_wind_spring_bend_tooltip"), "Disable broad wind bending while keeping the custom gust-driven flutter active, so flutter can be tested by itself."));
	ImGui::Checkbox(T(TKEY("override_trunk_wind_intensity"), "Override Vanilla Wind Intensity"), &settings.overrideTrunkWindIntensity);
	ImGui::BeginDisabled(!settings.overrideTrunkWindIntensity);
	ImGui::SliderFloat(T(TKEY("trunk_wind_intensity"), "Vanilla Wind Intensity"), &settings.trunkWindIntensityOverride,
		kTrunkWindIntensityMin, kTrunkWindIntensityMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("trunk_wind_intensity_tooltip"), "Scales Skyrim's vanilla grass motion; ambient tree bending always uses the shared wind field."));
	if (Util::Button(T(TKEY("reset_grass_wind_settings"), "Reset Grass Settings")))
		ResetGrassWindSettings();

	ImGui::BeginDisabled(!settings.enableAmbientGrassWind);
	if (!Util::BeginPillTabBar("GrassResponseTabs")) {
		ImGui::EndDisabled();
		Util::EndPillTabItem();
		return;
	}
	if (Util::BeginPillTabItem(T(TKEY("tab_grass_transients"), "Transients"))) {
		DrawGrassTransientSettings();
		Util::EndPillTabItem();
	}
	if (!Util::BeginPillTabItem(T(TKEY("tab_grass_ambient"), "Ambient and Shared"))) {
		Util::EndPillTabBar();
		ImGui::EndDisabled();
		Util::EndPillTabItem();
		return;
	}
	ImGui::SliderFloat(T(TKEY("grass_wind_response"), "Bend Strength"), &settings.grassWindResponse,
		kGrassWindResponseMin, kGrassWindResponseMax, "%.0f deg/unit", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_response_tooltip"), "Controls how strongly sampled ambient wind velocity bends the grass."));
	ImGui::SliderFloat(T(TKEY("grass_wind_maximum_tilt"), "Maximum Bend Angle"), &settings.grassWindMaximumTilt,
		kGrassWindMaximumTiltMin, kGrassWindMaximumTiltMax, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_maximum_tilt_tooltip"), "Limits how far a grass blade can lean from upright."));
	float compressionToBendPercent = settings.grassWindCompressionToBend * 100.0f;
	if (ImGui::SliderFloat(T(TKEY("grass_wind_compression_to_bend"), "Downward Wind Bend Share"),
			&compressionToBendPercent, kGrassWindCompressionToBendMin * 100.0f,
			kGrassWindCompressionToBendMax * 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
		settings.grassWindCompressionToBend = compressionToBendPercent * 0.01f;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_compression_to_bend_tooltip"),
			"Zero uses vertical compression; 100% converts the same downward-wind response into additional directional bending, limited by Maximum Bend Angle."));

	ImGui::SeparatorText(T(TKEY("grass_wind_spring"), "Physical Spring"));
	ImGui::BeginDisabled(!settings.enableGrassWindSpring);
	ImGui::SliderFloat(T(TKEY("grass_wind_spring_frequency"), "Natural Frequency"),
		&settings.grassWindSpringFrequency, kGrassWindSpringFrequencyMin,
		kGrassWindSpringFrequencyMax, "%.2f Hz", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_spring_frequency_tooltip"),
			"Controls how quickly blades react and rebound. Lower values feel heavier; higher values feel stiffer."));
	ImGui::SliderFloat(T(TKEY("grass_wind_spring_damping"), "Damping Ratio"),
		&settings.grassWindSpringDamping, kGrassWindSpringDampingMin,
		kGrassWindSpringDampingMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_spring_damping_tooltip"),
			"Below one allows a natural rebound; one is critically damped; above one settles without overshoot."));
	ImGui::EndDisabled();

	static constexpr const char* textureSizeLabels[] = { "32", "64", "128", "256", "512", "1024" };
	static constexpr const char* textureSizeKeys[] = {
		"grass_wind_spring_near_texture_size",
		"grass_wind_spring_mid_texture_size",
		"grass_wind_spring_far_texture_size"
	};
	static constexpr const char* textureSizeDefaults[] = {
		"Near Field Texture Size",
		"Mid Field Texture Size",
		"Far Field Texture Size"
	};
	static constexpr const char* distanceKeys[] = {
		"grass_wind_spring_near_distance",
		"grass_wind_spring_mid_distance",
		"grass_wind_spring_far_distance"
	};
	static constexpr const char* distanceDefaults[] = {
		"Near Range End",
		"Mid Range End",
		"Far Range End"
	};
	for (uint32_t index = 0; index < kGrassWindSpringQualityRangeCount; ++index) {
		ImGui::SeparatorText(kGrassWindSpringQualityRangeNames[index].data());
		Util::Combo(T(textureSizeKeys[index], textureSizeDefaults[index]),
			&settings.grassWindSpringQuality[index].textureSize, textureSizeLabels, kGrassWindSpringTextureSizes);
		ImGui::SliderFloat(T(distanceKeys[index], distanceDefaults[index]),
			&settings.grassWindSpringQuality[index].maxDistance, kGrassWindSpringDistanceMin,
			kGrassWindSpringDistanceMax, "%.0f units", ImGuiSliderFlags_AlwaysClamp);
	}
	for (uint32_t index = 1; index < kGrassWindSpringQualityRangeCount; ++index)
		settings.grassWindSpringQuality[index].maxDistance =
			std::max(settings.grassWindSpringQuality[index].maxDistance,
				settings.grassWindSpringQuality[index - 1].maxDistance);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_spring_quality_tooltip"),
			"Each field covers a radial quality range. The next range begins where the previous range ends; grass beyond the far range uses Skyrim's vanilla wind."));

	ImGui::SeparatorText(T(TKEY("grass_wind_flutter"), "Flutter"));
	ImGui::SliderFloat(T(TKEY("grass_wind_sensitivity"), "Flutter Wind Sensitivity"), &settings.grassWindSensitivity,
		kGrassWindSensitivityMin, kGrassWindSensitivityMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_sensitivity_tooltip"), "Scales sampled wind speed before evaluating the low, medium, and high flutter response."));
	ImGui::SliderFloat(T(TKEY("grass_wind_flutter_strength"), "Flutter Strength"), &settings.grassWindFlutterStrength,
		kGrassWindFlutterStrengthMin, kGrassWindFlutterStrengthMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_flutter_strength_tooltip"),
			"Scales both ambient and transient blade flutter. Use Grass Impulse Flutter in Transients to adjust only the transient contribution."));
	ImGui::SliderFloat(T(TKEY("grass_wind_flutter_frequency"), "Flutter Frequency"), &settings.grassWindFlutterFrequency,
		kGrassWindFlutterFrequencyMin, kGrassWindFlutterFrequencyMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_flutter_frequency_tooltip"),
			"Scales Skyrim's flutter waveform across the shared broad and turbulent gust structure."));
	ImGui::SliderFloat(T(TKEY("grass_wind_flutter_gust_influence"), "Flutter Gust Influence"), &settings.grassWindFlutterGustInfluence,
		kGrassWindFlutterGustInfluenceMin, kGrassWindFlutterGustInfluenceMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_flutter_gust_influence_tooltip"),
			"Controls how strongly local peaks and troughs in the traveling gust field modulate flutter."));
	ImGui::SliderFloat(T(TKEY("grass_wind_flutter_wave_scale"), "Flutter Wave Scale"), &settings.grassWindFlutterWaveScale,
		kGrassWindFlutterWaveScaleMin, kGrassWindFlutterWaveScaleMax, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_flutter_wave_scale_tooltip"),
			"Controls the spatial density of traveling flutter waves without changing gust travel distance. Lower values produce broader, more widely spaced waves so nearby grass flutters together; higher values produce smaller, more numerous waves that vary more rapidly across the landscape."));
	ImGui::SliderFloat(T(TKEY("grass_wind_storm_ripple"), "Storm Ripple"), &settings.grassWindStormRipple,
		kGrassWindStormRippleMin, kGrassWindStormRippleMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_storm_ripple_tooltip"),
			"How much ambient flutter is left in a full storm. 1 leaves it unchanged; lower values make storm grass lean with the gusts and ripple less."));
	ImGui::SliderFloat(T(TKEY("grass_wind_storm_wave_speed"), "Storm Wave Speed"), &settings.grassWindStormWaveSpeed,
		kGrassWindStormWaveSpeedMin, kGrassWindStormWaveSpeedMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_storm_wave_speed_tooltip"),
			"How much faster the grass waves move in a full storm. 0 = vanilla speed, 1 = twice as fast, 2 = three times as fast."));
	ImGui::SliderFloat(T(TKEY("grass_wind_storm_wave_variation"), "Storm Wave Variation"), &settings.grassWindStormWaveVariation,
		kGrassWindStormWaveVariationMin, kGrassWindStormWaveVariationMax, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_storm_wave_variation_tooltip"),
			"How irregular storm waves are: random length and height instead of a steady wave. 0 = steady."));
	const char* flutterAmplitudeResponseLabels[]{
		T(TKEY("grass_wind_flutter_amplitude_low"), "Low Wind Flutter (0.1)"),
		T(TKEY("grass_wind_flutter_amplitude_medium"), "Medium Wind Flutter (0.5)"),
		T(TKEY("grass_wind_flutter_amplitude_high"), "High Wind Flutter (1.0)")
	};
	for (uint32_t index = 0; index < settings.grassWindFlutterAmplitudeResponse.size(); ++index)
		ImGui::SliderFloat(flutterAmplitudeResponseLabels[index],
			&settings.grassWindFlutterAmplitudeResponse[index], kGrassWindFlutterAmplitudeResponseMin, kGrassWindFlutterAmplitudeResponseMax,
			"%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_flutter_amplitude_response_tooltip"),
			"Multiplies the existing flutter at low, medium, and high local wind without changing its waveform or gust motion."));
	std::array<double, kGrassWindSpringQualityRangeCount> springMemoryMiB{};
	double totalSpringMemoryMiB = 0.0;
	for (uint32_t index = 0; index < kGrassWindSpringQualityRangeCount; ++index) {
		const uint32_t textureSize = SanitizeGrassWindSpringTextureSize(
			settings.grassWindSpringQuality[index].textureSize);
		springMemoryMiB[index] = static_cast<double>(textureSize) * textureSize *
		                         kGrassWindSpringTextureCount * kGrassWindSpringBytesPerPixel / kBytesPerMiB;
		totalSpringMemoryMiB += springMemoryMiB[index];
	}
	ImGui::SeparatorText(T(TKEY("grass_wind_spring_memory"), "Spring Memory"));
	ImGui::Text("%s: %.2f MiB", T(TKEY("grass_wind_spring_memory_total"), "Estimated GPU memory reserved"), totalSpringMemoryMiB);
	ImGui::Text("%s: %.2f MiB | %s: %.2f MiB | %s: %.2f MiB",
		kGrassWindSpringQualityRangeNames[0].data(), springMemoryMiB[0],
		kGrassWindSpringQualityRangeNames[1].data(), springMemoryMiB[1],
		kGrassWindSpringQualityRangeNames[2].data(), springMemoryMiB[2]);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("grass_wind_spring_memory_tooltip"),
			"Estimate for four RGBA16F textures per field: two response textures and two velocity textures."));

	Util::EndPillTabItem();
	Util::EndPillTabBar();
	ImGui::EndDisabled();
	Util::EndPillTabItem();
}

#undef I18N_KEY_PREFIX
