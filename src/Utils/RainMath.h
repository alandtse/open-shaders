#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace Util::Rain
{
	inline constexpr float kHalfIntensityDensity = 1.0f;
	inline constexpr float kOrdinaryRainIntensityScale = 0.72f;
	inline constexpr float kUnspecifiedFadeInStart = 0.1f;
	inline constexpr float kMinimumSurfaceDryingFraction = 0.1f;

	/// Preserves variation between dense rain presets inside the shader's intensity range.
	inline float IntensityFromDensity(float density, bool thunder)
	{
		if (!std::isfinite(density) || density <= 0.0f)
			return 0.0f;
		return (density / (density + kHalfIntensityDensity)) * (thunder ? 1.0f : kOrdinaryRainIntensityScale);
	}

	enum class PrecipitationKind
	{
		Unknown,
		Rain,
		Other
	};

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
		const bool rainFallback = rain.hasParticleData && rain.rainFlag && !rain.snowFlag;
		if (!liquidParticles && !rainFallback)
			return {};
		const bool validLiveDensity = rain.live == PrecipitationKind::Rain && rain.liveDensity &&
		                              std::isfinite(*rain.liveDensity) && *rain.liveDensity > 0.0f;
		const bool validAuthoredDensity = rain.authoredDensity && std::isfinite(*rain.authoredDensity) && *rain.authoredDensity >= 0.0f;
		constexpr float defaultDensity = 1.0f;
		float density = validLiveDensity ? *rain.liveDensity : defaultDensity;
		if (validAuthoredDensity && (*rain.authoredDensity > 0.0f || !validLiveDensity))
			density = *rain.authoredDensity;
		return { IntensityFromDensity(density, rain.thunder), rain.thunder };
	}

	/// Converts a weather record's unsigned fade byte to transition progress.
	constexpr float NormalizeWeatherFade(std::uint8_t value)
	{
		return value / static_cast<float>(std::numeric_limits<std::uint8_t>::max());
	}

	/// Returns linear progress through a transition window.
	constexpr float TransitionWeight(float start, float end, float progress)
	{
		if (start >= end)
			return progress >= end ? 1.0f : 0.0f;
		return std::clamp((progress - start) / (end - start), 0.0f, 1.0f);
	}

	/// Returns the incoming rain weight shared by rain effects and surface wetting.
	constexpr float IncomingRainWeight(std::uint8_t fadeIn, float progress)
	{
		const float start = fadeIn == 0 ? kUnspecifiedFadeInStart : NormalizeWeatherFade(fadeIn);
		return TransitionWeight(start, 1.0f, progress);
	}

	/// Returns the outgoing rain weight up to the authored fade-out point.
	constexpr float OutgoingRainWeight(std::uint8_t fadeOut, float progress)
	{
		return 1.0f - TransitionWeight(0.0f, NormalizeWeatherFade(fadeOut), progress);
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
		std::uint8_t fadeIn, std::uint8_t fadeOut)
	{
		progress = std::isfinite(progress) ? std::clamp(progress, 0.0f, 1.0f) : 0.0f;
		if (progress >= 1.0f)
			return current;
		if (previous.wetness > 0.0f && current.wetness > 0.0f) {
			const float puddleProgress = current.puddles < previous.puddles ? progress * progress : progress;
			return { std::lerp(previous.wetness, current.wetness, progress), std::lerp(previous.puddles, current.puddles, puddleProgress) };
		}
		if (current.wetness > 0.0f) {
			const float build = IncomingRainWeight(fadeIn, progress);
			return { current.wetness * build, current.puddles * build * build };
		}
		const float dryStart = std::min(NormalizeWeatherFade(fadeOut), 1.0f - kMinimumSurfaceDryingFraction);
		const float retained = 1.0f - TransitionWeight(dryStart, 1.0f, progress);
		return { previous.wetness * retained, previous.puddles * std::sqrt(retained) };
	}

}
