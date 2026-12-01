#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

#include "StringUtils.h"

namespace Util::Rain
{
	/// Preserves variation between dense rain presets inside the shader's intensity range.
	inline float IntensityFromDensity(float density, bool thunder)
	{
		if (!std::isfinite(density) || density <= 0.0f)
			return 0.0f;
		return (density / (density + 1.0f)) * (thunder ? 1.0f : 0.72f);
	}

	enum class PrecipitationKind
	{
		Unknown,
		Rain,
		Other
	};

	struct WeatherNameHints
	{
		bool rain = false;
		bool storm = false;
		bool nonLiquid = false;
	};

	/// Recognizes common English EditorID labels when authored cues are incomplete.
	inline WeatherNameHints WeatherHints(std::string_view editorID)
	{
		auto name = ToLowerAscii(editorID);
		std::erase_if(name, [](char c) { return c == '_' || c == '-' || c == ' '; });
		for (auto terrain = name.find("terrain"); terrain != std::string::npos; terrain = name.find("terrain", terrain))
			name.erase(terrain, 7);
		const bool nonLiquid = name.contains("blizzard") || name.contains("snowstorm") || name.contains("ashstorm") ||
		                       name.contains("sandstorm") || name.contains("duststorm") || name.contains("meteor");
		const bool storm = name.contains("rainstorm") || name.contains("thunderstorm") ||
		                   (name.contains("storm") && !name.contains("stormcloak"));
		return { name.contains("rain"), storm, nonLiquid };
	}

	/// A full-range, maximum-byte window is common on ordinary weather with no thunder sounds.
	constexpr bool HasThunderTiming(std::uint8_t start, std::uint8_t end, std::uint8_t frequency)
	{
		return end > start && frequency != 0 && !(start == 0 && end == 255 && frequency == 255);
	}

	struct RainObservation
	{
		PrecipitationKind live = PrecipitationKind::Unknown;
		PrecipitationKind authored = PrecipitationKind::Unknown;
		std::optional<float> liveDensity;
		std::optional<float> authoredDensity;
		bool rainFlag = false;
		bool snowFlag = false;
		bool hasParticleData = false;
		bool thunder = false;
		WeatherNameHints name;
	};

	struct DetectedRain
	{
		float intensity = 0.0f;
		bool storm = false;
	};

	/// Identifies liquid rain before using storm cues to interpret its severity.
	inline DetectedRain DetectWeather(const RainObservation& rain)
	{
		if (rain.live == PrecipitationKind::Other || rain.authored == PrecipitationKind::Other)
			return {};
		const bool liquidParticles = rain.live == PrecipitationKind::Rain || rain.authored == PrecipitationKind::Rain;
		const bool rainFallback = rain.hasParticleData && !rain.snowFlag && !rain.name.nonLiquid &&
		                          (rain.rainFlag || rain.name.rain || rain.name.storm);
		if (!liquidParticles && !rainFallback)
			return {};
		const bool storm = rain.thunder || (rain.name.storm && !rain.name.nonLiquid);
		const bool validLiveDensity = rain.live == PrecipitationKind::Rain && rain.liveDensity &&
		                              std::isfinite(*rain.liveDensity) && *rain.liveDensity > 0.0f;
		const bool validAuthoredDensity = rain.authoredDensity && std::isfinite(*rain.authoredDensity) && *rain.authoredDensity >= 0.0f;
		constexpr float defaultDensity = 1.0f;
		float density = validLiveDensity ? *rain.liveDensity : defaultDensity;
		if (validAuthoredDensity && (*rain.authoredDensity > 0.0f || !validLiveDensity))
			density = *rain.authoredDensity;
		return { IntensityFromDensity(density, storm), storm };
	}

	/// Returns the transition fraction where the game's incoming precipitation begins.
	constexpr float FadeInThreshold(std::int8_t fadeIn)
	{
		return std::clamp(1.0f + fadeIn / 255.0f, 0.0f, 1.0f);
	}

	struct SurfaceWetness
	{
		float wetness = 0.0f;
		float puddles = 0.0f;
	};

	/// Calculates the wetness and puddle fill when the weather is fully active.
	inline SurfaceWetness SurfaceTargets(float rainIntensity, bool thunder)
	{
		if (!std::isfinite(rainIntensity) || rainIntensity <= 0.0f)
			return {};
		if (thunder)
			return { 1.0f, 1.0f };
		const float wetness = std::min(rainIntensity, 1.0f);
		return { wetness, wetness * wetness };
	}

	/// Wets the surface during rain onset and lets standing water recede after the surface starts drying.
	inline SurfaceWetness BlendSurfaceWetness(SurfaceWetness previous, SurfaceWetness current, float progress,
		std::int8_t fadeIn, std::int8_t fadeOut)
	{
		progress = std::isfinite(progress) ? std::clamp(progress, 0.0f, 1.0f) : 0.0f;
		if (progress >= 1.0f)
			return current;
		if (previous.wetness > 0.0f && current.wetness > 0.0f) {
			const float puddleProgress = current.puddles < previous.puddles ? progress * progress : progress;
			return { std::lerp(previous.wetness, current.wetness, progress), std::lerp(previous.puddles, current.puddles, puddleProgress) };
		}
		if (current.wetness > 0.0f) {
			const float start = fadeIn == 0 ? 0.1f : FadeInThreshold(fadeIn);
			const float build = std::clamp((progress - start) / std::max(1.0f - start, 0.001f), 0.0f, 1.0f);
			return { current.wetness * build, current.puddles * build * build };
		}
		const float start = std::max(fadeOut / 255.0f, 0.0f);
		const float retained = 1.0f - std::clamp((progress - start) / (1.0f - start), 0.0f, 1.0f);
		return { previous.wetness * retained, previous.puddles * std::sqrt(retained) };
	}

}
