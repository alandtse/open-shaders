#pragma once

#include "Utils/MathUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

/**
 * @brief Storm wind shifts and the precipitation gust push. Pure functions of time and weather, shared with tests.
 *
 * Only rainy weather and windy snow shift. A shift is a wander of the wind direction and speed, bigger turns during some
 * gusts, and brief lulls. The game's own wind is never changed; the shifted wind drives the wind field's flow and the
 * snow and rain emitters, while the gust pattern keeps its orientation.
 */
namespace WindShift
{
	inline constexpr float kDegreesToRadians = std::numbers::pi_v<float> / 180.0f;
	inline constexpr float kMaxAngleDegrees = 150.0f;
	inline constexpr float kMaxSpeedScale = 3.0f;
	// Turns are scheduled in slots this long, each holding at most one gust-length event window.
	inline constexpr double kTurnSlotSeconds = 14.0;
	inline constexpr double kLullSlotSeconds = 11.0;
	// Pause between the turns of one gust.
	inline constexpr float kTurnGapSeconds = 0.6f;
	// Precipitation drift in world units per second at a full camera gust and a Precipitation Gust setting of 1.
	inline constexpr double kPrecipitationGustSpeed = 1500.0;

	struct Tuning
	{
		bool enabled = true;
		float turbulence = 1.0f;  // 0-2: constant wander of direction and speed (1 = about +/-20 degrees in a blizzard)
		float turnChance = 1.0f;  // 0-2: scales the chance a gust turns the wind (1 = 25% of rain gusts, 50% of snowstorm gusts)
		float maxAngle = 110.0f;  // degrees, the largest gust turn
		float snapMix = 0.3f;     // 0-1: share of turn edges that snap (about 0.3-0.6 s) instead of ramping (about 1.5-4 s)
		float lulls = 1.0f;       // 0-2: how often the wind briefly drops
	};

	struct Weather
	{
		float storminess = 0.0f;  // 0-1
		float rain = 0.0f;        // 0-1, how rainy the weather is, blended across weather changes
		float snow = 0.0f;        // 0-1, how snowy the weather is, blended the same way
		float baseSpeed = 0.0f;   // 0-1, the weather's wind speed
	};

	struct Shift
	{
		float angle = 0.0f;       // radians from the weather's direction
		float speedScale = 1.0f;  // multiplier on the weather's wind speed
		float turn = 0.0f;        // 0-1 envelope of the gust turn now
	};

	/** @brief A shift eased toward the raw one, for grass and trees; the time it was last advanced is pause-aware seconds. */
	struct SmoothedShift
	{
		float angle = 0.0f;
		float speedScale = 1.0f;
		double seconds = -1.0;
	};

	namespace Detail
	{
		inline uint32_t Hash(uint32_t a_value)
		{
			a_value ^= a_value >> 16;
			a_value *= 0x7feb352dU;
			a_value ^= a_value >> 15;
			a_value *= 0x846ca68bU;
			a_value ^= a_value >> 16;
			return a_value;
		}

		inline float Rand01(uint32_t a_slot, uint32_t a_salt)
		{
			return static_cast<float>(Hash(a_slot * 2654435761U + a_salt * 40503U) >> 8) * (1.0f / 16777216.0f);
		}

		/** @brief Attack / hold / release envelope, 0-1, with smooth edges. */
		inline float Envelope(float a_time, float a_attack, float a_hold, float a_release)
		{
			if (a_time <= 0.0f || a_time >= a_attack + a_hold + a_release)
				return 0.0f;
			if (a_time < a_attack)
				return Util::Smoothstep(0.0f, a_attack, a_time);
			if (a_time < a_attack + a_hold)
				return 1.0f;
			return 1.0f - Util::Smoothstep(a_attack + a_hold, a_attack + a_hold + a_release, a_time);
		}

		struct TurnSlot
		{
			uint32_t index = 0;
			double slotStart = 0.0;
			float presence = 0.0f;  // 0 = no event window in this slot
			float start = 0.0f;     // seconds from the slot start
			float duration = 0.0f;
		};

		inline TurnSlot GetTurnSlot(double a_slot, float a_storminess)
		{
			TurnSlot slot;
			slot.index = static_cast<uint32_t>(static_cast<int64_t>(a_slot));
			slot.slotStart = a_slot * kTurnSlotSeconds;
			// Soft edge, so a window fades in or out when storminess moves the chance, instead of popping.
			slot.presence = std::clamp((std::lerp(0.5f, 0.9f, a_storminess) + 0.05f - Rand01(slot.index, 1)) / 0.1f, 0.0f, 1.0f);
			const float slotLength = static_cast<float>(kTurnSlotSeconds);
			slot.duration = slotLength * std::lerp(std::lerp(0.3f, 0.4f, a_storminess), std::lerp(0.6f, 0.75f, a_storminess), Rand01(slot.index, 2));
			slot.start = (slotLength - slot.duration) * Rand01(slot.index, 3);
			return slot;
		}

		// Some slots turn the wind: one to three turns each with its own angle, speed-up and edges, a mix of snaps and ramps.
		// Every earlier slot whose turns can still be running is checked and overlapping turns are blended, so the angle never steps.
		inline void AddGustTurns(double a_seconds, float a_storminess, float a_chance, const Tuning& a_tuning, Shift& a_shift)
		{
			const double nowSlot = std::floor(a_seconds / kTurnSlotSeconds);
			// The longest chain: three turns of 4 s attack, 1.5 s hold, 4 s release and a 1 s gap.
			constexpr double kLongestChain = 31.5;
			const double firstSlot = nowSlot - std::ceil(kLongestChain / kTurnSlotSeconds) - 1.0;
			float envelopeSum = 0.0f, angleSum = 0.0f, scaleSum = 0.0f;
			for (double slotNumber = firstSlot; slotNumber <= nowSlot; slotNumber += 1.0) {
				const TurnSlot slot = GetTurnSlot(slotNumber, a_storminess);
				// Soft edges, so turns fade in and out as the weather moves the chance.
				const float weight = slot.presence * std::clamp((a_chance + 0.05f - Rand01(slot.index, 20)) / 0.1f, 0.0f, 1.0f) * std::min(a_chance * 20.0f, 1.0f);
				if (weight <= 0.0f)
					continue;
				const int count = Rand01(slot.index, 21) < 0.35f ? (Rand01(slot.index, 22) < 0.4f ? 3 : 2) : 1;
				// A little after the window starts, so the grass is already leaning.
				float eventStart = slot.start + 0.1f * slot.duration;
				for (int turn = 0; turn < count; ++turn) {
					const uint32_t salt = 30 + static_cast<uint32_t>(turn) * 8;
					const float attack = Rand01(slot.index, salt) < a_tuning.snapMix ? std::lerp(0.3f, 0.6f, Rand01(slot.index, salt + 1)) : std::lerp(1.5f, 4.0f, Rand01(slot.index, salt + 1));
					const float release = Rand01(slot.index, salt + 2) < a_tuning.snapMix ? std::lerp(0.5f, 1.0f, Rand01(slot.index, salt + 3)) : std::lerp(1.5f, 4.0f, Rand01(slot.index, salt + 3));
					const float hold = count > 1 ? std::lerp(0.5f, 1.5f, Rand01(slot.index, salt + 4)) : std::lerp(1.0f, 4.0f, Rand01(slot.index, salt + 4));
					const float envelope = weight * Envelope(static_cast<float>(a_seconds - slot.slotStart) - eventStart, attack, hold, release);
					const float sign = Rand01(slot.index, salt + 5) < 0.5f ? -1.0f : 1.0f;
					envelopeSum += envelope;
					angleSum += envelope * sign * std::lerp(0.45f, 1.0f, Rand01(slot.index, salt + 6)) * a_tuning.maxAngle * kDegreesToRadians;
					scaleSum += envelope * (std::lerp(1.2f, 2.0f, Rand01(slot.index, salt + 7)) - 1.0f);
					eventStart += attack + hold + release + kTurnGapSeconds;
				}
			}
			const float normalization = std::max(envelopeSum, 1.0f);
			a_shift.angle += angleSum / normalization;
			a_shift.speedScale *= 1.0f + scaleSum / normalization;
			a_shift.turn = std::min(envelopeSum, 1.0f);
		}

		// The wind briefly drops, so snow falls more steeply, then picks up again.
		inline float LullScale(double a_seconds, float a_chance)
		{
			const double nowSlot = std::floor(a_seconds / kLullSlotSeconds);
			float scale = 1.0f;
			for (double slotNumber = nowSlot - 1.0; slotNumber <= nowSlot; slotNumber += 1.0) {
				const auto index = static_cast<uint32_t>(static_cast<int64_t>(slotNumber)) ^ 0x5bd1e995U;
				if (Rand01(index, 50) >= a_chance)
					continue;
				const float attack = std::lerp(0.5f, 1.5f, Rand01(index, 51));
				const float hold = std::lerp(0.5f, 2.0f, Rand01(index, 52));
				const float release = std::lerp(1.0f, 2.5f, Rand01(index, 53));
				const float start = static_cast<float>(kLullSlotSeconds) * 0.7f * Rand01(index, 54);
				const float envelope = Envelope(static_cast<float>(a_seconds - slotNumber * kLullSlotSeconds) - start, attack, hold, release);
				scale = std::min(scale, 1.0f - std::lerp(0.6f, 0.95f, Rand01(index, 55)) * envelope);
			}
			return scale;
		}
	}

	/** @brief The raw, unsmoothed shift at a_seconds; the identity when off or in weather that never shifts. */
	[[nodiscard]] inline Shift ShiftAt(double a_seconds, const Weather& a_weather, const Tuning& a_tuning)
	{
		Shift shift;
		if (!a_tuning.enabled || !std::isfinite(a_seconds))
			return shift;
		// Rainy weather always counts; snow counts only when windy, so light snowfall stays calm.
		const float snowStorm = a_weather.snow * Util::Smoothstep(0.3f, 0.6f, a_weather.baseSpeed);
		const float weight = std::clamp(0.5f * a_weather.rain + snowStorm, 0.0f, 1.0f);
		if (weight <= 0.0f)
			return shift;

		// A constant wander from slow sines with unrelated frequencies.
		const float time = static_cast<float>(std::fmod(a_seconds, 100000.0));
		const float wander = 0.55f * std::sin(0.47f * time + 1.1f) + 0.3f * std::sin(1.13f * time + 2.3f) + 0.15f * std::sin(2.71f * time + 0.4f);
		const float surge = 0.6f * std::sin(0.61f * time + 0.7f) + 0.4f * std::sin(1.7f * time + 1.9f);
		const float turbulence = std::clamp(a_tuning.turbulence, 0.0f, 2.0f) * weight;
		shift.angle = turbulence * 20.0f * kDegreesToRadians * wander;
		shift.speedScale = 1.0f + 0.2f * turbulence * surge;

		Tuning tuning = a_tuning;
		tuning.maxAngle = std::clamp(a_tuning.maxAngle, 0.0f, kMaxAngleDegrees);
		tuning.snapMix = std::clamp(a_tuning.snapMix, 0.0f, 1.0f);
		const float turnChance = std::clamp(a_tuning.turnChance, 0.0f, 2.0f) * (0.25f * a_weather.rain + 0.5f * snowStorm);
		Detail::AddGustTurns(a_seconds, a_weather.storminess, turnChance, tuning, shift);

		shift.speedScale *= Detail::LullScale(a_seconds, std::clamp(a_tuning.lulls, 0.0f, 2.0f) * 0.25f * weight);
		constexpr float kMaxAngleOffset = kMaxAngleDegrees * kDegreesToRadians;
		shift.angle = std::clamp(shift.angle, -kMaxAngleOffset, kMaxAngleOffset);
		shift.speedScale = std::clamp(shift.speedScale, 0.0f, kMaxSpeedScale);
		return shift;
	}

	/**
	 * @brief Eases a smoothed shift toward the raw one over a_lagSeconds of pause-aware time since its last update.
	 * @details A first call, a time that went backwards or a gap over a second snaps to the raw shift.
	 */
	inline void Smooth(SmoothedShift& a_smoothed, const Shift& a_raw, double a_seconds, float a_lagSeconds)
	{
		const double step = a_seconds - a_smoothed.seconds;
		if (a_smoothed.seconds < 0.0 || step < 0.0 || step > 1.0) {
			a_smoothed.angle = a_raw.angle;
			a_smoothed.speedScale = a_raw.speedScale;
		} else if (step > 0.0) {
			const float blend = Util::ExpBlend(static_cast<float>(step), std::clamp(a_lagSeconds, 0.2f, 4.0f));
			a_smoothed.angle += (a_raw.angle - a_smoothed.angle) * blend;
			a_smoothed.speedScale += (a_raw.speedScale - a_smoothed.speedScale) * blend;
		}
		a_smoothed.seconds = a_seconds;
	}

	/** @brief A wind speed scaled by a shift, capped at the larger of 1 and the input so a shift never leaves the 0-1 weather range. */
	[[nodiscard]] inline float ApplySpeedScale(float a_speed, float a_speedScale) noexcept
	{
		const float speed = std::max(a_speed, 0.0f);
		return std::clamp(speed * std::max(a_speedScale, 0.0f), 0.0f, std::max(speed, 1.0f));
	}

	/** @brief How much of the gust push reaches snow or rain: it fades in with the weather's wind speed, rain from a lower speed than snow. */
	[[nodiscard]] inline double PrecipitationGate(float a_weatherSpeed, bool a_rain) noexcept
	{
		const float low = a_rain ? 0.1f : 0.3f;
		const float high = a_rain ? 0.3f : 0.6f;
		return Util::Smoothstep(low, high, a_weatherSpeed);
	}

	/** @brief The speed in world units per second a gust adds to snow or rain along the wind. */
	[[nodiscard]] inline double PrecipitationGustSpeed(float a_setting, double a_gate, float a_cameraGust) noexcept
	{
		return static_cast<double>(a_setting) * a_gate * std::clamp(a_cameraGust, 0.0f, 1.0f) * kPrecipitationGustSpeed;
	}

	/**
	 * @brief The part of an added emitter offset to apply on top of the engine's, for a cube of a_cubeSize.
	 * @details The shader wraps each axis with a signed fmod over the cube size, so the added offset keeps the sign of the
	 * engine's offset on that axis; shifting by whole cubes is invisible.
	 */
	[[nodiscard]] inline float WrapEmitterOffset(double a_extra, float a_engineOffset, double a_cubeSize) noexcept
	{
		double wrapped = std::fmod(a_extra, a_cubeSize);
		if (wrapped < 0.0)
			wrapped += a_cubeSize;
		return static_cast<float>(a_engineOffset < 0.0f ? wrapped - a_cubeSize : wrapped);
	}
}
