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
		{ "ImageBasedLighting", "DisableInInteriors" },
		{ "ImageBasedLighting", "DisableInWorldMap" },
		{ "ImageBasedLighting", "DisableInLoadingScreen" },
		{ "InteriorSun", "GlobalDirectionalIntensity" },
		{ "InteriorSun", "GlobalVolumetricIntensity" },
		{ "LinearLighting", "enableACEScg" },
		{ "PhysicalSky", "enableAllExteriorCells" },
		{ "PhysicalSky", "forceEnableAllInteriorCells" },
		{ "PhysicalSky", "fallbackZBottom" },
		{ "PhysicalSky", "planetRadius" },
		{ "PhysicalSky", "atmosphereRadius" },
		{ "PhysicalSky", "halfResApShadow" },
		{ "PhysicalSky", "aerosolType" },
		{ "PhysicalSky", "aerosolLoading" },
		{ "PhysicalSky", "aerosolHumidity" },
		{ "PhysicalSky", "rayMarchRange" },
		{ "PhysicalSky", "shadowVolumeRange" },
		{ "PhysicalSky", "marchStepScale" },
		{ "PhysicalSky", "cloudAmbientSHOnly" },
		{ "PhysicalSky", "cloudHalfResTrace" },
		{ "PhysicalSky", "cloudFastReconstruction" },
		{ "PhysicalSky", "cloudCascadeShadows" },
		{ "PhysicalSky", "cloudNoise" },
		{ "PhysicalSky", "cloudLayer", "cirrus", "uvSize" },
		{ "PhysicalSky", "cloudRelightMix" },
		{ "PhysicalSky", "cloudOriginalMix" },
		{ "PhysicalSky", "silverLiningMix" },
		{ "PhysicalSky", "silverLiningSpread" },
		{ "PhysicalSky", "cloudShadowRemapRange" },
		{ "PhysicalSky", "cloudMap", "type" },
		{ "PhysicalSky", "cloudMap", "localTexelSize" },
		{ "PhysicalSky", "cloudMap", "texture" },
		{ "PhysicalSky", "cloudMap", "procedural", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "local" },
		{ "PhysicalSky", "cloudMap", "procedural", "localMaskPath" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "heightFromCoverage" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "localBlendMode" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "primary", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "secondary", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "coverageGain", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "coverageGain", "exponent" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modeling", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modelingGain", "noise" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "modelingGain", "exponent" },
		{ "PhysicalSky", "cloudMap", "procedural", "parameters", "heightVariation", "noise" },
		{ "PostProcessing", "Border" },
		// Auto-enabled each frame from its inputs, so a scene value would never be retained.
		{ "PostProcessing", "Composite" },
		{ "PostProcessing", "Depth of Field", "HighlightShape" },
		{ "PostProcessing", "Motion Blur", "VelocityScale" },
		// Shader defines: a change recompiles every SSGI compute shader on the render thread.
		{ "ScreenSpaceGI", "ResolutionMode" },
		{ "ScreenSpaceGI", "EnableGI" },
		{ "ScreenSpaceGI", "EnableTemporalDenoiser" },
		{ "ScreenSpaceGI", "EnableExperimentalSpecularGI" },
		// Debug section: backend log verbosity, read only at startup
		{ "Upscaling", "streamlineLogLevel" },
		{ "VolumetricLighting" },
		{ "ViewAtmosphere" },
		{ "CSUtility", "Scene Dof", "locked" },
		{ "CSUtility", "Scene Dof", "baseline" },
		{ "CSUtility", "Underwater Dof", "locked" },
		{ "CSUtility", "Underwater Dof", "baseline" },
		{ "CSUtility", "Underwater Dof", "values", "autoFocus" },
		{ "CSUtility", "Underwater Dof", "values", "autoFocusSettings" },
		{ "CSUtility", "Underwater Dof", "values", "mode" },
		{ "LightLimitFix", "ShowShadowOverlay" },
		{ "ScreenSpaceGI", "DebugUseUnjitteredCameraReconstruction" },
		{ "ScreenSpaceGI", "ResourceProfile" },
		{ "WetnessEffects", "CharacterSpotDebug" },
	};

	inline const std::vector<SettingPolicyPath> kLocationFeatureWhitelist = {
		{ "ExponentialHeightFog" },
		{ "ExtendedHorizon" },
		{ "ImageBasedLighting" },
		{ "InteriorSun", "DetectOpenings" },
		{ "InteriorSun", "TraceOpeningRims" },
		{ "InteriorSun", "MinimumOpeningWidth" },
		{ "InteriorSun", "MaximumOpeningWidth" },
		{ "InteriorSun", "MinimumDepthDrop" },
		{ "InteriorSun", "MinimumRimCoverage" },
		{ "InteriorSun", "InteriorDirectionalIntensity" },
		{ "InteriorSun", "InteriorVolumetricIntensity" },
		{ "LinearLighting" },
		{ "PhysicalSky" },
		{ "PostProcessing" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		{ "SkySync" },
		{ "SnowCover" },
		{ "SubsurfaceScattering" },
		{ "CSUtility" },
		{ "VanillaFresnel" },
	};

	/// Interior and location scenes may set these; a path missing from the other whitelists applies only while the player is indoors.
	inline const std::vector<SettingPolicyPath> kInteriorFeatureWhitelist = {
		{ "SkySync" },
	};

	inline const std::vector<SettingPolicyPath> kTimeOfDayFeatureWhitelist = {
		{ "CloudShadows" },
		{ "ExponentialHeightFog" },
		{ "GrassLighting" },
		{ "ImageBasedLighting" },
		{ "LinearLighting", "ambientMult" },
		{ "PhysicalSky" },
		{ "PhysicalSnow" },
		{ "PostProcessing" },
		{ "ProceduralAurora" },
		{ "RealRain" },
		{ "ScreenSpaceGI" },
		{ "ScreenSpaceShadows" },
		{ "Skylighting" },
		{ "SnowCover" },
		{ "SubsurfaceScattering" },
		{ "WetnessEffects" },
		{ "CSUtility" },
		{ "CloudRelight" },
		{ "ProceduralSun" },
		{ "Wind" },
	};
}
