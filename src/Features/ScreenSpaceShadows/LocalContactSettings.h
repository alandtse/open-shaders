#pragma once

#include <nlohmann/json.hpp>

#include "Features/LightLimitFix/SettingsSanitize.h"

/** @brief Options of the contact shadows of clustered local lights. */
namespace LocalContact
{
	struct Settings
	{
		bool LocalContactEnable = true;
		float LocalContactStrength = 1.0f;
		bool LocalContactWater = false;           ///< Also shadow the lights' highlights on water, traced per pixel.
		bool LocalContactParticleLights = false;  ///< Include particle lights.
		bool LocalContactCarriedLights = false;   ///< Include lights the player carries.
	};
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, LocalContactEnable, LocalContactStrength, LocalContactWater, LocalContactParticleLights, LocalContactCarriedLights)

	/** @brief Brings malformed or hand-edited values back into their slider ranges. */
	inline void Sanitize(Settings& a_settings)
	{
		a_settings.LocalContactStrength = LightLimitFixSanitize::SanitizeFloat(a_settings.LocalContactStrength, 0.0f, 1.0f);
	}

	/**
	 * @brief Moves the contact shadow options once saved by Light Limit Fix into the Screen Space Shadows section.
	 * @param a_config Whole configuration, keyed by feature name.
	 */
	inline void MigrateLightLimitFixSettings(nlohmann::json& a_config)
	{
		const auto found = a_config.find("Light Limit Fix");
		if (found == a_config.end() || !found->is_object())
			return;
		const bool enabled = found->contains("EnableContactShadows") && (*found)["EnableContactShadows"] == true;
		const bool particles = found->contains("EnableParticleContactShadows") && (*found)["EnableParticleContactShadows"] == true;
		const auto section = a_config.find("Screen Space Shadows");
		if (enabled && section != a_config.end() && !section->is_null() && !section->is_object())
			return;
		for (const char* key : { "EnableContactShadows", "EnableParticleContactShadows", "ContactShadowMaxSteps", "ContactShadowMaxDistance",
				 "ContactShadowLength", "ContactShadowDepthThickness", "ContactShadowMinIntensity" })
			found->erase(key);
		if (!enabled)
			return;

		auto& target = a_config["Screen Space Shadows"];
		target["LocalContactEnable"] = true;
		target["LocalContactWater"] = true;
		target["LocalContactCarriedLights"] = true;
		target["LocalContactParticleLights"] = particles;
	}
}
