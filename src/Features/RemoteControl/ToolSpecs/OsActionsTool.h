#pragma once

namespace DevBenchBridge::ToolSpecs
{
	/** Devbench descriptor JSON for openshaders.osactions. {brand} is expanded at registration. */
	inline constexpr const char* kOsActionsTool =
		R"({"description":")"
		R"(Calls the actual SKSE OSAP "os.actions" service (IOSActionsService001, see API.md) -- the same in-process interface another plugin gets, not a re-implementation. )"
		R"(Actions are named on/off targets (menu.main, menu.editor, overlay.performance, effects.enabled, effects11.enabled, effects11.editor when Effects 11 is built); hotkeys are the {brand} menu hotkey setting names. )"
		R"(method: list returns {generation, actions:[{id,state}], hotkeys:[{id,enabled}]}; state is unavailable|inactive|active from the last frame's snapshot. )"
		R"(request queues id+active and returns {result, ticket}; result pending means it applies next frame, so call poll with the ticket for ok|unavailable|failed. Nothing waits for a frame. )"
		R"(setHotkey sets plugin's own mask for hotkey id (enabled:false suppresses it without touching the saved binding; it stays suppressed while any plugin disables it). )"
		R"(Results: ok, pending, unknownId, unavailable, queueFull, invalidArgs, expired, failed.")"
		R"(,"inputSchema":{
	"type": "object",
	"properties": {
		"method": {"type":"string","enum":["list","request","poll","setHotkey"]},
		"id": {"type":"string","description":"Action id for request, hotkey id for setHotkey."},
		"active": {"type":"boolean","description":"request: open/enable (true) or close/disable (false)."},
		"ticket": {"type":"integer","minimum":1,"description":"poll: ticket returned by request."},
		"plugin": {"type":"string","description":"setHotkey: the calling plugin's name, which owns the mask. Defaults to devbench."},
		"enabled": {"type":"boolean","description":"setHotkey: false to suppress, true to release this plugin's suppression."}
	},
	"required": ["method"]
})"
		R"(})";
}
