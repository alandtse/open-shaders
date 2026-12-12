#include "EnvironmentalFields.h"
#include "GameForceSources.h"
#include "ParticleWind.h"

#include "Features/Wind/Wind.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/MathUtils.h"
#include "Utils/UI.h"

#include "../Utils/SettingsUI.h"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace UI = ScreenSpacePhysicalParticles::SettingsUI;

namespace
{
	constexpr float kDebugEmitterChestHeightUnits = 90.0F;
	constexpr float kMinimumKinematicViscosity = 0.000001F;
}

namespace ScreenSpacePhysicalParticles
{
	EnvironmentalFields& EnvironmentalFields::GetSingleton() noexcept
	{
		static EnvironmentalFields instance;
		return instance;
	}

	void EnvironmentalFields::SetupResources()
	{
		voxels.SetupResources();
		WindField::GetSingleton().SetupResources();
	}

	void EnvironmentalFields::ResetWorld()
	{
		ParticleWind::GetSingleton().Clear();
		weapons.Reset();
		GameForceSources::GetSingleton().Reset();
		voxels.Reset();
		WindField::GetSingleton().Reset();
		WindField::GetSingleton().SetAmbientWind({});
		debugEmitter = {};
	}

	void EnvironmentalFields::Reset() noexcept
	{
		ParticleWind::GetSingleton().Clear();
		resetPending.store(true, std::memory_order_release);
	}

	void EnvironmentalFields::UpdateDebugEmitter(RE::PlayerCharacter& a_player)
	{
		auto& field = WindField::GetSingleton();
		if (!debugEmitterEnabled.load(std::memory_order_acquire) || !field.settings.enabled) {
			if (debugEmitter.Valid())
				field.RemoveForceEmitter(debugEmitter);
			debugEmitter = {};
			return;
		}
		const auto position = a_player.GetPosition();
		const float yaw = a_player.GetAngleZ();
		const float pitch = debugPitch * (std::numbers::pi_v<float> / 180.0F);
		const float horizontal = std::cos(pitch) * debugStrength;
		WindField::Emitter emitter{};
		emitter.position = float3{ position.x, position.y, position.z + kDebugEmitterChestHeightUnits };
		emitter.radius = debugRadius;
		emitter.acceleration = float3{
			std::sin(yaw) * horizontal, std::cos(yaw) * horizontal,
			std::sin(pitch) * debugStrength
		};
		if (!debugEmitter.Valid() || !field.UpdateForceEmitter(debugEmitter, emitter))
			debugEmitter = field.AddForceEmitter(emitter);
	}

	void EnvironmentalFields::UpdateAmbientWind(const RE::TESObjectCELL& a_cell)
	{
		float3 ambientVelocity{};
		auto& field = WindField::GetSingleton();
		if (WindField::UsesCoreWind()) {
			const bool outdoors = field.settings.enabled && !a_cell.IsInteriorCell();
			const float multiplier = Util::ClampFinite(ambientWindMultiplier, 0.0F, 5.0F, 0.0F);
			field.SetCoreWindScales(outdoors ? multiplier : 0.0F, field.settings.enabled ? multiplier : 0.0F);
			float2 direction{};
			float speed{};
			if (outdoors && globals::features::wind.GetPublishedAmbientWind(direction, speed) && std::isfinite(speed)) {
				const float velocity = speed * multiplier * WindField::kUnitsPerSecondPerFieldSpeed;
				ambientVelocity = float3{ direction.x * velocity, direction.y * velocity, 0.0F };
			}
			field.SetAmbientWind(ambientVelocity);
			return;
		}
		const auto* sky = globals::game::sky;
		if (field.settings.enabled && !a_cell.IsInteriorCell() &&
			sky && std::isfinite(sky->windSpeed) && std::isfinite(sky->windAngle) &&
			std::isfinite(ambientWindMaximum)) {
			const float ambientIntensity = std::clamp(sky->windSpeed, 0.0F, 1.0F);
			const float speed = ambientIntensity * std::clamp(ambientWindMaximum, 0.0F, 20.0F) *
			                    std::clamp(ambientWindMultiplier, 0.0F, 5.0F) * WindField::kUnitsPerMeter;
			// Sky windAngle is CCW from +X, the same direction the engine moves rain and snow.
			ambientVelocity = float3{ std::cos(sky->windAngle) * speed, std::sin(sky->windAngle) * speed, 0.0F };
		}
		field.SetAmbientWind(ambientVelocity);
	}

	void EnvironmentalFields::Update(float a_deltaTime)
	{
		if (resetPending.exchange(false, std::memory_order_acq_rel)) {
			ResetWorld();
			worldKey = 0;
		}
		auto* player = globals::game::player;
		const auto* cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !globals::state) {
			ParticleWind::GetSingleton().Clear();
			weapons.Update(0.0F, WindField::GetSingleton());
			GameForceSources::GetSingleton().Update(false);
			if (worldKey != 0) {
				ResetWorld();
				worldKey = 0;
			}
			return;
		}
		const auto* world = cell->GetRuntimeData().worldSpace;
		const auto nextKey = cell->IsInteriorCell() || !world ? cell->GetFormID() : world->GetFormID();
		if (worldKey != 0 && nextKey != worldKey)
			ResetWorld();
		worldKey = nextKey;
		UpdateAmbientWind(*cell);
		const auto position = player->GetPosition();
		auto& field = WindField::GetSingleton();
		const auto frame = globals::state->frameCount;
		{
			CS_GPU_PASS("SSPP::FieldBoundaries");
			if (NeedsCollisionCaptures() && (!voxels.Ready() ||
												frame - voxels.LastBoundaryFrame() >= std::clamp(field.settings.refreshFrames, 1U, 30U)))
				voxels.UpdateFromDepth({ position.x, position.y, position.z }, frame);
		}

		const bool active = a_deltaTime > 0.0F && field.settings.enabled && voxels.Ready();
		weapons.Update(active ? a_deltaTime : 0.0F, field);
		GameForceSources::GetSingleton().Update(active && field.Ready());
		if (active || !field.settings.enabled)
			UpdateDebugEmitter(*player);
		{
			CS_GPU_PASS("SSPP::WindField");
			field.Update(a_deltaTime, frame, voxels);
		}
		{
			CS_GPU_PASS("SSPP::ParticleWindReadback");
			ParticleWind::GetSingleton().Update(a_deltaTime > 0.0F, field, frame);
		}
	}

	void EnvironmentalFields::DrawDebug(ID3D11Buffer* a_camera)
	{
		CS_GPU_PASS("SSPP::Rendering::FieldDebug");
		if (voxels.settings.debug)
			voxels.DrawDebug(a_camera);
		const auto& field = WindField::GetSingleton();
		if (forceDebug && field.Ready()) {
			std::array<ID3D11ShaderResourceView*, VoxelClipmap::kCascadeCount> views{};
			std::array<VoxelClipmap::CascadeInfo, VoxelClipmap::kCascadeCount> cascades{};
			for (std::uint32_t i = 0; i < VoxelClipmap::kCascadeCount; ++i) {
				views[i] = field.SRV(i);
				cascades[i] = field.Cascade(i);
			}
			voxels.DrawForceDebug(views, cascades, forceDebugOpacity, field.settings.maximumSpeed, a_camera);
		}
	}

	void EnvironmentalFields::ClearShaderCache()
	{
		voxels.ClearShaderCache();
		WindField::GetSingleton().ClearShaderCache();
	}

	void EnvironmentalFields::DrawSettings()
	{
		auto& field = WindField::GetSingleton();
		auto& particleWind = ParticleWind::GetSingleton();
		if (ImGui::BeginTable("FieldToggles", 2, ImGuiTableFlags_SizingStretchSame)) {
			ImGui::TableNextColumn();
			UI::Checkbox(T("feature.screen_space_physical_particles.field.enable_wind_field", "Enable wind field"), &field.settings.enabled);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.shared_airflow_for_snow_and_leaves_driven_by_weather_melee_magic_and_debug_emitters", "Simulates airflow from weather and gameplay forces."));
			ImGui::TableNextColumn();
			if (UI::Checkbox(T("feature.screen_space_physical_particles.field.enable_particle_wind", "Enable vanilla particle wind"), &particleWind.settings.enabled) && !particleWind.settings.enabled)
				particleWind.Clear();
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.applies_the_wind_field_to_supported_skyrim_particles_requires_enable_wind_field", "Applies the wind field to vanilla Skyrim particle effects (smoke, fire, mist). Requires Enable wind field. Physical Snow and Blood always read the wind field directly."));
			ImGui::TableNextColumn();
			UI::Checkbox(T("feature.screen_space_physical_particles.field.show_force_arrows_in_world", "Show force arrows in world"), &forceDebug);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.arrows_point_along_the_local_wind_length_indicates_strength_color_encodes_signed_xyz_", "Arrow direction shows airflow; length shows speed."));
			ImGui::TableNextColumn();
			UI::Checkbox(T("feature.screen_space_physical_particles.field.show_boundary_cells", "Show boundary cells"), &voxels.settings.debug);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.shows_the_actual_obstacle_mask_used_by_force_transport_and_pressure_solving_no_world_", "Displays the wind field's obstacle cells."));
			ImGui::EndTable();
		}
		static int page = 0;
		const std::array pages{ T("feature.screen_space_physical_particles.field.wind_sources", "Wind sources"), T("feature.screen_space_physical_particles.field.simulation", "Simulation"), T("feature.screen_space_physical_particles.field.grid_boundaries", "Grid & boundaries"), T("feature.screen_space_physical_particles.field.particle_wind", "Vanilla particle wind"), UI::DeveloperPage(T("feature.screen_space_physical_particles.field.debug", "Debug")) };
		UI::Pages("##WindSettings", page, pages);
		if (page == 0) {
			DrawWindSourcesPage();
			return;
		}
		if (page == 1) {
			DrawSimulationPage();
			return;
		}
		if (page == 2) {
			DrawGridPage();
			return;
		}
		if (page == 3) {
			DrawParticleWindPage();
			return;
		}
		DrawDebugPage();
	}

	void EnvironmentalFields::DrawWindSourcesPage()
	{
		auto& field = WindField::GetSingleton();
		if (ImGui::TreeNodeEx(T("feature.screen_space_physical_particles.field.world_wind", "World wind"), ImGuiTreeNodeFlags_DefaultOpen)) {
			const bool coreWind = WindField::UsesCoreWind();
			if (coreWind)
				ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.field.core_wind_sets_ambient", "The Wind feature supplies ambient speed, gusts and gameplay wind; the multiplier still scales them."));
			{
				auto _ = Util::DisableGuard(coreWind);
				UI::SliderFloat(T("feature.screen_space_physical_particles.field.wind_at_full_intensity", "Wind at full intensity"), &ambientWindMaximum, 0.0F, 20.0F, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.wind_speed_at_skyrim_weather_intensity_1", "Wind speed at Skyrim weather intensity 1."));
			}
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.ambient_wind_multiplier", "Ambient wind multiplier"), &ambientWindMultiplier, 0.0F, 5.0F, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.scales_outdoor_weather_wind", "Scales outdoor weather wind."));
			{
				auto _ = Util::DisableGuard(coreWind);
				UI::SliderFloat(T("feature.screen_space_physical_particles.field.background_variation", "Background variation"), &field.settings.ambientGustStrength, 0.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.strength_of_background_gusts_and_crosswind_eddies", "Strength of background gusts and crosswind eddies."));
				float gustMeters = field.settings.ambientGustScale / WindField::kUnitsPerMeter;
				if (UI::SliderFloat(T("feature.screen_space_physical_particles.field.background_scale", "Background scale"), &gustMeters, 10.0F, 200.0F, "%.0f m", ImGuiSliderFlags_AlwaysClamp))
					field.settings.ambientGustScale = gustMeters * WindField::kUnitsPerMeter;
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.size_of_background_wind_variations_smaller_values_produce_tighter_eddies", "Size of background wind variations. Smaller values produce tighter eddies."));
			}
			auto& gusts = field.settings.travelingGusts;
			{
				auto _ = Util::DisableGuard(coreWind);
				UI::SliderFloat(T("feature.screen_space_physical_particles.field.gust_frequency", "Gust frequency"), &gusts.frequency, 0.0F, 6.0F, "%.1f / min", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.gusts_per_minute_across_all_four_types_zero_disables_gusts", "Gusts per minute across all four types. Zero disables gusts."));
				UI::SliderFloat(T("feature.screen_space_physical_particles.field.gust_duration", "Gust duration"), &gusts.duration, 1.0F, 15.0F, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.duration_of_each_gust_source_varied_by_20", "Duration of each gust source, varied by 20%."));
				float radius = gusts.radius / WindField::kUnitsPerMeter;
				if (UI::SliderFloat(T("feature.screen_space_physical_particles.field.gust_radius", "Gust radius"), &radius, 5.0F, 100.0F, "%.1f m", ImGuiSliderFlags_AlwaysClamp))
					gusts.radius = radius * WindField::kUnitsPerMeter;
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.radius_of_each_moving_gust_source_varied_by_20", "Radius of each moving gust source, varied by 20%."));
				UI::SliderFloat(T("feature.screen_space_physical_particles.field.gust_strength", "Gust strength"), &gusts.strength, 0.0F, 3.0F, "%.2fx ambient", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T("feature.screen_space_physical_particles.field.added_wind_speed_relative_to_weather_wind_varied_by_20", "Added wind speed relative to weather wind, varied by 20%."));
			}
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx(T("feature.screen_space_physical_particles.field.gameplay_forces", "Gameplay Forces"), ImGuiTreeNodeFlags_DefaultOpen)) {
			ImGui::SeparatorText(T("feature.screen_space_physical_particles.field.weapon_impulses", "Weapon impulses"));
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.swing_impulse", "Swing impulse"), &weapons.strength, 0.0F, 2000.0F, "%.0f units/s");
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.air_velocity_added_ahead_of_a_melee_swing_before_distance_falloff", "Air velocity added ahead of a melee swing, before distance falloff."));
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.swing_radius", "Swing radius"), &weapons.radius, 16.0F, 512.0F, "%.0f units");
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.radius_of_the_gust_ahead_of_the_attacking_actor", "Radius of the gust ahead of the attacking actor."));
			ImGui::SeparatorText(T("feature.screen_space_physical_particles.field.projectiles", "Projectiles"));
			auto& settings = GameForceSources::GetSingleton().settings;
			const std::array projectileControls{
				std::pair{ T("feature.screen_space_physical_particles.field.missile", "Missile"), &settings.missileForce },
				std::pair{ T("feature.screen_space_physical_particles.field.arrow", "Arrow"), &settings.arrowForce },
				std::pair{ T("feature.screen_space_physical_particles.field.grenade", "Grenade"), &settings.grenadeForce },
				std::pair{ T("feature.screen_space_physical_particles.field.beam", "Beam"), &settings.beamForce },
				std::pair{ T("feature.screen_space_physical_particles.field.flame", "Flame"), &settings.flameForce },
				std::pair{ T("feature.screen_space_physical_particles.field.cone", "Cone"), &settings.coneForce },
				std::pair{ T("feature.screen_space_physical_particles.field.barrier", "Barrier"), &settings.barrierForce }
			};
			{
				auto _ = Util::DisableGuard(!WindField::UsesCoreWind());
				for (const auto& [label, value] : projectileControls) {
					UI::SliderFloat(label, value, 0.0F, 2.0F, "%.2fx");
					Util::AddTooltip(T("feature.screen_space_physical_particles.field.wake_strength_for_this_projectile_type_zero_disables_its_wake", "Wake strength for this projectile type. Zero disables its wake. Needs the Wind feature."));
				}
			}
			ImGui::TreePop();
		}
	}

	void EnvironmentalFields::DrawSimulationPage()
	{
		auto& field = WindField::GetSingleton();
		int refresh = static_cast<int>(field.settings.refreshFrames);
		ImGui::TextWrapped("%s", T("feature.screen_space_physical_particles.field.update_every_frames", "Update every (frames)"));
		ImGui::SetNextItemWidth(-1.0F);
		if (UI::SliderInt("##ForceRefresh", &refresh, 1, 30, "%d", ImGuiSliderFlags_AlwaysClamp))
			field.settings.refreshFrames = static_cast<std::uint32_t>(refresh);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.batches_simulation_work_without_rescaling_wind_speed_larger_intervals_delay_response_", "Frames between wind updates. Higher values delay response."));
		int frequency = static_cast<int>(field.settings.solverFrequency);
		if (UI::SliderInt(T("feature.screen_space_physical_particles.field.solver_frequency", "Solver frequency"), &frequency, 15, 60, "%d Hz", ImGuiSliderFlags_AlwaysClamp))
			field.settings.solverFrequency = static_cast<std::uint32_t>(frequency);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.lower_frequencies_trade_temporal_accuracy_for_fewer_solves_viscosity_and_transport_st", "Simulation steps per second. Lower values reduce cost and temporal accuracy."));
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.air_density", "Air density"), &field.settings.airDensity, 0.1F, 5.0F, "%.3f kg/m3", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.homogeneous_air_density_used_by_particle_drag_and_buoyancy_velocity_impulses_already_", "Air density used for particle drag and buoyancy."));
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.kinematic_viscosity", "Kinematic viscosity"), &field.settings.kinematicViscosity, kMinimumKinematicViscosity, 1.0F, "%.6f m2/s", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.momentum_diffusivity_nu_air_default_is_0_000015_m2_s_much_higher_values_model_enhance", "Momentum diffusion. Higher values smooth wind and may require extra solver steps."));
		int iterations = static_cast<int>(field.settings.pressureIterations);
		if (UI::SliderInt(T("feature.screen_space_physical_particles.field.pressure_iterations", "Pressure iterations"), &iterations, 20, 100, "%d", ImGuiSliderFlags_AlwaysClamp))
			field.settings.pressureIterations = static_cast<std::uint32_t>(iterations);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.numerical_accuracy_cost_not_a_force_strength_more_iterations_reduce_pressure_residual", "Pressure-solver iterations. Higher values improve accuracy and increase cost."));
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.disturbance_damping_half_life", "Disturbance damping half-life"), &field.settings.velocityHalfLife, 0.0F, 30.0F, "%.2f s", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.disturbance_damping_half_life_tooltip", "Time for particle wind to close half its gap to the weather wind, including weapon and spell pushes. Lower values follow gusts more closely; zero stops following it."));
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.maximum_wind_speed", "Maximum wind speed"), &field.settings.maximumSpeed, 50.0F, 14000.0F, "%.0f units/s", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.explicit_pre_projection_safety_cap_independent_of_refresh_cadence_not_a_material_prop", "Wind speed cap. 70 world units = 1 meter."));
	}

	void EnvironmentalFields::DrawGridPage()
	{
		auto& field = WindField::GetSingleton();
		if (voxels.settings.debug)
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.boundary_opacity", "Boundary opacity"), &voxels.settings.debugOpacity, 0.02F, 0.8F, "%.2f");
		voxels.NormalizeSettings();
		constexpr double bytesPerMiB = 1024.0 * 1024.0;
		std::uint64_t totalTextureBytes = 0;
		static int selectedCascade = 0;
		const std::array cascadeNames{ T("feature.screen_space_physical_particles.field.near_cascade", "Near cascade"), T("feature.screen_space_physical_particles.field.middle_cascade", "Middle cascade"), T("feature.screen_space_physical_particles.field.far_cascade", "Far cascade"), T("feature.screen_space_physical_particles.field.very_far_cascade", "Very far cascade") };
		UI::Pages("##SelectedCascade", selectedCascade, cascadeNames);
		for (std::uint32_t i = 0; i < VoxelClipmap::kCascadeCount; ++i) {
			if (i != static_cast<std::uint32_t>(selectedCascade)) {
				totalTextureBytes += voxels.AllocatedBytesPerCascade(i) + field.AllocatedBytesPerCascade(i);
				continue;
			}
			ImGui::PushID(static_cast<int>(i));
			ImGui::Separator();
			ImGui::Text(T("feature.screen_space_physical_particles.field.cascade_u", "Cascade %u"), i + 1);
			int size = static_cast<int>(voxels.settings.cellSizes[i]);
			int cells = static_cast<int>(voxels.RequestedDimension(i));
			int height = static_cast<int>(voxels.RequestedHeight(i));
			bool changed = UI::SliderInt(T("feature.screen_space_physical_particles.field.cell_width", "Cell width"), &size, 8, 4096,
				"%d units", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.world_space_size_of_one_grid_cell_coverage_cell_width_x_cells_per_axis_outer_cascades", "World width of one grid cell. Outer cascades expand to contain inner cascades."));
			changed |= UI::SliderInt(T("feature.screen_space_physical_particles.field.horizontal_cells", "Horizontal cells (X/Y)"), &cells, 8, VoxelClipmap::kMaximumDimension, "%d", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.grid_width_in_cells_more_cells_increase_coverage_and_simulation_cost", "Grid width in cells. More cells increase coverage and simulation cost."));
			changed |= UI::SliderInt(T("feature.screen_space_physical_particles.field.vertical_cells", "Vertical cells (Z)"), &height, 1, VoxelClipmap::kMaximumHeight, "%d", ImGuiSliderFlags_AlwaysClamp);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.vertical_cells_tooltip", "Grid height in cells. More cells increase vertical coverage, memory and simulation cost."));
			if (changed) {
				voxels.settings.cellSizes[i] = static_cast<float>(size);
				voxels.settings.dimensions[i] = static_cast<std::uint32_t>(cells);
				voxels.settings.heights[i] = static_cast<std::uint32_t>(height);
				voxels.NormalizeSettings();
				voxels.Reset();
			}
			const auto n = voxels.RequestedDimension(i);
			const auto h = voxels.RequestedHeight(i);
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.rectangular_grid_coverage", "Grid: %u x %u x %u\nCoverage: %.1f x %.1f x %.1f units"),
				n, n, h, voxels.settings.cellSizes[i] * n, voxels.settings.cellSizes[i] * n, voxels.settings.cellSizes[i] * h);
			const auto& last = voxels.CascadeDiagnostics(i);
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.last_update_u_cells_processed", "Last update: %u cells processed"), last.dirtyVoxels);
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.required_gpu_memory", "Required GPU memory: %.3f MiB"), static_cast<double>((VoxelClipmap::kBytesPerCell + WindField::kBytesPerCell) * n * n * h) / bytesPerMiB);
			const auto occupancyBytes = voxels.AllocatedBytesPerCascade(i);
			const auto velocityBytes = field.AllocatedBytesPerCascade(i);
			totalTextureBytes += occupancyBytes + velocityBytes;
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.allocated_gpu_memory", "Allocated GPU memory: %.3f MiB"), static_cast<double>(occupancyBytes + velocityBytes) / bytesPerMiB);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip(T("feature.screen_space_physical_particles.field.grid_gpu_memory_tooltip", "Occupancy: %.3f MiB\nVelocity + pressure: %.3f MiB\nAllocated memory catches up on the next capture/solve.\nPayload only; excludes driver overhead and shared buffers."),
					static_cast<double>(occupancyBytes) / bytesPerMiB, static_cast<double>(velocityBytes) / bytesPerMiB);
			ImGui::PopID();
		}
		ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.all_cascades_3f_mib", "All cascades: %.3f MiB"), static_cast<double>(totalTextureBytes) / bytesPerMiB);
	}

	void EnvironmentalFields::DrawParticleWindPage()
	{
		auto& field = WindField::GetSingleton();
		auto& particleWind = ParticleWind::GetSingleton();
		if (!particleWind.settings.enabled)
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.particle_wind_is_off_enable_particle_wind_above_to_apply_airflow_to_native_effects", "Vanilla particle wind is off. Enable it above to apply airflow to vanilla Skyrim effects."));
		else if (!field.settings.enabled)
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.enable_wind_field_to_supply_simulated_airflow", "Enable wind field to supply simulated airflow."));
		ImGui::BeginDisabled(!particleWind.settings.enabled || !field.settings.enabled);
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.particle_wind_multiplier", "Vanilla particle wind multiplier"), &particleWind.settings.multiplier, 0.0F, 20.0F, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.scales_wind_speed_sampled_by_native_particles_zero_disables_response", "Scales wind speed sampled by native particles. Zero disables response."));
		UI::SliderFloat(T("feature.screen_space_physical_particles.field.particle_wind_direction_offset", "Vanilla particle wind direction offset"), &particleWind.settings.directionOffset, -180.0F, 180.0F, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
		Util::AddTooltip(T("feature.screen_space_physical_particles.field.rotates_sampled_horizontal_wind_counterclockwise_zero_follows_the_wind_field", "Rotates sampled horizontal wind counterclockwise. Zero follows the wind field."));
		if (ImGui::Button(T("feature.screen_space_physical_particles.field.reset_direction", "Reset direction")))
			particleWind.settings.directionOffset = 0.0F;
		if (const auto snapshot = particleWind.Snapshot())
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.gpu_wind_snapshot_u_frames_old", "GPU wind snapshot: %u frames old"), globals::state->frameCount - snapshot->frame);
		else if (particleWind.settings.enabled && field.settings.enabled)
			ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.waiting_for_a_completed_gpu_wind_snapshot", "Waiting for a completed GPU wind snapshot."));
		ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.systems_attached_this_session_u_cumulative", "Systems attached this session: %u (cumulative)"), particleWind.attachedSystems.load(std::memory_order_relaxed));
		ImGui::EndDisabled();
	}

	void EnvironmentalFields::DrawDebugPage()
	{
		Util::DebugSection section;
		if (!section)
			return;
		auto& field = WindField::GetSingleton();
		if (forceDebug)
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.arrow_opacity", "Arrow opacity"), &forceDebugOpacity, 0.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.impulses_merged_u_dropped_u", "Impulses merged: %u | dropped: %u"), field.MergedImpulses(), field.RejectedImpulses());
		ImGui::TextWrapped(T("feature.screen_space_physical_particles.field.pending_simulation_time_3f_s", "Pending simulation time: %.3f s"), field.PendingSeconds());

		if (ImGui::TreeNode(T("feature.screen_space_physical_particles.field.debug_directional_emitter", "Directional emitter"))) {
			if (ImGui::Button(debugEmitterEnabled.load(std::memory_order_acquire) ? T("feature.screen_space_physical_particles.field.stop_directional_force", "Stop directional force") : T("feature.screen_space_physical_particles.field.start_directional_force", "Start directional force")))
				debugEmitterEnabled.store(!debugEmitterEnabled.load(std::memory_order_relaxed), std::memory_order_release);
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.continuously_adds_force_at_player_chest_height_following_the_player_s_facing_directio", "Continuously adds force at player chest height, following the player's facing direction."));
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.force_strength", "Force strength"), &debugStrength, 0.0F, 2000.0F, "%.0f units/s2");
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.force_radius", "Force radius"), &debugRadius, 16.0F, 2048.0F, "%.0f units");
			UI::SliderFloat(T("feature.screen_space_physical_particles.field.force_pitch", "Force pitch"), &debugPitch, -90.0F, 90.0F, "%.0f degrees");
			Util::AddTooltip(T("feature.screen_space_physical_particles.field.zero_follows_the_horizontal_heading_positive_angles_push_upward", "Zero follows the horizontal heading; positive angles push upward."));
			ImGui::TreePop();
		}
		if (ImGui::Button(T("feature.screen_space_physical_particles.field.clear_force_and_rebuild_boundaries", "Clear force and rebuild boundaries")))
			Reset();
	}

	void EnvironmentalFields::LoadSettings(const json& a_json)
	{
		auto& particleWind = ParticleWind::GetSingleton();
		particleWind.Clear();
		if (const auto it = a_json.find("ParticleWind"); it != a_json.end() && it->is_object()) {
			auto& settings = particleWind.settings;
			settings.enabled = it->value("Enabled", settings.enabled);
			const float multiplier = it->value("Multiplier", settings.multiplier);
			const float direction = it->value("DirectionOffset", settings.directionOffset);
			settings.multiplier = Util::ClampFinite(multiplier, 0.0F, 20.0F, 1.0F);
			settings.directionOffset = Util::ClampFinite(direction, -180.0F, 180.0F, 0.0F);
		}
		auto& config = WindField::GetSingleton().settings;
		config.enabled = a_json.value("Enabled", config.enabled);
		config.refreshFrames = std::clamp(a_json.value("RefreshFrames", config.refreshFrames), 1U, 30U);
		config.solverFrequency = std::clamp(a_json.value("SolverFrequency", config.solverFrequency), 15U, 60U);
		config.velocityHalfLife = std::clamp(a_json.value("FollowHalfLife", config.velocityHalfLife), 0.0F, 30.0F);
		config.kinematicViscosity = std::clamp(a_json.value("KinematicViscosity", config.kinematicViscosity), kMinimumKinematicViscosity, 1.0F);
		config.airDensity = std::clamp(a_json.value("AirDensity", config.airDensity), 0.1F, 5.0F);
		config.pressureIterations = std::clamp(a_json.value("PressureIterations", config.pressureIterations), 20U, 100U);
		config.maximumSpeed = std::clamp(a_json.value("MaximumSpeed", config.maximumSpeed), 50.0F, 14000.0F);
		forceDebug = a_json.value("DebugForces", forceDebug);
		forceDebugOpacity = std::clamp(a_json.value("ForceDebugOpacity", forceDebugOpacity), 0.0F, 1.0F);
		voxels.settings.debug = a_json.value("DebugVoxels", voxels.settings.debug);
		voxels.settings.debugOpacity = std::clamp(a_json.value("VoxelDebugOpacity", voxels.settings.debugOpacity), 0.02F, 0.8F);
		const auto cascadeArray = [&](const char* key) -> const nlohmann::json* {
			const auto it = a_json.find(key);
			return it != a_json.end() && it->is_array() && it->size() == VoxelClipmap::kCascadeCount ? &*it : nullptr;
		};
		if (const auto* sizes = cascadeArray("VoxelSizes"))
			for (std::size_t i = 0; i < sizes->size(); ++i)
				voxels.settings.cellSizes[i] = (*sizes)[i].get<float>();
		if (const auto* counts = cascadeArray("GridDimensions"))
			for (std::size_t i = 0; i < counts->size(); ++i)
				voxels.settings.dimensions[i] = (*counts)[i].get<std::uint32_t>();
		if (const auto* heights = cascadeArray("GridHeights"))
			for (std::size_t i = 0; i < heights->size(); ++i)
				voxels.settings.heights[i] = (*heights)[i].get<std::uint32_t>();
		voxels.NormalizeSettings();
		weapons.strength = std::clamp(a_json.value("WeaponImpulse", weapons.strength), 0.0F, 2000.0F);
		weapons.radius = std::clamp(a_json.value("WeaponRadius", weapons.radius), 16.0F, 512.0F);
		auto& sources = GameForceSources::GetSingleton().settings;
		sources.missileForce = std::clamp(a_json.value("MissileForce", sources.missileForce), 0.0F, 2.0F);
		sources.arrowForce = std::clamp(a_json.value("ArrowForce", sources.arrowForce), 0.0F, 2.0F);
		sources.grenadeForce = std::clamp(a_json.value("GrenadeForce", sources.grenadeForce), 0.0F, 2.0F);
		sources.beamForce = std::clamp(a_json.value("BeamForce", sources.beamForce), 0.0F, 2.0F);
		sources.flameForce = std::clamp(a_json.value("FlameForce", sources.flameForce), 0.0F, 2.0F);
		sources.coneForce = std::clamp(a_json.value("ConeForce", sources.coneForce), 0.0F, 2.0F);
		sources.barrierForce = std::clamp(a_json.value("BarrierForce", sources.barrierForce), 0.0F, 2.0F);
		debugStrength = std::clamp(a_json.value("DebugStrength", debugStrength), 0.0F, 2000.0F);
		debugRadius = std::clamp(a_json.value("DebugRadius", debugRadius), 16.0F, 2048.0F);
		debugPitch = std::clamp(a_json.value("DebugPitch", debugPitch), -90.0F, 90.0F);
		config.ambientGustStrength = std::clamp(a_json.value("AmbientGustStrength", config.ambientGustStrength), 0.0F, 1.0F);
		config.ambientGustScale = std::clamp(a_json.value("AmbientGustScale", config.ambientGustScale), 700.0F, 14000.0F);
		config.travelingGusts.frequency = std::clamp(a_json.value("TravelingGustFrequency", config.travelingGusts.frequency), 0.0F, 6.0F);
		config.travelingGusts.duration = std::clamp(a_json.value("TravelingGustDuration", config.travelingGusts.duration), 1.0F, 15.0F);
		config.travelingGusts.radius = std::clamp(a_json.value("TravelingGustRadius", config.travelingGusts.radius), 350.0F, 7000.0F);
		config.travelingGusts.strength = std::clamp(a_json.value("TravelingGustStrength", config.travelingGusts.strength), 0.0F, 3.0F);
		ambientWindMaximum = std::clamp(a_json.value("AmbientWindMaximum", ambientWindMaximum), 0.0F, 20.0F);
		ambientWindMultiplier = std::clamp(a_json.value("AmbientWindMultiplier", ambientWindMultiplier), 0.0F, 5.0F);
	}

	json EnvironmentalFields::SaveSettings() const
	{
		const auto& particleWind = ParticleWind::GetSingleton().settings;
		const auto& config = WindField::GetSingleton().settings;
		const auto& sources = GameForceSources::GetSingleton().settings;
		return {
			{ "ParticleWind", { { "Enabled", particleWind.enabled }, { "Multiplier", particleWind.multiplier }, { "DirectionOffset", particleWind.directionOffset } } },
			{ "Enabled", config.enabled },
			{ "RefreshFrames", config.refreshFrames },
			{ "SolverFrequency", config.solverFrequency },
			{ "FollowHalfLife", config.velocityHalfLife },
			{ "KinematicViscosity", config.kinematicViscosity },
			{ "AirDensity", config.airDensity },
			{ "PressureIterations", config.pressureIterations },
			{ "MaximumSpeed", config.maximumSpeed },
			{ "DebugForces", forceDebug },
			{ "ForceDebugOpacity", forceDebugOpacity },
			{ "DebugVoxels", voxels.settings.debug },
			{ "VoxelDebugOpacity", voxels.settings.debugOpacity },
			{ "VoxelSizes", voxels.settings.cellSizes },
			{ "GridDimensions", voxels.settings.dimensions },
			{ "GridHeights", voxels.settings.heights },
			{ "WeaponImpulse", weapons.strength },
			{ "MissileForce", sources.missileForce },
			{ "ArrowForce", sources.arrowForce },
			{ "GrenadeForce", sources.grenadeForce },
			{ "BeamForce", sources.beamForce },
			{ "FlameForce", sources.flameForce },
			{ "ConeForce", sources.coneForce },
			{ "BarrierForce", sources.barrierForce },
			{ "WeaponRadius", weapons.radius },
			{ "DebugStrength", debugStrength },
			{ "DebugRadius", debugRadius },
			{ "DebugPitch", debugPitch },
			{ "AmbientWindMaximum", ambientWindMaximum },
			{ "AmbientWindMultiplier", ambientWindMultiplier },
			{ "AmbientGustStrength", config.ambientGustStrength },
			{ "AmbientGustScale", config.ambientGustScale },
			{ "TravelingGustFrequency", config.travelingGusts.frequency },
			{ "TravelingGustDuration", config.travelingGusts.duration },
			{ "TravelingGustRadius", config.travelingGusts.radius },
			{ "TravelingGustStrength", config.travelingGusts.strength },
		};
	}

	void EnvironmentalFields::RestoreDefaults()
	{
		ParticleWind::GetSingleton().settings = {};
		WindField::GetSingleton().settings = {};
		voxels.settings = {};
		weapons.strength = 120.0F;
		weapons.radius = 90.0F;
		GameForceSources::GetSingleton().settings = {};
		forceDebug = false;
		debugEmitterEnabled.store(false, std::memory_order_release);
		forceDebugOpacity = 0.18F;
		debugStrength = 300.0F;
		debugRadius = 200.0F;
		debugPitch = 0.0F;
		ambientWindMaximum = 8.0F;
		ambientWindMultiplier = 1.0F;
		Reset();
	}
}
