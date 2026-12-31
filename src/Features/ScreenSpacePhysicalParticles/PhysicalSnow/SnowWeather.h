#pragma once

#include "I18n/I18n.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <nlohmann/json.hpp>

namespace PhysicalSnowWeather
{
	struct Properties
	{
		float emissionDensity{ 2.5F };  // Candidate flakes/m3/s in view at blizzard intensity, before roof rejection.
		float fallSpeedMeters{ 1.4F };
		float windInfluence{ 1.0F };
		float flutterStrength{ 0.7F };
		float flutterFrequency{ 1.3F };
		float aerodynamicVariation{ 0.4F };
		float minimumSize{ 0.5F }, maximumSize{ 1.5F }, lifetime{ 18.0F };
		float solidFadeLifetime{ 1.25F };
		float meltLifetime{ 0.45F }, waterFlowSpeed{ 180.0F }, meltExpansion{ 2.5F };
		float actorSnowSize{ 3.0F }, actorMeltDuration{ 2.1F }, skinMeltwaterDuration{ 20.0F };
		float opacity{ 1.0F }, roughness{ 0.55F }, transmission{ 0.3F };
		float stretch{ 1.0F }, sparkle{ 1.0F };
		float brightness{ 1.0F }, coverage{ 2.0F }, coatingBrightness{ .75F };
		bool operator==(const Properties&) const = default;
	};

	struct Field
	{
		const char* key;
		float Properties::* member;
		const char* (*label)();
		float minimum, maximum;
		const char* format;
		unsigned page;
		const char* (*tooltip)();
	};
	inline constexpr std::array fields{
		Field{ "EmissionDensity", &Properties::emissionDensity, [] { return T("feature.physical_snow.emission_density", "Density"); }, 0, 20, "%.2f flakes/m3/s", 0,
			[] { return T("feature.physical_snow.emission_density_tooltip", "Candidate flakes per cubic metre per second in a blizzard, in front of the camera. Lighter snow weathers scale it by their precipitation density. Fewer flakes spawn behind the view; roofs and particle budgets can reduce it."); } },
		Field{ "MinimumSize", &Properties::minimumSize, [] { return T("feature.physical_snow.minimum_size", "Minimum flake half-size"); }, .25F, 20, "%.2f units", 0,
			[] { return T("feature.physical_snow.minimum_size_tooltip", "Minimum flake half-width. 70 world units = 1 meter. Distant flakes keep a minimum on-screen size and fade instead."); } },
		Field{ "MaximumSize", &Properties::maximumSize, [] { return T("feature.physical_snow.maximum_size", "Maximum flake half-size"); }, .25F, 20, "%.2f units", 0,
			[] { return T("feature.physical_snow.maximum_size_tooltip", "Largest textured quad half-size. New flakes choose uniformly between the size limits."); } },
		Field{ "Lifetime", &Properties::lifetime, [] { return T("feature.physical_snow.lifetime", "Airborne lifetime"); }, 1, 60, "%.1f s", 0,
			[] { return T("feature.physical_snow.lifetime_tooltip", "Maximum flight duration. Contact starts a separate fade or melt lifetime."); } },
		Field{ "FallSpeedMeters", &Properties::fallSpeedMeters, [] { return T("feature.physical_snow.fall_speed_meters", "Fall speed"); }, .1F, 8, "%.2f m/s", 1,
			[] { return T("feature.physical_snow.fall_speed_meters_tooltip", "Downward speed in still air in a blizzard. Other snow weathers scale it by their precipitation fall speed. Independent of wind influence."); } },
		Field{ "WindInfluence", &Properties::windInfluence, [] { return T("feature.physical_snow.wind_influence", "Wind influence"); }, 0, 2, "%.2fx", 1,
			[] { return T("feature.physical_snow.wind_influence_tooltip", "Wind movement multiplier. Zero ignores wind; fall speed stays unchanged."); } },
		Field{ "FlutterStrength", &Properties::flutterStrength, [] { return T("feature.physical_snow.flutter_strength", "Flutter"); }, 0, 2, "%.2f", 1,
			[] { return T("feature.physical_snow.flutter_strength_tooltip", "Smooth independent flake wandering, stronger in wind. Zero disables wandering."); } },
		Field{ "FlutterFrequency", &Properties::flutterFrequency, [] { return T("feature.physical_snow.flutter_frequency", "Flutter frequency"); }, .1F, 5, "%.2f Hz", 1,
			[] { return T("feature.physical_snow.flutter_frequency_tooltip", "Mean wandering frequency; each flake has a stable phase and frequency variation."); } },
		Field{ "AerodynamicVariation", &Properties::aerodynamicVariation, [] { return T("feature.physical_snow.aerodynamic_variation", "Flake variation"); }, 0, .8F, "%.2f", 1,
			[] { return T("feature.physical_snow.aerodynamic_variation_tooltip", "Stable variation in fall speed between flakes."); } },
		Field{ "Opacity", &Properties::opacity, [] { return T("feature.physical_snow.opacity", "Opacity"); }, 0, 1, "%.2f", 2,
			[] { return T("feature.physical_snow.opacity_tooltip", "Coverage multiplier for airborne, landed and melting snow. Zero is fully transparent."); } },
		Field{ "Brightness", &Properties::brightness, [] { return T("feature.physical_snow.brightness", "Flake brightness"); }, 0, 2, "%.2fx", 2,
			[] { return T("feature.physical_snow.brightness_tooltip", "Snow color multiplier; scene shadows still apply."); } },
		Field{ "Coverage", &Properties::coverage, [] { return T("feature.physical_snow.coverage", "Flake density"); }, 1, 8, "%.2fx", 2,
			[] { return T("feature.physical_snow.coverage_tooltip", "Fills the flake texture. Opacity controls the final transparency."); } },
		Field{ "CoatingBrightness", &Properties::coatingBrightness, [] { return T("feature.physical_snow.coating_brightness", "Coating brightness"); }, 0, 1.5F, "%.2fx", 3,
			[] { return T("feature.physical_snow.coating_brightness_tooltip", "Snow surface color; character lighting and shadows still apply."); } },
		Field{ "Stretch", &Properties::stretch, [] { return T("feature.physical_snow.stretch", "Stretch"); }, 0, 6, "%.2fx", 2,
			[] { return T("feature.physical_snow.stretch_tooltip", "Streak length from motion relative to the camera. Zero disables stretching."); } },
		Field{ "Roughness", &Properties::roughness, [] { return T("feature.physical_snow.roughness", "Coating roughness"); }, .25F, 1, "%.2f", 2,
			[] { return T("feature.physical_snow.roughness_tooltip", "Roughness of snow deposited on characters."); } },
		Field{ "Transmission", &Properties::transmission, [] { return T("feature.physical_snow.transmission", "Light wrap"); }, 0, 1, "%.2f", 2,
			[] { return T("feature.physical_snow.transmission_tooltip", "Softens directional shading on flakes. Does not change opacity."); } },
		Field{ "Sparkle", &Properties::sparkle, [] { return T("feature.physical_snow.sparkle", "Sunlit sparkle"); }, 0, 2, "%.2fx", 2,
			[] { return T("feature.physical_snow.sparkle_tooltip", "Brightens falling flakes seen towards the sun or moon, and adds brief glints as they tumble. Shadows and overcast skies reduce it. Zero disables."); } },
		Field{ "SolidFadeLifetime", &Properties::solidFadeLifetime, [] { return T("feature.physical_snow.solid_fade_lifetime", "Ground fade duration"); }, .1F, 120, "%.2f s", 3,
			[] { return T("feature.physical_snow.solid_fade_lifetime_tooltip", "Time for a landed flake to fade away."); } },
		Field{ "MeltLifetime", &Properties::meltLifetime, [] { return T("feature.physical_snow.melt_lifetime", "Water melt / fade duration"); }, .05F, 120, "%.2f s", 3,
			[] { return T("feature.physical_snow.melt_lifetime_tooltip", "Time to drift, spread and disappear on water."); } },
		Field{ "WaterFlowSpeed", &Properties::waterFlowSpeed, [] { return T("feature.physical_snow.water_flow_speed", "Water flow speed"); }, 0, 1000, "%.0f units/s", 3,
			[] { return T("feature.physical_snow.water_flow_speed_tooltip", "Drift speed at full captured water-flow strength."); } },
		Field{ "ActorSnowSize", &Properties::actorSnowSize, [] { return T("feature.physical_snow.actor_snow_size", "Character: snow / melting footprint"); }, .25F, 8, "%.2fx", 3,
			[] { return T("feature.physical_snow.actor_snow_size_tooltip", "Size of deposited snow relative to the flake. UV boundaries can limit the footprint."); } },
		Field{ "ActorMeltDuration", &Properties::actorMeltDuration, [] { return T("feature.physical_snow.actor_melt_duration", "Character: snow melt / fade duration"); }, 0, 120, "%.2f s", 3,
			[] { return T("feature.physical_snow.actor_melt_duration_tooltip", "Snow fades exponentially to 1/256 of its initial coverage over this duration. Zero disables melting. This is a visual timer, not a temperature model."); } },
		Field{ "SkinMeltwaterDuration", &Properties::skinMeltwaterDuration, [] { return T("feature.physical_snow.skin_meltwater_duration", "Skin: meltwater duration"); }, 0, 30, "%.1f s", 3,
			[] { return T("feature.physical_snow.skin_meltwater_duration_tooltip", "Snow on bare skin melts within a second and leaves water drops that dry over this duration. The drops need Wetness Effects with Character Wet Drops. Zero fades snow on skin like on other surfaces."); } },
		Field{ "MeltExpansion", &Properties::meltExpansion, [] { return T("feature.physical_snow.melt_expansion", "Water melting size"); }, 1, 8, "%.2fx", 3,
			[] { return T("feature.physical_snow.melt_expansion_tooltip", "Final footprint relative to the flake size while melting."); } }
	};

	/** @brief Reads the known numeric fields from an object into properties, clamping each to its range. */
	inline void LoadProperties(Properties& a_properties, const nlohmann::json& a_object)
	{
		if (!a_object.is_object())
			return;
		for (const auto& field : fields) {
			const auto found = a_object.find(field.key);
			if (found == a_object.end() || !found->is_number())
				continue;
			const float value = found->get<float>();
			if (std::isfinite(value))
				a_properties.*field.member = std::clamp(value, field.minimum, field.maximum);
		}
		if (a_properties.minimumSize > a_properties.maximumSize)
			std::swap(a_properties.minimumSize, a_properties.maximumSize);
	}

	inline constexpr float kBlizzardParticleDensity = 6.0F;
	inline constexpr float kBlizzardGravityVelocity = 100.0F;  // World units per second.
	inline constexpr float kMaximumDensityScale = 2.0F;
	inline constexpr float kMinimumFallScale = 0.5F;
	inline constexpr float kMaximumFallScale = 2.0F;

	/** @brief Scales density and fall speed by a weather's precipitation settings relative to a blizzard. */
	inline Properties ScaleToPrecipitation(Properties base, float particleDensity, float gravityVelocity) noexcept
	{
		if (std::isfinite(particleDensity) && particleDensity > 0.0F)
			base.emissionDensity *= std::min(particleDensity / kBlizzardParticleDensity, kMaximumDensityScale);
		if (std::isfinite(gravityVelocity) && gravityVelocity > 0.0F) {
			const float scale = std::clamp(gravityVelocity / kBlizzardGravityVelocity, kMinimumFallScale, kMaximumFallScale);
			const auto& field = *std::find_if(fields.begin(), fields.end(), [](const Field& f) { return f.member == &Properties::fallSpeedMeters; });
			base.fallSpeedMeters = std::clamp(base.fallSpeedMeters * scale, field.minimum, field.maximum);
		}
		return base;
	}

}
