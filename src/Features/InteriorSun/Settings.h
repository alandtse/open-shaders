#pragma once

struct InteriorSunSettings
{
	bool ForceDoubleSidedRendering = true;
	float InteriorShadowDistance = 5000;
	float WindowGlowMultiplier = 1.0f;
	float GlobalDirectionalIntensity = 1.0f;
	float InteriorDirectionalIntensity = 1.0f;
	float GlobalVolumetricIntensity = 1.0f;
	float InteriorVolumetricIntensity = 1.0f;

	/** @brief Effective directional multiplier for the current cell. */
	float GetDirectionalIntensity(bool active) const { return active ? GlobalDirectionalIntensity * InteriorDirectionalIntensity : 1.0f; }
	/** @brief Effective scattering multiplier for the current cell. */
	float GetVolumetricIntensity(bool active) const { return active ? GlobalVolumetricIntensity * InteriorVolumetricIntensity : 1.0f; }
};
