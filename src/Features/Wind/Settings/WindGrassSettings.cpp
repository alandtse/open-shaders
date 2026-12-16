#include "../Wind.h"
#include "../WindMath.h"

#include <algorithm>
#include <cmath>

using namespace WindSettingsLimits;

uint32_t Wind::SanitizeGrassWindSpringTextureSize(uint32_t a_textureSize)
{
	return *std::min_element(kGrassWindSpringTextureSizes.begin(), kGrassWindSpringTextureSizes.end(),
		[a_textureSize](uint32_t a_left, uint32_t a_right) {
			return std::abs(static_cast<int64_t>(a_left) - a_textureSize) <
			       std::abs(static_cast<int64_t>(a_right) - a_textureSize);
		});
}

void Wind::SanitizeGrassWindSettings(Settings& a_settings)
{
	const Settings defaults{};
	a_settings.trunkWindIntensityOverride = Util::ClampFinite(a_settings.trunkWindIntensityOverride, kTrunkWindIntensityMin, kTrunkWindIntensityMax, defaults.trunkWindIntensityOverride);
	a_settings.grassTransientBendStrength = Util::ClampFinite(a_settings.grassTransientBendStrength, kGrassWindResponseMin, kGrassWindResponseMax, defaults.grassTransientBendStrength);
	a_settings.grassTransientFlutterHalfLife = Util::ClampFinite(a_settings.grassTransientFlutterHalfLife, kGrassTransientFlutterHalfLifeMin, kGrassTransientFlutterHalfLifeMax, defaults.grassTransientFlutterHalfLife);
	a_settings.grassWindResponse = Util::ClampFinite(a_settings.grassWindResponse, kGrassWindResponseMin, kGrassWindResponseMax, defaults.grassWindResponse);
	a_settings.grassWindSensitivity = Util::ClampFinite(a_settings.grassWindSensitivity, kGrassWindSensitivityMin, kGrassWindSensitivityMax, defaults.grassWindSensitivity);
	a_settings.grassWindMaximumTilt = Util::ClampFinite(a_settings.grassWindMaximumTilt, kGrassWindMaximumTiltMin, kGrassWindMaximumTiltMax, defaults.grassWindMaximumTilt);
	a_settings.grassWindCompressionToBend = Util::ClampFinite(a_settings.grassWindCompressionToBend, kGrassWindCompressionToBendMin, kGrassWindCompressionToBendMax, defaults.grassWindCompressionToBend);
	a_settings.grassWindSpringFrequency = Util::ClampFinite(a_settings.grassWindSpringFrequency, kGrassWindSpringFrequencyMin, kGrassWindSpringFrequencyMax, defaults.grassWindSpringFrequency);
	a_settings.grassWindSpringDamping = Util::ClampFinite(a_settings.grassWindSpringDamping, kGrassWindSpringDampingMin, kGrassWindSpringDampingMax, defaults.grassWindSpringDamping);
	for (uint32_t index = 0; index < kGrassWindSpringQualityRangeCount; ++index) {
		a_settings.grassWindSpringQuality[index].textureSize =
			SanitizeGrassWindSpringTextureSize(a_settings.grassWindSpringQuality[index].textureSize);
		a_settings.grassWindSpringQuality[index].maxDistance = Util::ClampFinite(
			a_settings.grassWindSpringQuality[index].maxDistance,
			kGrassWindSpringDistanceMin,
			kGrassWindSpringDistanceMax,
			defaults.grassWindSpringQuality[index].maxDistance);
		if (index > 0)
			a_settings.grassWindSpringQuality[index].maxDistance =
				std::max(a_settings.grassWindSpringQuality[index].maxDistance,
					a_settings.grassWindSpringQuality[index - 1].maxDistance);
	}
	a_settings.grassWindFlutterStrength = Util::ClampFinite(a_settings.grassWindFlutterStrength, kGrassWindFlutterStrengthMin, kGrassWindFlutterStrengthMax, defaults.grassWindFlutterStrength);
	a_settings.grassWindFlutterFrequency = Util::ClampFinite(a_settings.grassWindFlutterFrequency, kGrassWindFlutterFrequencyMin, kGrassWindFlutterFrequencyMax, defaults.grassWindFlutterFrequency);
	a_settings.grassWindFlutterGustInfluence = Util::ClampFinite(a_settings.grassWindFlutterGustInfluence, kGrassWindFlutterGustInfluenceMin, kGrassWindFlutterGustInfluenceMax, defaults.grassWindFlutterGustInfluence);
	a_settings.grassWindFlutterWaveScale = Util::ClampFinite(a_settings.grassWindFlutterWaveScale, kGrassWindFlutterWaveScaleMin, kGrassWindFlutterWaveScaleMax, defaults.grassWindFlutterWaveScale);
	a_settings.grassWindStormRipple = Util::ClampFinite(a_settings.grassWindStormRipple, kGrassWindStormRippleMin, kGrassWindStormRippleMax, defaults.grassWindStormRipple);
	a_settings.grassWindStormWaveSpeed = Util::ClampFinite(a_settings.grassWindStormWaveSpeed, kGrassWindStormWaveSpeedMin, kGrassWindStormWaveSpeedMax, defaults.grassWindStormWaveSpeed);
	a_settings.grassWindStormWaveVariation = Util::ClampFinite(a_settings.grassWindStormWaveVariation, kGrassWindStormWaveVariationMin, kGrassWindStormWaveVariationMax, defaults.grassWindStormWaveVariation);
	for (uint32_t index = 0; index < a_settings.grassWindFlutterAmplitudeResponse.size(); ++index)
		a_settings.grassWindFlutterAmplitudeResponse[index] = Util::ClampFinite(
			a_settings.grassWindFlutterAmplitudeResponse[index], kGrassWindFlutterAmplitudeResponseMin, kGrassWindFlutterAmplitudeResponseMax,
			defaults.grassWindFlutterAmplitudeResponse[index]);
}

void Wind::ResetGrassWindSettings()
{
	const Settings defaults{};
	settings.overrideTrunkWindIntensity = defaults.overrideTrunkWindIntensity;
	settings.trunkWindIntensityOverride = defaults.trunkWindIntensityOverride;
	settings.enableAmbientGrassWind = defaults.enableAmbientGrassWind;
	settings.enableGrassWindSpring = defaults.enableGrassWindSpring;
	settings.enableGrassWindSpringBend = defaults.enableGrassWindSpringBend;
	settings.grassTransientBendStrength = defaults.grassTransientBendStrength;
	settings.grassTransientFlutterHalfLife = defaults.grassTransientFlutterHalfLife;
	settings.grassTransientFlutterStrength = defaults.grassTransientFlutterStrength;
	settings.grassTransientFlutterFrequency = defaults.grassTransientFlutterFrequency;
	settings.grassWindResponse = defaults.grassWindResponse;
	settings.grassWindSensitivity = defaults.grassWindSensitivity;
	settings.grassWindMaximumTilt = defaults.grassWindMaximumTilt;
	settings.grassWindCompressionToBend = defaults.grassWindCompressionToBend;
	settings.grassWindSpringFrequency = defaults.grassWindSpringFrequency;
	settings.grassWindSpringDamping = defaults.grassWindSpringDamping;
	settings.grassWindSpringQuality = defaults.grassWindSpringQuality;
	settings.grassWindFlutterStrength = defaults.grassWindFlutterStrength;
	settings.grassWindFlutterFrequency = defaults.grassWindFlutterFrequency;
	settings.grassWindFlutterGustInfluence = defaults.grassWindFlutterGustInfluence;
	settings.grassWindFlutterWaveScale = defaults.grassWindFlutterWaveScale;
	settings.grassWindStormRipple = defaults.grassWindStormRipple;
	settings.grassWindStormWaveSpeed = defaults.grassWindStormWaveSpeed;
	settings.grassWindStormWaveVariation = defaults.grassWindStormWaveVariation;
	settings.grassWindFlutterAmplitudeResponse = defaults.grassWindFlutterAmplitudeResponse;
}
