#pragma once

#include <nlohmann/json.hpp>

namespace LightLimitFixSunShadows
{
	/** @brief Experimental sun shadow lookup options. */
	struct Settings
	{
		bool TexelSized = false;
		bool SmoothEdges = false;
	};
	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, TexelSized, SmoothEdges)

	/** @brief Writes the options into the Light Limit Fix constant buffer. */
	template <class PerFrame>
	void Apply(const Settings& a_settings, PerFrame& a_perFrame)
	{
		a_perFrame.TexelSizedSunShadows = a_settings.TexelSized ? 1u : 0u;
		a_perFrame.SmoothSunShadowEdges = a_settings.SmoothEdges ? 1u : 0u;
	}
}
