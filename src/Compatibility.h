#pragma once

#include "I18n/I18n.h"

#include <array>

/**
 * @file Compatibility.h
 * @brief Plugins that cannot run alongside Open Shaders.
 *
 * Upstream keeps this list inline in XSEPlugin.cpp. An upstream sync that adds
 * an entry there must translate it into the table below, or the block silently
 * stops applying.
 */
namespace Compatibility
{
	/** @brief A blocked plugin and, where known, why it is blocked. */
	struct IncompatiblePlugin
	{
		const wchar_t* dll;         ///< Path relative to the game root.
		std::string_view reason{};  ///< Shown to the user; empty when the rationale is not recorded.
	};

	/** @brief Returns the startup blocklist with reasons in the active language. */
	inline auto GetIncompatiblePlugins()
	{
		return std::to_array<IncompatiblePlugin>({ { L"Data/SKSE/Plugins/ShaderTools.dll" },
			{ L"Data/SKSE/Plugins/SSEShaderTools.dll" },
			{ L"Data/SKSE/Plugins/SkyrimUpscaler.dll" },
			{ L"Data/SKSE/Plugins/EVLaS.dll", "superseded by Sky Sync" },
			{ L"Data/SKSE/Plugins/AELAS.dll", "superseded by Sky Sync" },
			{ L"Data/SKSE/Plugins/SSEReShadeHelper.dll" },
			{ L"Data/SKSE/Plugins/TAASharpen.dll" },
			{ L"Data/SKSE/Plugins/NVIDIA_Reflex.dll" },
			{ L"Data/SKSE/Plugins/MARA.dll" },
			{ L"Data/SKSE/Plugins/NativeMeshLightFlickerFix.dll",
				"superseded by Light Limit Fix; both replace the same lighting hooks" },
			{ L"Data/SKSE/Plugins/NativeWaterLightStabilizer.dll",
				"superseded by Sky Reflection and Light Limit Fix" },
			{ L"Data/SKSE/Plugins/HorizonFix.dll", "superseded by Extended Horizon; both draw the distant water skirt" },
			{ L"Data/SKSE/Plugins/intellightent-ng.dll" },
			{ L"Data/SKSE/Plugins/DynamicWetness.dll" },
			{ L"Data/SKSE/Plugins/DripSim.dll" },
			{ L"Data/SKSE/Plugins/DripSimRain.dll" },
			{ L"Data/SKSE/Plugins/FasterLighting.dll" },
			{ L"Data/SKSE/Plugins/ShadowFixes.dll", "superseded by the built-in shadow engine fixes" },
			{ L"Data/SKSE/Plugins/skyrim-runtime-extender/reversed_z.dll", "superseded by the built-in Reverse Z; both reverse depth and break every shader" } });
	}

	/** @brief A plugin with a minimum file version requirement. */
	struct OutdatedPlugin
	{
		const wchar_t* dll;             ///< Path relative to the game root.
		REL::Version minimumVersion;    ///< Oldest file version that may coexist with Open Shaders.
		std::string_view reason{};      ///< Shown to the user; empty when the rationale is not recorded.
		bool blockUnreadableVersion{};  ///< Also blocks a present DLL whose version cannot be read.
	};

	/** @brief Version-probed at startup without loading the DLL; any hit disables all hooks and features. */
	inline auto GetOutdatedPlugins()
	{
		return std::to_array<OutdatedPlugin>({ { L"Data/SKSE/Plugins/SexLabUtil.dll", REL::Version(2, 0, 0, 0), "use SexLab P+ instead" },
			{ L"Data/SKSE/Plugins/SkyrimDiag.dll", REL::Version(0, 2, 83, 0),
				T("compatibility.tullius_ctd_logger", "Tullius CTD Logger can freeze Skyrim for over a second while writing a diagnostic dump during gameplay"), true } });
	}
}
