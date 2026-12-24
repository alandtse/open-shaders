#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace RealRainMotion
{
	inline constexpr float kMinMotionStretch = 0.01f;
	inline constexpr float kMaxMotionStretch = 3.0f;
	inline constexpr float kDefaultMotionStretch = 0.9f;
	inline constexpr float kPresetDefaultMotionStretch = 0.28f;
	inline constexpr float kPresetMaxMotionStretch = 1.0f;

	/** @brief Maps an Effects 11 [RAIN] MotionStretch value in [0, 1] onto Real Rain's exposure scale. */
	inline float ScalePresetMotionStretch(float a_presetStretch)
	{
		if (!std::isfinite(a_presetStretch))
			return kDefaultMotionStretch;
		return std::clamp(a_presetStretch * (kMaxMotionStretch / kPresetMaxMotionStretch), 0.0f, kMaxMotionStretch);
	}

	/** @brief Shortest signed displacement between two wrapped cube offsets in (-0.5 * a_cubeSize, 0.5 * a_cubeSize]. */
	inline float ShortestCubeStep(float a_now, float a_last, float a_cubeSize)
	{
		const float delta = std::fmod(a_now - a_last, a_cubeSize);
		if (delta > 0.5f * a_cubeSize)
			return delta - a_cubeSize;
		if (delta <= -0.5f * a_cubeSize)
			return delta + a_cubeSize;
		return delta;
	}

	/** @brief Tracks consecutive-frame XY wind drift on a single rain emitter, resetting across frame gaps or emitter switches. */
	struct EmitterDriftTracker
	{
		float lastOffsetX = 0.0f;
		float lastOffsetY = 0.0f;
		float lastCubeSize = 0.0f;
		std::uintptr_t lastEmitterKey = 0;
		uint32_t lastFrame = 0;
		bool hasLastOffset = false;

		void Reset()
		{
			hasLastOffset = false;
			lastEmitterKey = 0;
		}

		std::optional<std::array<float, 2>> Step(std::uintptr_t a_emitterKey, uint32_t a_frame, float a_offsetX, float a_offsetY, float a_cubeSize)
		{
			if (!a_emitterKey || !std::isfinite(a_offsetX) || !std::isfinite(a_offsetY) || !std::isfinite(a_cubeSize) || a_cubeSize <= 0.0f) {
				Reset();
				lastFrame = a_frame;
				return std::nullopt;
			}
			const bool contiguous = hasLastOffset && lastFrame + 1u == a_frame && lastEmitterKey == a_emitterKey && lastCubeSize == a_cubeSize;
			std::optional<std::array<float, 2>> result;
			if (contiguous)
				result = std::array<float, 2>{ ShortestCubeStep(a_offsetX, lastOffsetX, a_cubeSize), ShortestCubeStep(a_offsetY, lastOffsetY, a_cubeSize) };
			lastOffsetX = a_offsetX;
			lastOffsetY = a_offsetY;
			lastCubeSize = a_cubeSize;
			lastEmitterKey = a_emitterKey;
			lastFrame = a_frame;
			hasLastOffset = true;
			return result;
		}
	};
}
