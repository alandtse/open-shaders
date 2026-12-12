#include "LightBleedFix.h"

#include "I18n/I18n.h"

#define I18N_KEY_PREFIX "feature.light_bleed_fix."

const char* LightBleedFix::GetUnavailableMessage() const
{
	return companionPluginDetected == false ?
	           T(TKEY("companion_missing"), "LightBleedFix.dll was not detected. Install and enable the Light Bleed Fix SKSE plugin, then restart the game.") :
	           nullptr;
}

void LightBleedFix::PostPostLoad()
{
	// Every SKSE plugin has loaded by now and the shader disk cache has not been validated yet,
	// so installing or removing the plugin invalidates the cache through regular feature validation.
	companionPluginDetected = GetModuleHandleW(L"LightBleedFix.dll") != nullptr;
	if (!*companionPluginDetected) {
		// An expected, benign disable, not a load failure: failedLoadedMessage stays unset.
		loaded = false;
	}
	logger::info("[Light Bleed Fix] Light Bleed Fix plugin {}, compatibility {}", *companionPluginDetected ? "detected" : "not detected", loaded ? "enabled" : "disabled");
}
