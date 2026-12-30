#pragma once

namespace DevBenchBridge::ToolSpecs
{
	/** Devbench descriptor JSON for openshaders.actions. {brand} is expanded at registration. */
	inline constexpr const char* kActionsTool =
		R"({"description":")"
		R"(Devbench-registered one-shot commands and read-only queries -- the imperative/derived-state counterpart to openshaders.feature's settings get/set. A feature exposes these via FEATURE_COMMAND/FEATURE_QUERY in its Feature::RegisterUxActions() override (see Utils/DevBenchUx.h); )"
		R"(every feature also gets two built-in queries for free: matchesPerformanceProfile and profilePreviewText (params: profile=performance|balanced|quality), )"
		R"(mirroring Feature::MatchesPerformanceProfile/GetProfilePreviewText so a profile button's highlighted/tooltip state is readable without re-deriving it from raw settings. Upscaling runtimeUpgradeStatus reports device-query/context-confirmed runtime upgrade availability, provider identity, boot selection, last dispatched path and failure reason. Action-dispatched. listCommands/listQueries: params shortName, )"
		R"(returns [{name,description}]. invokeCommand: params shortName, name, args (object, optional) -- queued onto the render thread, fire-and-forget. )"
		R"(SkySync skyNorth reports the cell and applied sky rotations and the world-space sun direction. LightLimitFix reloadShadowMeshExclusions rereads point-light NIF lists. Its shadowMeshExclusions query reports loaded files, invalid files, unresolved models and skipped draws. )"
		R"(invokeQuery: params shortName, name, args (object, optional) -- waits up to 5000ms for the render thread and returns the result. Unknown shortName/name returns a plain error, never a crash. SceneManager queries presets and presetSceneSettings expose startup activation, the preset load order including disabled packs, missing settings by feature, and selected scene values; commands managePreset, copyPresetSettings, copyPresetRecords and deletePresetSettings use the Presets page backend. InteriorSun query windowShadows reports previewAllocated and the displayed previewCascades. Wind command setTreeBendEnabled takes mesh (string) and enabled (boolean), changing broad bending independently of leaf flutter.")"
		R"(,"inputSchema":{
	"type": "object",
	"properties": {
		"action": {
			"type": "string",
			"description": "List registered actions, queue a command, or wait for a query; both run on the render thread.",
			"enum": ["listCommands","listQueries","invokeCommand","invokeQuery"]
		},
		"shortName": {"type":"string"},
		"name": {"type":"string","description":"Registered action name. SceneManager presets, SkySync skyNorth, Upscaling runtimeUpgradeStatus and LightLimitFix shadowMeshExclusions are read-only queries. The presets query includes missingSettings per pack, grouped by feature. These queries and the LightLimitFix reloadShadowMeshExclusions command take no args."},
		"args": {"type":"object","properties":{"mesh":{"type":"string","description":"Mesh path for Wind setTreeBendEnabled."},"enabled":{"type":"boolean","description":"Wind bending state or automatic startup activation in SceneManager managePreset action=automatic. New installs take priority for scenes and Base Settings. Among presets discovered together, Auto Apply favors Post Processing or E11. Shipped defaults require manual activation."},"id":{"type":"string","description":"SceneManager preset ID. A startup where the pack is absent clears its choices."},"settings":{"type":"array","items":{"type":"string"},"description":"Stable scene keys for copyPresetSettings, or JSON pointer leaves for copyPresetRecords and deletePresetSettings."},"file":{"type":"string","description":"Relative preset payload path for copyPresetRecords or deletePresetSettings."},"overwrite":{"type":"boolean","description":"copyPresetSettings and copyPresetRecords replace existing selected User Settings when true."},"replaceConflicts":{"type":"boolean","description":"managePreset action=apply is refused without this when the chosen preset would disable one that cannot run beside it."},"entireFile":{"type":"boolean","description":"deletePresetSettings removes the backing file when true."}}}
	}
})"
		R"(})";
}
