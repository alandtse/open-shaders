#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "SceneHandoff.h"

namespace E11Handoff
{
	/** @brief Which banner Effects 11 shows over another feature's settings. */
	enum class LockBanner : uint8_t
	{
		None,
		HandBack,
		PostProcessing,
		LinearLighting,
		PhysicalSky,
		ProceduralSun,
		RainRefraction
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

	/** @brief A feature whose settings Effects 11 can own, and the lock it shows then. */
	struct LockableFeature
	{
		std::string_view shortName;
		bool Ownership::* owned;
		LockBanner banner;
	};

	inline constexpr std::array kLockableFeatures{
		LockableFeature{ GetShortName(Feature::IBL), &Ownership::imageBasedLighting, LockBanner::HandBack },
		LockableFeature{ GetShortName(Feature::CloudShadows), &Ownership::cloudShadows, LockBanner::HandBack },
		LockableFeature{ GetShortName(Feature::HeightFog), &Ownership::heightFog, LockBanner::HandBack },
		LockableFeature{ GetShortName(Feature::ProceduralAurora), &Ownership::proceduralAurora, LockBanner::HandBack },
		LockableFeature{ GetShortName(Feature::PhysicalSky), &Ownership::physicalSky, LockBanner::PhysicalSky },
		LockableFeature{ "LinearLighting", &Ownership::linearLighting, LockBanner::LinearLighting },
		LockableFeature{ "PostProcessing", &Ownership::postProcessing, LockBanner::PostProcessing },
		LockableFeature{ "ProceduralSun", &Ownership::proceduralSun, LockBanner::ProceduralSun },
		LockableFeature{ "RainRefraction", &Ownership::rainRefraction, LockBanner::RainRefraction },
	};

	/** @brief The entry for a CS short name, or null when Effects 11 never owns that feature's settings. */
	constexpr const LockableFeature* FindLockableFeature(std::string_view shortName)
	{
		for (const auto& entry : kLockableFeatures)
			if (entry.shortName == shortName)
				return &entry;
		return nullptr;
	}

	/** @brief The lock a feature's settings are under, by CS short name. */
	constexpr LockBanner FindLockBanner(std::string_view shortName, const Ownership& ownership)
	{
		const auto* entry = FindLockableFeature(shortName);
		return entry && ownership.*entry->owned ? entry->banner : LockBanner::None;
	}

	/** @brief Whether the feature's banner offers it back; Physical Sky also needs the Post Processing pipeline. */
	constexpr bool CanHandBack(Feature feature)
	{
		const auto* entry = FindLockableFeature(GetShortName(feature));
		return entry && entry->banner == LockBanner::HandBack;
	}
}
