#include "Features/ScreenSpacePhysicalParticles/NifPath.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SettingsUI.h"
#include "Menu.h"
#include "PhysicalBlood.h"
#include <algorithm>
#include <cmath>
#include <imgui_stdlib.h>
#include <span>

#define I18N_KEY_PREFIX "feature.physical_blood."

namespace UI = ScreenSpacePhysicalParticles::SettingsUI;
namespace NifPath = ScreenSpacePhysicalParticles::NifPath;
namespace Limits = PhysicalBloodLimits;

namespace
{
	struct DistributionUiSpec
	{
		PhysicalBlood::DistributionRange* range;
		const char* name;
		const char* minimumLabel;
		const char* maximumLabel;
		const char* minimumTooltip;
		const char* maximumTooltip;
		Limits::Range bounds;
		float step;
		const char* format;
	};

	bool DrawSteppedSlider(
		const char* a_label,
		float& a_value,
		float a_minimum,
		float a_maximum,
		float a_step,
		const char* a_format)
	{
		if (!ImGui::SliderFloat(
				a_label,
				&a_value,
				a_minimum,
				a_maximum,
				a_format,
				ImGuiSliderFlags_AlwaysClamp)) {
			return false;
		}
		a_value = std::clamp(
			std::round(a_value / a_step) * a_step, a_minimum, a_maximum);
		return true;
	}

	void BeginSettingRow(const char* a_label)
	{
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		UI::Label(a_label);
	}

	template <class... Args>
	void DrawDisabledWrapped(const char* a_format, Args... a_args)
	{
		ImGui::PushTextWrapPos(0.0F);
		ImGui::TextDisabled(a_format, a_args...);
		ImGui::PopTextWrapPos();
	}

	void DrawDistributionEditor(
		const char* a_id,
		std::span<DistributionUiSpec> a_specs,
		std::size_t& a_selectedIndex,
		const char* a_modeTooltip)
	{
		if (a_specs.empty())
			return;
		a_selectedIndex = std::min(a_selectedIndex, a_specs.size() - 1U);
		ImGui::PushID(a_id);
		if (ImGui::BeginTable(
				"##DistributionRangeEditor",
				1,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
					ImGuiTableFlags_RowBg)) {
			BeginSettingRow(T(TKEY("distribution_property"), "Property"));
			if (ImGui::BeginCombo("##Property", a_specs[a_selectedIndex].name)) {
				for (std::size_t index = 0; index < a_specs.size(); ++index) {
					const bool selected = index == a_selectedIndex;
					if (ImGui::Selectable(a_specs[index].name, selected))
						a_selectedIndex = index;
					if (selected)
						ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			Util::AddTooltip(T(
				TKEY("distribution_property_tooltip"),
				"Choose which randomized emission property to shape. Each property stores its own range and distribution."));

			auto& spec = a_specs[a_selectedIndex];
			ImGui::PushID(static_cast<int>(a_selectedIndex));
			BeginSettingRow(spec.minimumLabel);
			DrawSteppedSlider(
				"##Minimum",
				spec.range->minimum,
				spec.bounds.minimum,
				spec.bounds.maximum,
				spec.step,
				spec.format);
			Util::AddTooltip(spec.minimumTooltip);
			BeginSettingRow(spec.maximumLabel);
			DrawSteppedSlider(
				"##Maximum",
				spec.range->maximum,
				spec.bounds.minimum,
				spec.bounds.maximum,
				spec.step,
				spec.format);
			Util::AddTooltip(spec.maximumTooltip);
			if (spec.range->minimum > spec.range->maximum)
				std::swap(spec.range->minimum, spec.range->maximum);

			constexpr std::array modes{
				PhysicalBlood::DistributionMode::kUniform,
				PhysicalBlood::DistributionMode::kNormal,
				PhysicalBlood::DistributionMode::kBiasLow,
				PhysicalBlood::DistributionMode::kBiasHigh
			};
			const std::array labels{
				T(TKEY("distribution_uniform"), "Uniform"),
				T(TKEY("distribution_normal"), "Normal"),
				T(TKEY("distribution_bias_low"), "Bias low"),
				T(TKEY("distribution_bias_high"), "Bias high")
			};
			auto selectedMode = static_cast<std::size_t>(spec.range->distribution);
			if (selectedMode >= modes.size()) {
				selectedMode = 0;
				spec.range->distribution = PhysicalBlood::DistributionMode::kUniform;
			}
			BeginSettingRow(T(TKEY("distribution_mode"), "Distribution"));
			if (ImGui::BeginCombo("##Mode", labels[selectedMode])) {
				for (std::size_t index = 0; index < modes.size(); ++index) {
					const bool selected = index == selectedMode;
					if (ImGui::Selectable(labels[index], selected)) {
						spec.range->distribution = modes[index];
						selectedMode = index;
					}
					if (selected)
						ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			Util::AddTooltip(a_modeTooltip);
			ImGui::PopID();
			ImGui::EndTable();
		}
		ImGui::PopID();
	}
}

void PhysicalBlood::DrawSettings()
{
	ImGui::PushTextWrapPos(0);
	if (UI::Checkbox(T(TKEY("enable"), "Enable physical blood"), &settings.enabled)) {
		hookFeatureEnabled.store(settings.enabled, std::memory_order_release);
		RefreshWeaponTrailActivationGate();
		if (!settings.enabled)
			runtimeResetPending.store(true, std::memory_order_release);
	}
	ImGui::BeginDisabled(!settings.enabled);
	const auto sharedCapacity =
		ScreenSpacePhysicalParticles::Core::ParticleRuntime::GetSingleton().Capacity();
	DrawDisabledWrapped(
		T(TKEY("gpu_pool"), "Shared GPU pool: %u particles"),
		sharedCapacity);
	static int page = 0;
	const std::array pages{
		T(TKEY("sources"), "Nif Hijacking"),
		T(TKEY("weapon_blood_trails"), "Blood trails"),
		T(TKEY("appearance_physics"), "Appearance & physics"),
		T(TKEY("water_dispersion"), "Water blood droplet"),
		T(TKEY("water_death_blood"), "Water death blood"),
		UI::DeveloperPage(T(TKEY("diagnostics"), "Diagnostics"))
	};
	UI::Pages("##PhysicalBloodSettings", page, pages);

	if (page == 0) {
		DrawNifHijackingPage();
	}
	if (page == 1) {
		DrawBloodTrailsPage();
	}
	if (page == 2) {
		DrawAppearancePhysicsPage();
	}
	if (page == 3) {
		DrawWaterDispersionPage();
	}
	if (page == 4) {
		DrawWaterDeathPage();
	}
	if (page == 5) {
		DrawDiagnosticsPage();
	}
	ImGui::PopTextWrapPos();
	ImGui::EndDisabled();
}

void PhysicalBlood::DrawNifHijackingPage()
{
	const auto currentProfiles = LoadBloodMeshProfiles();
	BloodMeshProfileList profiles = currentProfiles ? *currentProfiles : BloodMeshProfileList{};
	auto selectedIndex = selectedBloodMeshProfileIndex;
	auto hijackingEnabled = settings.hijackBloodMeshes;
	if (!profiles.empty())
		selectedIndex = std::min(selectedIndex, profiles.size() - 1);

	DrawNifProfileList(profiles, selectedIndex, hijackingEnabled);
	DrawNifProfileDetails(profiles, selectedIndex);

	selectedBloodMeshProfileIndex = selectedIndex;
	settings.hijackBloodMeshes = hijackingEnabled;
	if (!currentProfiles || profiles != *currentProfiles)
		PublishBloodMeshProfiles(std::move(profiles));
	hookNifHijackingEnabled.store(hijackingEnabled, std::memory_order_release);
}

void PhysicalBlood::DrawNifProfileList(BloodMeshProfileList& profiles, std::size_t& selectedIndex, bool& hijackingEnabled)
{
	UI::Checkbox(T(TKEY("enable_nif_hijacking"), "Enable NIF hijacking"), &hijackingEnabled);
	std::size_t activeProfiles = 0;
	std::size_t nifProfiles = 0;
	std::size_t suppressedProfiles = 0;
	for (const auto& profile : profiles) {
		++nifProfiles;
		activeProfiles += profile.enabled;
		suppressedProfiles += profile.enabled && profile.suppressOriginal;
	}
	DrawDisabledWrapped(T(TKEY("nif_profile_summary"), "%zu/%zu active | %zu hide original"),
		hijackingEnabled ? activeProfiles : 0, nifProfiles,
		hijackingEnabled ? suppressedProfiles : 0);
	const auto selectedLabel = profiles.empty() ?
	                               std::string(T(TKEY("no_profiles"), "No profiles")) :
	                               std::string(NifPath::Filename(profiles[selectedIndex].modelPath));
	const auto* addProfileLabel = addingBloodMeshProfile ?
	                                  T(TKEY("cancel_add"), "Cancel add") :
	                                  T(TKEY("add_nif"), "Add NIF");
	const float availableProfileWidth = ImGui::GetContentRegionAvail().x;
	const float addProfileButtonWidth =
		ImGui::CalcTextSize(addProfileLabel).x + ImGui::GetStyle().FramePadding.x * 2.0F;
	constexpr float minimumInlineEditorWidth = 180.0F;
	const bool profileControlsInline = availableProfileWidth >=
	                                   addProfileButtonWidth +
	                                       ImGui::GetStyle().ItemSpacing.x +
	                                       minimumInlineEditorWidth;
	ImGui::SetNextItemWidth(profileControlsInline ?
								availableProfileWidth - addProfileButtonWidth -
									ImGui::GetStyle().ItemSpacing.x :
								-FLT_MIN);
	if (ImGui::BeginCombo("##BloodMeshProfile", selectedLabel.c_str())) {
		for (std::size_t index = 0; index < profiles.size(); ++index) {
			auto& profile = profiles[index];
			ImGui::PushID(static_cast<int>(index));
			const auto label = std::string(NifPath::Filename(profile.modelPath));
			const bool isSelected = index == selectedIndex;
			if (ImGui::Selectable(label.c_str(), isSelected))
				selectedIndex = index;
			Util::AddTooltip(profile.modelPath.c_str());
			if (isSelected)
				ImGui::SetItemDefaultFocus();
			ImGui::PopID();
		}
		ImGui::EndCombo();
	}
	if (profileControlsInline)
		ImGui::SameLine();
	if (ImGui::Button(addProfileLabel)) {
		addingBloodMeshProfile = !addingBloodMeshProfile;
		pendingBloodMeshPath.clear();
		bloodMeshProfileMessage.clear();
	}

	if (!profiles.empty()) {
		if (ImGui::Button(T(TKEY("remove_nif"), "Delete selected NIF"))) {
			profiles.erase(profiles.begin() + static_cast<std::ptrdiff_t>(selectedIndex));
			selectedIndex = profiles.empty() ? 0 : std::min(selectedIndex, profiles.size() - 1);
			bloodMeshProfileMessage.clear();
		}
	}

	if (addingBloodMeshProfile) {
		const auto* addLabel = T(TKEY("add"), "Add");
		const float availablePathWidth = ImGui::GetContentRegionAvail().x;
		const float addButtonWidth =
			ImGui::CalcTextSize(addLabel).x + ImGui::GetStyle().FramePadding.x * 2.0F;
		const bool pathControlsInline = availablePathWidth >=
		                                addButtonWidth + ImGui::GetStyle().ItemSpacing.x +
		                                    minimumInlineEditorWidth;
		ImGui::SetNextItemWidth(pathControlsInline ?
									availablePathWidth - addButtonWidth -
										ImGui::GetStyle().ItemSpacing.x :
									-FLT_MIN);
		const bool submitted = ImGui::InputTextWithHint(
			"##NewBloodMeshPath",
			T(TKEY("new_nif_path_hint"), "NIF filename or relative path (for example Effects\\MyBlood.nif)"),
			&pendingBloodMeshPath,
			ImGuiInputTextFlags_EnterReturnsTrue);
		if (pathControlsInline)
			ImGui::SameLine();
		const auto addButtonLabel = std::format("{}##BloodMesh", addLabel);
		if (ImGui::Button(addButtonLabel.c_str()) || submitted) {
			auto normalized = NifPath::Normalize(pendingBloodMeshPath);
			const auto matchMode = normalized.contains('\\') ? NifMatchMode::kExactPath : NifMatchMode::kFilename;
			if (matchMode == NifMatchMode::kFilename)
				normalized = std::string(NifPath::Filename(normalized));

			const bool duplicate = std::ranges::any_of(profiles, [&](const auto& a_profile) {
				return a_profile.matchMode == matchMode && a_profile.modelPath == normalized;
			});
			if (!IsValidNifPath(normalized)) {
				bloodMeshProfileMessage = T(TKEY("error_invalid_nif_path"), "Enter a valid .nif filename or path (maximum 260 characters).");
				bloodMeshProfileMessageIsError = true;
			} else if (duplicate) {
				bloodMeshProfileMessage = T(TKEY("error_duplicate_nif"), "That NIF match already has a profile.");
				bloodMeshProfileMessageIsError = true;
			} else if (nifProfiles >= kMaxBloodMeshProfiles) {
				bloodMeshProfileMessage = T(TKEY("error_profile_limit"), "The 64-profile safety limit has been reached.");
				bloodMeshProfileMessageIsError = true;
			} else {
				BloodMeshProfile profile{};
				profile.modelPath = std::move(normalized);
				profile.matchMode = matchMode;
				profile.emission = profiles.empty() ? settings.defaultEmission : profiles[selectedIndex].emission;
				profiles.push_back(std::move(profile));
				selectedIndex = profiles.size() - 1;
				pendingBloodMeshPath.clear();
				addingBloodMeshProfile = false;
				bloodMeshProfileMessage = T(TKEY("custom_profile_added"), "Custom NIF profile added.");
				bloodMeshProfileMessageIsError = false;
			}
		}
		DrawDisabledWrapped("%s", T(TKEY("nif_match_help"), "Filenames match in any folder; paths match that exact relative mesh path."));
	}
	if (!bloodMeshProfileMessage.empty()) {
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		const auto color = bloodMeshProfileMessageIsError ? palette.Error : palette.SuccessColor;
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(color, "%s", bloodMeshProfileMessage.c_str());
		ImGui::PopTextWrapPos();
	}
}

void PhysicalBlood::DrawNifProfileDetails(BloodMeshProfileList& profiles, std::size_t& selectedIndex)
{
	if (!profiles.empty()) {
		selectedIndex = std::min(selectedIndex, profiles.size() - 1);
		auto& profile = profiles[selectedIndex];
		ImGui::PushID(static_cast<int>(selectedIndex));
		ImGui::Separator();
		ImGui::TextWrapped("%s", profile.modelPath.c_str());
		UI::Checkbox(T(TKEY("profile_enabled"), "Enabled"), &profile.enabled);
		UI::Checkbox(T(TKEY("do_not_spawn_original"), "Do not spawn original mesh"), &profile.suppressOriginal);

		auto& emission = profile.emission;
		if (ImGui::BeginTable(
				"BloodMeshProfileParameters",
				1,
				ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
			BeginSettingRow(T(TKEY("particles_per_hit"), "Particles per hit"));
			ImGui::SliderInt("##ParticlesPerHit", &emission.particlesPerHit, Limits::kParticlesPerHit.minimum, Limits::kParticlesPerHit.maximum);
			Util::AddTooltip(T(TKEY("particles_per_hit_tooltip"), "Number of droplets emitted when this NIF is intercepted."));
			BeginSettingRow(T(TKEY("ribbons_per_hit"), "Ribbons per hit"));
			ImGui::SliderInt("##RibbonsPerHit", &emission.ribbonsPerHit, Limits::kRibbonsPerHit.minimum, Limits::kRibbonsPerHit.maximum);
			Util::AddTooltip(T(TKEY("ribbons_per_hit_tooltip"), "Number of blood ribbons emitted beside the droplets, none without droplets. Zero leaves only droplets."));
			ImGui::EndTable();
		}

		ImGui::SeparatorText(T(TKEY("random_ranges_and_distributions"), "Random ranges and distributions"));
		std::array distributionSpecs{
			DistributionUiSpec{
				&emission.initialSpeed,
				T(TKEY("initial_speed"), "Initial speed"),
				T(TKEY("initial_speed_min"), "Initial speed low (5%)"),
				T(TKEY("initial_speed_max"), "Initial speed high (95%)"),
				T(TKEY("initial_speed_min_tooltip"), "5th percentile of launch speed."),
				T(TKEY("initial_speed_max_tooltip"), "95th percentile of launch speed."),
				Limits::kInitialSpeed,
				10.0F,
				"%.0f" },
			DistributionUiSpec{
				&emission.horizontalAngleDegrees,
				T(TKEY("horizontal_angle"), "Horizontal angle"),
				T(TKEY("horizontal_angle_min"), "Horizontal angle low (5%)"),
				T(TKEY("horizontal_angle_max"), "Horizontal angle high (95%)"),
				T(TKEY("horizontal_angle_min_tooltip"), "5th percentile of the horizontal angle relative to the hit vector."),
				T(TKEY("horizontal_angle_max_tooltip"), "95th percentile of the horizontal angle relative to the hit vector."),
				Limits::kAngleDegrees,
				0.5F,
				T(TKEY("signed_degrees_format"), "%+.1f deg") },
			DistributionUiSpec{
				&emission.verticalAngleDegrees,
				T(TKEY("vertical_angle"), "Vertical angle"),
				T(TKEY("vertical_angle_min"), "Vertical angle low (5%)"),
				T(TKEY("vertical_angle_max"), "Vertical angle high (95%)"),
				T(TKEY("vertical_angle_min_tooltip"), "5th percentile of the vertical angle relative to the hit vector."),
				T(TKEY("vertical_angle_max_tooltip"), "95th percentile of the vertical angle relative to the hit vector."),
				Limits::kAngleDegrees,
				0.5F,
				T(TKEY("signed_degrees_format"), "%+.1f deg") },
			DistributionUiSpec{
				&emission.particleLifetime,
				T(TKEY("droplet_lifetime"), "Droplet lifetime"),
				T(TKEY("droplet_lifetime_min"), "Droplet lifetime min"),
				T(TKEY("droplet_lifetime_max"), "Droplet lifetime max"),
				T(TKEY("droplet_lifetime_min_tooltip"), "Minimum airborne lifetime. Settled splats use Splat lifetime."),
				T(TKEY("droplet_lifetime_max_tooltip"), "Maximum airborne lifetime. Settled splats use Splat lifetime."),
				Limits::kParticleLifetime,
				0.05F,
				T(TKEY("seconds_2_format"), "%.2f s") },
			DistributionUiSpec{
				&emission.particleSize,
				T(TKEY("droplet_size"), "Droplet size"),
				T(TKEY("droplet_size_min"), "Droplet size min"),
				T(TKEY("droplet_size_max"), "Droplet size max"),
				T(TKEY("droplet_size_min_tooltip"), "Minimum radius of a new droplet."),
				T(TKEY("droplet_size_max_tooltip"), "Maximum radius of a new droplet."),
				Limits::kParticleSize,
				0.1F,
				"%.1f" }
		};
		DrawDistributionEditor(
			"SourceDistributions",
			distributionSpecs,
			selectedEmissionDistributionIndex,
			T(
				TKEY("distribution_mode_tooltip"),
				"Uniform spreads values evenly; Normal favors the center; Bias favors one end. Speed and angle tails can exceed the 5th/95th percentile anchors."));

		if (ImGui::Button(T(TKEY("reset_profile"), "Reset profile"))) {
			profile.enabled = true;
			profile.suppressOriginal = true;
			profile.emission = {};
			bloodMeshProfileMessage = T(TKEY("profile_reset_message"), "Profile restored to Physical Blood defaults.");
			bloodMeshProfileMessageIsError = false;
		}
		ImGui::PopID();
	}
}

void PhysicalBlood::DrawBloodTrailsPage()
{
	bool activationGateChanged = UI::Checkbox(
		T(TKEY("enable_weapon_blood_trails"), "Enable blood trails"),
		&settings.weaponTrailsEnabled);
	Util::AddTooltip(T(
		TKEY("enable_weapon_blood_trails_tooltip"),
		"Emits droplets from the attacking weapon or limb after a hit on a bleeding target."));
	if (settings.weaponTrailsEnabled && trailShaderCompileFailed) {
		ImGui::PushTextWrapPos(0.0F);
		ImGui::TextColored(
			{ 1.0F, 0.35F, 0.30F, 1.0F },
			"%s",
			T(TKEY("weapon_trail_shader_failed"), "Blood trail shader failed to compile. Restart to retry."));
		ImGui::PopTextWrapPos();
	}

	DrawDisabledWrapped("Appearance: global opacity %.2f", settings.opacity);

	if (ImGui::BeginTable(
			"WeaponBloodTrailPrimary",
			1,
			ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
				ImGuiTableFlags_RowBg)) {
		BeginSettingRow(T(TKEY("weapon_trail_droplets_per_unit"), "Droplets per unit distance"));
		activationGateChanged |= DrawSteppedSlider(
			"##WeaponTrailDropletsPerUnit",
			settings.weaponTrailDropletsPerUnit,
			Limits::kWeaponTrailDropletsPerUnit.minimum,
			Limits::kWeaponTrailDropletsPerUnit.maximum,
			0.01F,
			"%.2f");
		Util::AddTooltip(T(
			TKEY("weapon_trail_droplets_per_unit_tooltip"),
			"Droplets per unit of attack-tip travel. Zero disables emission."));
		BeginSettingRow(T(TKEY("weapon_trail_ribbons_per_unit"), "Ribbons per unit distance"));
		DrawSteppedSlider(
			"##WeaponTrailRibbonsPerUnit",
			settings.weaponTrailRibbonsPerUnit,
			Limits::kWeaponTrailRibbonsPerUnit.minimum,
			Limits::kWeaponTrailRibbonsPerUnit.maximum,
			0.0025F,
			"%.4f");
		Util::AddTooltip(T(
			TKEY("weapon_trail_ribbons_per_unit_tooltip"),
			"Blood ribbons per unit of attack-tip travel, beside the droplets, none without droplets. Zero leaves only droplets."));
		BeginSettingRow(T(TKEY("weapon_trail_duration"), "Trail duration"));
		DrawSteppedSlider(
			"##WeaponTrailDuration",
			settings.weaponTrailDuration,
			Limits::kWeaponTrailDuration.minimum,
			Limits::kWeaponTrailDuration.maximum,
			0.01F,
			T(TKEY("seconds_2_format"), "%.2f s"));
		Util::AddTooltip(T(
			TKEY("weapon_trail_duration_tooltip"),
			"Trail duration after a hit. Another hit refreshes it."));
		ImGui::EndTable();
	}

	if (settings.weaponTrailsEnabled && settings.weaponTrailDropletsPerUnit <= 0.0F) {
		ImGui::TextColored(
			globals::menu->GetTheme().StatusPalette.Warning,
			"%s",
			T(TKEY("weapon_trail_zero_density_warning"), "No droplets will spawn until droplets per unit distance is above zero."));
	}
	if (settings.weaponTrailsEnabled && settings.weaponTrailLength <= 0.0F) {
		ImGui::TextColored(
			globals::menu->GetTheme().StatusPalette.Warning,
			"%s",
			T(TKEY("weapon_trail_zero_length_warning"), "No droplets will spawn until emitting segment length is above zero."));
	}

	if (ImGui::BeginTable(
			"WeaponBloodTrailAdvanced",
			1,
			ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
				ImGuiTableFlags_RowBg)) {
		BeginSettingRow(T(TKEY("weapon_trail_length"), "Emitting segment length"));
		activationGateChanged |= DrawSteppedSlider(
			"##WeaponTrailLength",
			settings.weaponTrailLength,
			Limits::kWeaponTrailLength.minimum,
			Limits::kWeaponTrailLength.maximum,
			1.0F,
			"%.0f");
		Util::AddTooltip(T(
			TKEY("weapon_trail_length_tooltip"),
			"Emitting length measured inward from the weapon or attack-capsule tip."));
		BeginSettingRow(T(TKEY("weapon_trail_inheritance"), "Velocity inheritance"));
		DrawSteppedSlider(
			"##WeaponTrailInheritance",
			settings.weaponTrailVelocityInheritance,
			Limits::kWeaponTrailVelocityInheritance.minimum,
			Limits::kWeaponTrailVelocityInheritance.maximum,
			0.01F,
			"%.2f");
		Util::AddTooltip(T(
			TKEY("weapon_trail_inheritance_tooltip"),
			"Fraction of weapon or limb velocity inherited by droplets."));
		BeginSettingRow(T(TKEY("weapon_trail_blade_bias"), "Segment position bias"));
		DrawSteppedSlider(
			"##WeaponTrailBladeBias",
			settings.weaponTrailBladeBias,
			Limits::kWeaponTrailBladeBias.minimum,
			Limits::kWeaponTrailBladeBias.maximum,
			0.05F,
			"%+.2f");
		Util::AddTooltip(T(
			TKEY("weapon_trail_blade_bias_tooltip"),
			"Moves droplet origins toward the segment base at -1 or toward its tip at +1."));
		ImGui::EndTable();
	}

	ImGui::SeparatorText(T(TKEY("weapon_trail_droplet_ranges"), "Droplet ranges and distributions"));
	std::array distributionSpecs{
		DistributionUiSpec{
			&settings.weaponTrailParticleLifetime,
			T(TKEY("droplet_lifetime"), "Droplet lifetime"),
			T(TKEY("droplet_lifetime_min"), "Droplet lifetime min"),
			T(TKEY("droplet_lifetime_max"), "Droplet lifetime max"),
			T(TKEY("droplet_lifetime_min_tooltip"), "Minimum airborne lifetime. Settled splats use Splat lifetime."),
			T(TKEY("droplet_lifetime_max_tooltip"), "Maximum airborne lifetime. Settled splats use Splat lifetime."),
			Limits::kParticleLifetime,
			0.05F,
			T(TKEY("seconds_2_format"), "%.2f s") },
		DistributionUiSpec{
			&settings.weaponTrailParticleSize,
			T(TKEY("droplet_size"), "Droplet size"),
			T(TKEY("droplet_size_min"), "Droplet size min"),
			T(TKEY("droplet_size_max"), "Droplet size max"),
			T(TKEY("droplet_size_min_tooltip"), "Minimum radius of a new droplet."),
			T(TKEY("droplet_size_max_tooltip"), "Maximum radius of a new droplet."),
			Limits::kParticleSize,
			0.1F,
			"%.1f" }
	};
	DrawDistributionEditor(
		"WeaponTrailDistributions",
		distributionSpecs,
		selectedTrailEmissionDistributionIndex,
		T(
			TKEY("weapon_trail_distribution_mode_tooltip"),
			"Uniform spreads values evenly; Normal favors the center; Bias favors one end."));

	if (UI::DeveloperMode() && ImGui::TreeNodeEx(T(TKEY("weapon_trail_diagnostics"), "Diagnostics"))) {
		ImGui::Text(
			T(TKEY("weapon_trail_active_count"), "Active trails: %u / %u"),
			trailDiagnostics.activeTrails,
			static_cast<std::uint32_t>(kMaxActiveWeaponTrails));
		ImGui::Text(
			T(TKEY("weapon_trail_queued_segment_count"), "Queued curve segments: %u"),
			trailDiagnostics.queuedSegments);
		ImGui::Text(
			T(TKEY("weapon_trail_dropped_activations"), "Dropped activation requests: %u"),
			trailDiagnostics.droppedActivations);
		ImGui::TreePop();
	}
	if (activationGateChanged)
		RefreshWeaponTrailActivationGate();
}

void PhysicalBlood::DrawAppearancePhysicsPage()
{
	int limit = static_cast<int>(settings.maximumParticles);
	if (UI::SliderInt(T(TKEY("maximum_particles"), "Maximum live blood droplets"), &limit, 0,
			ScreenSpacePhysicalParticles::Core::ParticleRuntime::kMaximumCapacity,
			limit == 0 ? T(TKEY("global_capacity"), "Global capacity") : "%d", ImGuiSliderFlags_AlwaysClamp))
		settings.maximumParticles = static_cast<std::uint32_t>(limit);
	Util::AddTooltip(T(TKEY("maximum_particles_tooltip"), "Droplet limit shared by NIF bursts and trails. Zero uses SSPP capacity."));

	ImGui::Separator();
	if (UI::Checkbox(T(TKEY("block_body_decals"), "Block body decals"), &settings.suppressBodyDecals))
		hookSuppressBodyDecals.store(settings.suppressBodyDecals);
	Util::AddTooltip(T(TKEY("block_body_decals_tooltip"), "Block new vanilla blood decals on actors and their armor."));
	if (UI::Checkbox(T(TKEY("block_mesh_decals"), "Block mesh decals"), &settings.suppressMeshDecals))
		hookSuppressMeshDecals.store(settings.suppressMeshDecals);
	Util::AddTooltip(T(TKEY("block_mesh_decals_tooltip"), "Block new vanilla blood decals on ground, walls, and objects."));
	if (UI::SliderFloat(T(TKEY("reverse_spray_fraction"), "Reverse spray fraction"), &settings.reverseSprayFraction, Limits::kUnitFraction.minimum, Limits::kUnitFraction.maximum, "%.2f"))
		hookReverseSprayFraction.store(settings.reverseSprayFraction);
	Util::AddTooltip(T(TKEY("reverse_spray_fraction_tooltip"), "Fraction of NIF blood emitted backwards. Keeps the total particle count."));
	if (ImGui::BeginTable(
			"PhysicalBloodPhysics",
			1,
			ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
				ImGuiTableFlags_RowBg)) {
		BeginSettingRow(T(TKEY("gravity"), "Gravity"));
		ImGui::SliderFloat("##Gravity", &settings.gravity, Limits::kGravity.minimum, Limits::kGravity.maximum, "%.0f");
		Util::AddTooltip(T(TKEY("gravity_tooltip"), "Downward acceleration in world units per second squared."));
		BeginSettingRow(T(TKEY("drag"), "Drag"));
		ImGui::SliderFloat("##Drag", &settings.drag, Limits::kDrag.minimum, Limits::kDrag.maximum, "%.2f");
		Util::AddTooltip(T(TKEY("drag_tooltip"), "Air resistance. Higher values shorten the spray trajectory."));
		BeginSettingRow(T(TKEY("velocity_stretch"), "Velocity stretch"));
		ImGui::SliderFloat("##VelocityStretch", &settings.velocityStretch, Limits::kVelocityStretch.minimum, Limits::kVelocityStretch.maximum, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T(TKEY("velocity_stretch_tooltip"), "Maximum droplet length at high speed. 1x = no stretch."));
		BeginSettingRow(T(TKEY("actor_coating_lifetime"), "Character blood fade time"));
		ImGui::SliderFloat("##ActorCoatingLifetime", &settings.actorCoatingLifetime, Limits::kActorCoatingLifetime.minimum, Limits::kActorCoatingLifetime.maximum, "%.0f s");
		Util::AddTooltip(T(TKEY("actor_coating_lifetime_tooltip"), "Time to fade into a persistent dry stain. Washing removes it. Zero disables fading."));
		BeginSettingRow(T(TKEY("splat_lifetime"), "Splat lifetime"));
		ImGui::SliderFloat("##SplatLifetime", &settings.splatLifetime, Limits::kSplatLifetime.minimum, Limits::kSplatLifetime.maximum, T(TKEY("seconds_1_format"), "%.1f s"));
		Util::AddTooltip(T(TKEY("splat_lifetime_tooltip"), "Surface splat lifetime. Splats darken as they dry and fade faster in rain."));
		BeginSettingRow(T(TKEY("rain_wash_multiplier"), "Rain wash speed"));
		ImGui::SliderFloat("##RainWashMultiplier", &settings.rainWashMultiplier, Limits::kRainWashMultiplier.minimum, Limits::kRainWashMultiplier.maximum, "%.1fx");
		Util::AddTooltip(T(TKEY("rain_wash_multiplier_tooltip"), "Splat aging speed in full rain. 1x disables accelerated washing."));
		BeginSettingRow(T(TKEY("opacity"), "Opacity"));
		if (ImGui::SliderFloat("##Opacity", &settings.opacity, Limits::kOpacity.minimum, Limits::kOpacity.maximum, "%.2f"))
			hookOpacity.store(settings.opacity, std::memory_order_release);
		Util::AddTooltip(T(TKEY("opacity_tooltip"), "Opacity of droplets and splats; also scales pigment deposited in water."));
		BeginSettingRow(T(TKEY("maximum_splats"), "Maximum blood splats"));
		ImGui::SliderInt(
			"##MaximumBloodSplats",
			&maximumSplatsDraft,
			kMinimumOwnedSplatCapacity,
			kMaximumOwnedSplatCapacity,
			"%d",
			ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
		const bool commitSplatCapacity = ImGui::IsItemDeactivatedAfterEdit();
		Util::AddTooltip(T(
			TKEY("maximum_splats_tooltip"),
			"Maximum surface splats. Increasing it uses more VRAM. Changing it clears current splats."));
		if (commitSplatCapacity) {
			constexpr std::int32_t capacityStep = 1024;
			maximumSplatsDraft = std::clamp(
				((maximumSplatsDraft + capacityStep / 2) / capacityStep) * capacityStep,
				kMinimumOwnedSplatCapacity,
				kMaximumOwnedSplatCapacity);
			settings.maximumSplats = maximumSplatsDraft;
		}
		ImGui::EndTable();
	}
	const auto displayedCapacity = allocatedOwnedSplatCapacity != 0U ?
	                                   allocatedOwnedSplatCapacity :
	                                   static_cast<std::uint32_t>(settings.maximumSplats);
	DrawDisabledWrapped(
		T(TKEY("splat_storage_status"), "Allocated: %u splats | %.1f MiB"),
		displayedCapacity,
		static_cast<double>(displayedCapacity) * sizeof(OwnedSplatGPU) /
			(1024.0 * 1024.0));
}

void PhysicalBlood::DrawWaterDispersionPage()
{
	if (ImGui::BeginTable(
			"PhysicalBloodWater",
			1,
			ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH |
				ImGuiTableFlags_RowBg)) {
		BeginSettingRow(T(TKEY("water_update_rate"), "Simulation update rate"));
		DrawSteppedSlider("##WaterUpdateRate", settings.waterUpdateRate, Limits::kWaterUpdateRate.minimum, Limits::kWaterUpdateRate.maximum, 5.0F, T(TKEY("hz_format"), "%.0f Hz"));
		Util::AddTooltip(T(TKEY("water_update_rate_tooltip"), "Water-blood simulation updates per second."));
		BeginSettingRow(T(TKEY("flow_speed"), "Flow speed"));
		ImGui::SliderFloat("##WaterFlowSpeed", &settings.waterFlowSpeed, Limits::kWaterFlowSpeed.minimum, Limits::kWaterFlowSpeed.maximum, "%.0f");
		Util::AddTooltip(T(TKEY("flow_speed_tooltip"), "Water-blood drift speed at full flowmap strength."));
		BeginSettingRow(T(TKEY("diffusion"), "Diffusion"));
		ImGui::SliderFloat("##WaterDiffusion", &settings.waterDiffusion, Limits::kUnitFraction.minimum, Limits::kUnitFraction.maximum, "%.2f");
		Util::AddTooltip(T(TKEY("diffusion_tooltip"), "Rate of blood spreading through water."));
		BeginSettingRow(T(TKEY("water_mixing_time"), "Mixing time"));
		DrawSteppedSlider("##WaterMixingTime", settings.waterMixingTime, Limits::kWaterMixingTime.minimum, Limits::kWaterMixingTime.maximum, 0.05F, T(TKEY("seconds_2_format"), "%.2f s"));
		Util::AddTooltip(T(TKEY("water_mixing_time_tooltip"), "Time fresh pigment stays concentrated before diffusing."));
		BeginSettingRow(T(TKEY("dissipation"), "Dissipation"));
		ImGui::SliderFloat("##WaterDissipation", &settings.waterDissipation, Limits::kUnitFraction.minimum, Limits::kUnitFraction.maximum, "%.2f");
		Util::AddTooltip(T(TKEY("dissipation_tooltip"), "Rate at which blood density fades from water."));
		BeginSettingRow(T(TKEY("initial_water_size_multiplier"), "Initial size multiplier"));
		DrawSteppedSlider("##WaterImpactSize", settings.waterImpactSizeMultiplier, Limits::kWaterImpactSizeMultiplier.minimum, Limits::kWaterImpactSizeMultiplier.maximum, 0.1F, T(TKEY("multiplier_format"), "%.1fx"));
		Util::AddTooltip(T(TKEY("initial_water_size_multiplier_tooltip"), "Initial water stain size relative to the impacting droplet."));
		BeginSettingRow(T(TKEY("initial_cloud_strength"), "Initial cloud strength"));
		DrawSteppedSlider("##WaterImpactStrength", settings.waterImpactStrength, Limits::kWaterImpactStrength.minimum, Limits::kWaterImpactStrength.maximum, 0.05F, "%.2f");
		Util::AddTooltip(T(TKEY("initial_cloud_strength_tooltip"), "Pigment per impact. Higher values create darker clouds."));
		BeginSettingRow(T(TKEY("water_opacity"), "Water-blood opacity"));
		DrawSteppedSlider("##WaterOpacity", settings.waterOpacity, Limits::kUnitFraction.minimum, Limits::kUnitFraction.maximum, 0.01F, "%.2f");
		Util::AddTooltip(T(TKEY("water_opacity_tooltip"), "Maximum opacity of blood in water."));
		ImGui::EndTable();
	}
}

void PhysicalBlood::DrawWaterDeathPage()
{
	if (UI::Checkbox(T(TKEY("water_death_enabled"), "Enable water death blood"), &settings.waterDeathEnabled))
		hookWaterDeathEnabled.store(settings.waterDeathEnabled, std::memory_order_release);
	Util::AddTooltip(T(TKEY("water_death_enabled_tooltip"), "Recent corpses release blood while submerged. Tracks up to 32 bodies."));
	ImGui::BeginDisabled(!settings.waterDeathEnabled);
	UI::SliderFloat(T(TKEY("water_death_duration"), "Tracking window"), &settings.waterDeathDuration, Limits::kWaterDeathDuration.minimum, Limits::kWaterDeathDuration.maximum, "%.1f s");
	Util::AddTooltip(T(TKEY("water_death_duration_tooltip"), "Tracking duration from death, in unpaused game seconds."));
	UI::SliderFloat(T(TKEY("water_death_rate"), "Pigment per second"), &settings.waterDeathRate, Limits::kWaterDeathRate.minimum, Limits::kWaterDeathRate.maximum, "%.0f /s");
	Util::AddTooltip(T(TKEY("water_death_rate_tooltip"), "Pigment released per second underwater. One unit equals one opaque droplet."));
	UI::SliderFloat(T(TKEY("water_death_spread"), "Stain radius"), &settings.waterDeathSpread, Limits::kWaterDeathSpread.minimum, Limits::kWaterDeathSpread.maximum, "%.1f");
	Util::AddTooltip(T(TKEY("water_death_spread_tooltip"), "Water stain radius around the body, in world units."));
	ImGui::EndDisabled();
	const auto tracked = std::ranges::count_if(recentDeaths, [](const auto& entry) { return bool(entry.actor); });
	DrawDisabledWrapped(T(TKEY("water_death_active"), "Tracked recent deaths: %zu / %zu"), static_cast<std::size_t>(tracked), kMaxRecentDeaths);
}

void PhysicalBlood::DrawDiagnosticsPage()
{
	static int burstCount = 256;
	UI::SliderInt(T(TKEY("diagnostic_burst_count"), "Burst particles"), &burstCount, 1, static_cast<int>(PhysicalBlood::kMaximumDiagnosticBurst));
	ImGui::BeginDisabled(!sharedEmissionReady.load(std::memory_order_acquire));
	if (ImGui::Button(T(TKEY("diagnostic_burst"), "Emit blood forward")))
		EmitDiagnosticBurst(static_cast<std::uint32_t>(burstCount));
	Util::AddTooltip(T(TKEY("diagnostic_burst_tooltip"), "Emits at chest height along the player's heading using the default blood profile."));
	ImGui::EndDisabled();
}

#undef I18N_KEY_PREFIX
