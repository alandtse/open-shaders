#pragma once

#include <string_view>
#include <vector>

namespace SceneSettingsPolicy
{
	/// Catalog address prefix: feature short name, then setting path segments, then the key.
	/// A bare feature name covers everything the feature exposes.
	using SettingPolicyPath = std::vector<std::string_view>;

	/// Settings that must never be scene-overridden, matched by catalog address prefix.
	inline const std::vector<SettingPolicyPath> kSettingBlacklist = {
		{ "DeveloperTools" },
		{ "ExponentialHeightFog", "volumetricGridPixelSize" },
		{ "ExponentialHeightFog", "volumetricGridSizeZ" },
		{ "ExponentialHeightFog", "volumetricFarGridPixelSize" },
		{ "ExponentialHeightFog", "volumetricFarGridSizeZ" },
		{ "ExponentialHeightFog", "volumetricShadowBias" },
		{ "ExponentialHeightFog", "volumetricDepthDistributionScale" },
		{ "ExponentialHeightFog", "volumetricHistoryWeight" },
		{ "ExponentialHeightFog", "volumetricHistoryMissSampleCount" },
		{ "ExponentialHeightFog", "volumetricSampleJitterMultiplier" },
		{ "ExponentialHeightFog", "volumetricUpsampleJitterMultiplier" },
		{ "ImageBasedLighting", "DisableInInteriors" },
		{ "ImageBasedLighting", "DisableInWorldMap" },
		{ "ImageBasedLighting", "DisableInLoadingScreen" },
		{ "PostProcessing", "Border" },
		// Auto-enabled each frame from its inputs, so a scene value would never be retained.
		{ "PostProcessing", "Composite" },
		{ "PostProcessing", "Depth of Field", "HighlightShape" },
		{ "PostProcessing", "Motion Blur", "VelocityScale" },
		// Shader defines: a change recompiles every SSGI compute shader on the render thread.
		{ "ScreenSpaceGI", "HalfRes" },
		{ "ScreenSpaceGI", "QuarterRes" },
		{ "ScreenSpaceGI", "SliceCount" },
		{ "ScreenSpaceGI", "EnableSH" },
		{ "ScreenSpaceGI", "EnableREBLUR" },
		{ "ScreenSpaceReflections", "HalfRes" },
		{ "ScreenSpaceReflections", "EnableREBLUR" },
		{ "ScreenSpaceGI", "EnableGI" },
		// REBLUR diagnostic controls must not be scene-overridden.
		{ "ScreenSpaceGI", "Reblur", "EnableValidation" },
		{ "ScreenSpaceGI", "Reblur", "ReturnHistoryLength" },
		{ "ScreenSpaceGI", "Reblur", "SplitScreen" },
		{ "ScreenSpaceReflections", "Reblur", "EnableValidation" },
		{ "ScreenSpaceReflections", "Reblur", "ReturnHistoryLength" },
		{ "ScreenSpaceReflections", "Reblur", "SplitScreen" },
		// Debug section: backend log verbosity, read only at startup
		{ "Upscaling", "streamlineLogLevel" },
		{ "VolumetricLighting" },
		{ "CSUtility", "Scene Dof", "locked" },
		{ "CSUtility", "Scene Dof", "baseline" },
		{ "CSUtility", "Underwater Dof", "locked" },
		{ "CSUtility", "Underwater Dof", "baseline" },
		{ "CSUtility", "Underwater Dof", "values", "autoFocus" },
		{ "CSUtility", "Underwater Dof", "values", "autoFocusSettings" },
		{ "CSUtility", "Underwater Dof", "values", "mode" },
		{ "LightLimitFix", "ShowShadowOverlay" },
		{ "WetnessEffects", "CharacterSpotDebug" },
	};

	inline const std::vector<SettingPolicyPath> kLocationFeatureWhitelist = {
		{ "ExponentialHeightFog" },
		{ "HorizonFix" },
		{ "ImageBasedLighting" },
		{ "PostProcessing" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		{ "SkySync" },
		{ "SubsurfaceScattering" },
		{ "CSUtility" },
		{ "LightLimitFix", "EnableContactShadows" },
		{ "LightLimitFix", "EnableParticleContactShadows" },
		{ "LightLimitFix", "ContactShadowMaxSteps" },
		{ "LightLimitFix", "ContactShadowMaxDistance" },
		{ "LightLimitFix", "ContactShadowLength" },
		{ "LightLimitFix", "ContactShadowDepthThickness" },
		{ "LightLimitFix", "ContactShadowMinIntensity" },
		{ "VanillaFresnel" },
	};

	inline const std::vector<SettingPolicyPath> kTimeOfDayFeatureWhitelist = {
		{ "CloudShadows" },
		{ "ExponentialHeightFog" },
		{ "GrassLighting" },
		{ "ImageBasedLighting" },
		{ "PostProcessing" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		{ "Skylighting" },
		{ "SubsurfaceScattering" },
		{ "WetnessEffects" },
		{ "CSUtility" },
		{ "CloudRelight" },
		{ "ProceduralSun" },
		{ "Wind" },
	};
}
