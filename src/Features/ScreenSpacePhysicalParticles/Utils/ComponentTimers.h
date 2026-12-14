#pragma once

#include "Feature.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"

#include <string>
#include <vector>

namespace ScreenSpacePhysicalParticles
{
	inline constexpr std::string_view kCoreTimerPrefix = "SSPP::";

	/** @brief Profiler prefixes of SSPP and of every loaded feature that registered particles with it; SSPP's comes first. */
	inline std::vector<std::string> ComponentTimerPrefixes()
	{
		std::vector<std::string> prefixes{ std::string(kCoreTimerPrefix) };
		for (const auto& info : Core::ParticleRuntime::GetSingleton().FeatureInfos()) {
			if (Feature::FindFeatureByShortName(info.stableKey))
				prefixes.push_back(info.stableKey + "::");
		}
		return prefixes;
	}
}
