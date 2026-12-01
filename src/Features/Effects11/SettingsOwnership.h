#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "SceneHandoff.h"

namespace E11Handoff
{
	/** @brief Which banner Effects 11 shows over another feature's settings. */
	enum class SettingsLock : uint8_t
	{
		None,
		Managed,
		LinearLighting
	};

	/** @brief The other features' settings Effects 11 currently owns; each flag holds its own condition. */
	struct Ownership
	{
		bool imageBasedLighting = false;
		bool cloudShadows = false;
		bool heightFog = false;
		bool proceduralAurora = false;
		bool physicalSky = false;
		bool linearLighting = false;
		bool postProcessing = false;
		bool proceduralSun = false;
		bool rainRefraction = false;
	};

	/** @brief The lock a feature's settings are under, by CS short name. */
	constexpr SettingsLock FindSettingsLock(std::string_view shortName, const Ownership& ownership)
	{
		struct Entry
		{
			std::string_view shortName;
			bool Ownership::* owned;
			SettingsLock lock = SettingsLock::Managed;
		};
		constexpr std::array entries{
			Entry{ GetShortName(Feature::IBL), &Ownership::imageBasedLighting },
			Entry{ GetShortName(Feature::CloudShadows), &Ownership::cloudShadows },
			Entry{ GetShortName(Feature::HeightFog), &Ownership::heightFog },
			Entry{ GetShortName(Feature::ProceduralAurora), &Ownership::proceduralAurora },
			Entry{ GetShortName(Feature::PhysicalSky), &Ownership::physicalSky },
			Entry{ "LinearLighting", &Ownership::linearLighting, SettingsLock::LinearLighting },
			Entry{ "PostProcessing", &Ownership::postProcessing },
			Entry{ "ProceduralSun", &Ownership::proceduralSun },
			Entry{ "RainRefraction", &Ownership::rainRefraction },
		};
		for (const auto& entry : entries)
			if (entry.shortName == shortName)
				return ownership.*entry.owned ? entry.lock : SettingsLock::None;
		return SettingsLock::None;
	}
}
