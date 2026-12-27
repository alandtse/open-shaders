#pragma once

namespace DevBenchBridge::ToolSpecs
{
	/** Devbench descriptor JSON for openshaders.feature. {brand} is expanded at registration. */
	inline constexpr const char* kFeatureTool =
		R"({"description":")"
		R"(All {brand} graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off, read live diagnostics, )"
		R"(read/write runtime-only debug flags. Action-dispatched. list: returns an array of {name,shortName,loaded,version,category,isCore,supportsVR,inMenu,favorite,enabledAtBoot}; )"
		R"(features with restart-gated settings also include restartFields:[{key,label,pending}], and a loaded feature whose settings another feature controls includes settingsLock:{owner,reason,canHandBack}. )"
		R"(handoff: params shortName, enabled (required boolean); true gives a feature Effects 11 replaces back to {brand} and false returns it, the same as Control with {brand}; saved for the active preset pack, and refused when nothing can hand the feature off. )"
		R"(get: params shortName, returns {shortName, settings}, settings being the )"
		R"(SaveSettings blob (null if the feature has no override: it has no settings for set or reset to change, and set refuses a null settings). Anti-Lag 2 is automatic for a supported FSR Frame Generation session, with no independent setting or FPS cap. )"
		R"(UnifiedWater has no tunable settings. Diagnostics reports waterDataReady after successful initialization. )"
		R"(GrassLighting.EnableNewLightingModel (integer 0/1, default 0), shown as Thin-Surface Grass Lighting, opts into thin-surface scattering, canopy occlusion and clump shading; 0 retains legacy grass lighting without disabling rendering optimizations. )"
		R"(DeveloperTools owns RenderDoc capture settings under RenderDoc, including restart-gated Enable RenderDoc Capture; legacy top-level RenderDoc settings migrate automatically. )"
		R"(Upscaling exposes enableDLSSFrameGen (boolean, default false); )"
		R"(existing configurations must opt in explicitly and restart to use NVIDIA DLSS-G. )"
		R"(Neural Rendering material strengths also apply at reduced Model Scale through source-resolution compositing; full-size models retain provider protection. )"
		R"(PostProcessing includes cinematic_camera settings for the optional linked physical camera; )"
		R"(use get/set with shortName PostProcessing to inspect or change them without saving. LinearLighting uses Jiaye's per-channel diffuse calibration with fixed gamma 2.2, reflectance 0.5 at encoded 0.5, )"
		R"(and white reflectance 1.0. These calibration values are not settings. PBR texture inputs bypass calibration. )"
		R"(Scene storage gamma is fixed at 1.6. conversionSaturation (0-1, default 0.92) compensates gamma-authored inputs entering linear lighting, including diffuse, tint, lights, effects, sky, fog, water and cached weather colors. It preserves linear-sRGB luminance and neutral colors; )"
		R"(1 is unchanged. Glowmap samples, material emissive colors, and already-linear material and light inputs bypass it; converted shared lighting still affects PBR surfaces. )"
		R"(Scene storage and gamma round trips do not apply compensation again. ambientMult (0-5, default 1.0) scales ambient lighting. CSUtility atmosphere settings include independent sky/cloud brightness, )"
		R"(saturation and gamma, vanilla fog intensity (opacity multiplier), volumetric lighting intensity and sun glare intensity (0 off, 1 unchanged), useAmbientEffectLighting (boolean, default true; )"
		R"(replaces weather Effect Lighting and )"
		R"(Sky )"
		R"(Statics lighting with ambient/IBL plus shadowed directional light), effects brightness and sky static brightness (0-2, defaults 0.75 and 0.50 respectively; Effects 11 controls the meshes it classifies as volumetric fog; )"
		R"(1 unchanged at the center) and sky static transparency (0 unchanged, 1 fully transparent). CSUtility Materials applies fireEffectMult, fireBrightness, fireSaturation, fireEffectCurve, fireTint and fireColorPreservation to all fire effects. )"
		R"(Active Effects 11 overrides fireEffectMult and fireEffectCurve. CSUtility Light and Materials color controls are nested objects containing saturation (0-2, )"
		R"(default 1) and gammaOffset (-1 to 1, default 0): sceneColor, ambientLightColor, directionalLightColor, pointLightColor, linearPointLightColor, spotlightColor, linearSpotlightColor, )"
		R"(omnidirectionalBulbColor, linearOmnidirectionalBulbColor, emitColor, )"
		R"(and glowmapColor. InteriorSun.WindowGlowMultiplier (0-5, default 1) scales interior shapes with External Emittance, Own Emit and a diffuse texture matching a rule in InteriorSun/*.json, including its mesh filters. )"
		R"(InteriorSun.MaximumOpeningWidth limits physical openings to gaps with opposing edges within that width in game units. Zero keeps the full enclosed opening. InteriorSun.TraceOpeningRims (boolean, default false) clips physical openings against native shadow depth for irregular rims. )"
		R"(Interior sunlight and its shadows are automatically suppressed in a loaded cell with no mapped pane or detected physical opening. Query windowShadows.sunSuppressed to see the result. )"
		R"(Atmosphere > Effects exposes effectLightingMult, effectLightingColor (combined lighting) and effectColor (source lighting). sceneColor adjusts lighting and atmosphere inputs. The atmosphere also exposes )"
		R"(skyStaticColor and sunGlareColor with the same object shape, plus fogSaturation and vlSaturation (0-2, default 1). Existing sky/cloud saturation, )"
		R"(gamma offsets and opacity controls retain their meanings. set: params shortName, settings (object) — a partial blob merged over the current settings, so it MUST use the same shape as get's settings, )"
		R"(including nested groups (e.g. LightLimitFix's shadow settings live under settings.ShadowSettings.*, NOT at the top level; )"
		R"(its flicker-shadow keys are TolerantSplitCache, FlickerShadowMode (0 live, 1 pinned, 2 warped), WarpVisibilityGate, WarpZeroDemandSkip, )"
		R"(SpotLitRegion (scores spot lights by the frustum they light), DemandTileCap (holds weakly lit lights at a quarter-size tile), ProtectPlayerShadows (ranks lights that reach the player first and lets one with no usable atlas tile, any with the atlas off, redraw past the budget, and redraws seated ones still showing a moving body's last pose, the player's or an on-screen character's, past the budget while the shadow atlas is on), SkipFlameEnclosure (leaves a light's own flame holder out of its shadow) and FadeShadowSwaps (cross-fades a shadow when its slot changes hands)). Keys the feature does not define are rejected with unknownKeys rather than silently ignored; )"
		R"(call get first if unsure of the shape. Restart-gated keys (see list's restartFields) apply on the next launch, )"
		R"(so verify with get rather than assuming a set took effect immediately. reset: params shortName, calls RestoreDefaultSettings; with key (and path, empty for a top-level setting) it restores only that one catalogued setting, the same as the right-click Reset to default in the menu. toggle: params shortName, enabled (boolean, )"
		R"(OPTIONAL — omit to flip the current loaded state); )"
		R"(flips Feature::loaded. Rejects enabling a feature unsupported on the current runtime unless Developer Mode is on, )"
		R"(which force-enables it with a logged warning instead. Rejects enabling a feature that was not loaded at boot or turned itself off during boot (a missing companion plugin or a conflicting mod), )"
		R"(since its resources were never set up; )"
		R"(enable it with boot and restart. diagnostics: params shortName, returns the feature's live runtime stats via GetDiagnostics (an empty object if the feature does not override it); )"
		R"(use this instead of adding a new inspect kind for a new counter. Upscaling FSR-session diagnostics include antiLag2Active (boolean, accepted driver enable state; not measured latency). runtimeGet: params shortName, returns {shortName, flags}, flags being the feature's live runtime-only debug flags via GetRuntimeFlags as {name: bool} (an empty object if the feature does not override it) — these are deliberately never persisted to )"
		R"(SettingsUser.json (e.g. a debug instrumentation toggle that would otherwise cost every user extra GPU work on every load), so 'set' cannot reach them and they reset to their code default on every relaunch. runtimeSet: params shortName, name (string), value (boolean) — sets one flag via )"
		R"(SetRuntimeFlag; fails with an error if the feature has no runtime flag by that name (call runtimeGet first to see valid names). favorite: params shortName, enabled (required boolean); )"
		R"(automatically saves favorite status for a loaded menu feature. Unloaded favorites retain their status but remain in Unloaded Features and cannot be changed until loaded. boot: params shortName, enabled (required boolean); )"
		R"(automatically saves whether the feature loads next launch, without changing its current loaded state. Both actions persist only the selected preference and preserve unrelated unsaved settings; failures return an error.")"
		R"(,"inputSchema":{
	"type": "object",
	"properties": {
		"action": {
			"type": "string",
			"enum": ["list","get","set","reset","toggle","diagnostics","runtimeGet","runtimeSet","favorite","boot","handoff"]
		},
		"shortName": {"type":"string"},
		"path": {"type":"string", "description":"reset only: catalogue settingPath of the setting to restore, empty for a top-level one"},
		"key": {"type":"string", "description":"reset only: catalogue settingKey; restores just that setting instead of the whole feature"},
		"settings": {
			"type": "object",
			"description": "Partial )"
		R"(SaveSettings object in the shape of get's settings. GrassLighting.EnableNewLightingModel is integer 0/1, default 0. DeveloperTools capture settings are nested under RenderDoc. Upscaling exposes enableDLSSFrameGen (boolean, default false, )"
		R"(restart required). Upscaling Neural Rendering material strengths live under settings.neuralRenderingTuning.materialStrength (the master switch), strengthSkin, strengthHair, strengthEyes, )"
		R"(strengthFoliage, strengthLandscape, strengthCloth, strengthMetal and strengthOther (each 0 to 1) and strengthEdgeSoftness (0 to 4 pixels), and per-material detail edits live under structureSkin, structureHair, structureEyes, )"
		R"(structureFoliage, structureLandscape, structureCloth, structureMetal and structureOther (each 0 to 1, full model size only); )"
		R"(reduced modelScale uses these strengths at source resolution in the compositor, including edge softness, without allocating a provider control mask. )"
		R"(read the live state and the active strengths and structure values back with the neuralRenderingStatus query. The material map debug view adds settings.neuralRenderingTuning.showMaterialMap (boolean), )"
		R"(materialMapMode (0 category colours, 1 strength ramp) and materialMapFilter (bitmask of the categories it draws: bit 0 None, 1 )"
		R"(Skin, 2 Hair, 3 Eyes, 4 Foliage, 5 Landscape, 6 Cloth, 7 Metal; the low eight bits only). Eye-staggered gain reuse is settings.neuralRenderingTuning.skipFrameReuse (boolean, default false; )"
		R"(VR only, on in the Performance profile, and forced off while frame generation is active; flat has settings.neuralRenderingTuning.flatReuseInterval, 1 to 4, default 1, which runs the model once per that many frames and carries its gain between, falling back to the model on a frame where the camera turned past flatReuseMaxTurnDegrees (default 1) or moved past flatReuseMaxMoveUnits (default 12), 0 disabling each) with settings.neuralRenderingTuning.skipFrameInterval (VR, 2 to 4, default 2, and the Performance profile moves a default 2 to 3: frames between model runs on each eye while the stagger is on) and settings.neuralRenderingTuning.skipFrameGapMode (0 notify the model, 1 reset the eye's history); )"
		R"(read the live state and the per-eye reuse from the neuralRenderingStatus query. PostProcessing exposes cinematic_camera including Enabled, Lens.FocalLengthMM, )"
		R"(Lens.FNumber and Exposure.ISO. Linear Lighting is optional in Post Processing mode and required by Physical Sky. LinearLighting keys: enableLinearLighting (integer, 0/1, default 1), enableACEScg (integer, 0/1), conversionSaturation (number, 0-1, default 0.92), ambientMult (number, 0-5, )"
		R"(default 1.0). CSUtility atmosphere keys: useAmbientEffectLighting (boolean), skyBrightness, cloudBrightness, skySaturation, cloudSaturation, skyGammaOffset, cloudGammaOffset, effectBrightness, )"
		R"(skyStaticBrightness, skyStaticTransparency, fogGammaOffset, fogAlphaGammaOffset, fogIntensity, vlGammaOffset, vlIntensity, )"
		R"(sunGlareIntensity. CSUtility water.shallowWaterStrength (0-1, default 0) increases shallow surface visibility. CSUtility directionalLightMult and vlIntensity apply only in exterior cells. )"
		R"(CSUtility fireEffectMult (0-10), fireBrightness (0-4), fireSaturation (0-2) and fireEffectCurve (0.1-8) default to 1. fireTint (RGB array, 0-1) defaults to white. fireColorPreservation (0-1) defaults to 0. )"
		R"(CSUtility Light and Materials color controls are nested objects containing saturation (0-2, default 1) and gammaOffset (-1 to 1, default 0): sceneColor, ambientLightColor, )"
		R"(directionalLightColor, pointLightColor, linearPointLightColor, spotlightColor, linearSpotlightColor, omnidirectionalBulbColor, linearOmnidirectionalBulbColor, emitColor, )"
		R"(and glowmapColor. InteriorSun.WindowGlowMultiplier (0-5, default 1) scales interior shapes with External Emittance, Own Emit and a diffuse texture matching a rule in InteriorSun/*.json, including its mesh filters. )"
		R"(InteriorSun.MaximumOpeningWidth limits physical openings to gaps with opposing edges within that width in game units. Zero keeps the full enclosed opening. InteriorSun.TraceOpeningRims (boolean, default false) clips physical openings against native shadow depth for irregular rims. )"
		R"(Interior sunlight and its shadows are automatically suppressed in a loaded cell with no mapped pane or detected physical opening. Query windowShadows.sunSuppressed to see the result. )"
		R"(Atmosphere > Effects exposes effectLightingMult, effectLightingColor (combined lighting) and effectColor (source lighting). sceneColor adjusts lighting and atmosphere inputs. The atmosphere also exposes )"
		R"(skyStaticColor and sunGlareColor with the same object shape, plus fogSaturation and vlSaturation (0-2, default 1). Existing sky/cloud saturation, )"
		R"(gamma offsets and opacity controls retain their meanings."
		},
		"enabled": {"type":"boolean"},
		"name": {"type":"string"},
		"value": {"type":"boolean"}
	},
	"oneOf": [
		{
			"properties": {
				"action": {
					"enum": ["favorite","boot","handoff"]
				},
				"shortName": {"minLength":1}
			},
			"required": ["action","shortName","enabled"]
		},
		{
			"properties": {
				"action": {
					"not": {
						"enum": ["favorite","boot","handoff"]
					}
				}
			}
		}
	]
})"
		R"(})";
}
