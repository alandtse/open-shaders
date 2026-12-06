#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace Util::Rain
{
	inline constexpr float kHalfIntensityDensity = 1.0f;
	inline constexpr float kMinimumCalibratedWetness = 0.60f;
	inline constexpr float kUnspecifiedFadeInStart = 0.1f;
	inline constexpr float kMinimumSurfaceDryingFraction = 0.1f;

	/// Preserves variation between dense rain presets inside the shader's intensity range.
	inline float IntensityFromDensity(float density)
	{
		if (!std::isfinite(density) || density <= 0.0f)
			return 0.0f;
		return density / (density + kHalfIntensityDensity);
	}

	enum class PrecipitationKind
	{
		Unknown,
		Rain,
		Other
	};

	struct RainObservation
	{
		PrecipitationKind live = PrecipitationKind::Unknown;
		PrecipitationKind authored = PrecipitationKind::Unknown;
		std::optional<float> liveDensity;
		std::optional<float> authoredDensity;
		bool rainFlag = false;
		bool snowFlag = false;
		bool hasParticleData = false;
	};

	struct DetectedRain
	{
		float intensity = 0.0f;
		float density = 0.0f;
	};

	/// Identifies liquid rain and resolves the effective particle density.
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
		return { IntensityFromDensity(density), density };
	}

	/// Authored particle-density bounds from regular rain weather records.
	struct DensityRange
	{
		float minimum = std::numeric_limits<float>::infinity();
		float maximum = 0.0f;

		bool Include(float density)
		{
			if (!std::isfinite(density) || density <= 0.0f)
				return false;
			minimum = std::min(minimum, density);
			maximum = std::max(maximum, density);
			return true;
		}

		[[nodiscard]] bool HasSpread() const { return maximum > minimum; }
	};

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

	enum class RainStrength
	{
		None,
		Rain,
		Light,
		Moderate,
		Heavy
	};

	/// Splits the load order's regular rain density range into three strength bands.
	inline RainStrength ClassifyRainStrength(DetectedRain rain, const DensityRange* regularRainRange)
	{
		if (!std::isfinite(rain.intensity) || rain.intensity <= 0.0f)
			return RainStrength::None;
		if (!regularRainRange || !regularRainRange->HasSpread())
			return RainStrength::Rain;
		constexpr float moderateThreshold = 1.0f / 3.0f;
		constexpr float heavyThreshold = 2.0f / 3.0f;
		const float relativeDensity = TransitionWeight(regularRainRange->minimum, regularRainRange->maximum, rain.density);
		if (relativeDensity < moderateThreshold)
			return RainStrength::Light;
		if (relativeDensity < heavyThreshold)
			return RainStrength::Moderate;
		return RainStrength::Heavy;
	}

	/// One litre distributed over one square metre gives one millimetre of water depth.
	constexpr float EstimateRainRateMmPerHour(float dropsPerSquareMeterPerSecond, float millilitresPerDrop)
	{
		constexpr float secondsPerHour = 3600.0f;
		constexpr float millilitresPerLitre = 1000.0f;
		return dropsPerSquareMeterPerSecond * millilitresPerDrop * (secondsPerHour / millilitresPerLitre);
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
	inline SurfaceWetness SurfaceTargets(DetectedRain rain, const DensityRange* regularRainRange)
	{
		if (!std::isfinite(rain.intensity) || rain.intensity <= 0.0f)
			return {};
		if (!regularRainRange || !regularRainRange->HasSpread())
			return { 1.0f, 1.0f };
		const float relativeDensity = TransitionWeight(regularRainRange->minimum, regularRainRange->maximum, rain.density);
		const float wetness = std::lerp(kMinimumCalibratedWetness, 1.0f, relativeDensity);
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
