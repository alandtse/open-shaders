#pragma once

#include "Utils/MathUtils.h"
#include "Utils/PresetHelpers.h"

#include <array>
#include <cstddef>

namespace TreeWindPresets
{
	enum class Preset
	{
		Gentle,
		Default,
		Windy
	};

	struct Values
	{
		float amplitude;
		float baseSpeed;
		float windSpeedGain;
		float bendExponent;
		float treeSpread;
		float flutter;
		float flutterShare;
		float flutterSpeed;
		float gustStrengthCalm;
		float gustRarityCalm;
		float gustStrengthStorm;
		float gustRarityStorm;
	};

	inline constexpr std::array<Values, 3> kPresets{ {
		// Gentle
		{ 15.0f, 0.10f, 0.7f, 1.0f, 6.0f, 0.08f, 0.25f, 7.0f, 0.12f, 55.0f, 0.5f, 16.0f },
		// Default
		{ 25.0f, 0.15f, 0.7f, 1.0f, 6.0f, 0.15f, 0.4f, 7.0f, 0.25f, 40.0f, 1.0f, 10.0f },
		// Windy
		{ 40.0f, 0.2f, 0.7f, 1.0f, 6.0f, 0.25f, 0.6f, 7.0f, 0.5f, 40.0f, 2.0f, 4.0f },
	} };

	inline constexpr const Values& kDefault = kPresets[static_cast<size_t>(Preset::Default)];

	/** @brief Copies the @p a_preset wind, flutter, and gust values into @p a_settings, leaving distance and weather fields unchanged. */
	template <class SettingsLike>
	constexpr void Apply(Preset a_preset, SettingsLike& a_settings)
	{
		const auto idx = static_cast<size_t>(a_preset);
		const Values& values = idx < kPresets.size() ? kPresets[idx] : kDefault;
		a_settings.Amplitude = values.amplitude;
		a_settings.BaseSpeed = values.baseSpeed;
		a_settings.WindSpeedGain = values.windSpeedGain;
		a_settings.BendExponent = values.bendExponent;
		a_settings.TreeSpread = values.treeSpread;
		a_settings.Flutter = values.flutter;
		a_settings.FlutterShare = values.flutterShare;
		a_settings.FlutterSpeed = values.flutterSpeed;
		a_settings.GustStrengthCalm = values.gustStrengthCalm;
		a_settings.GustRarityCalm = values.gustRarityCalm;
		a_settings.GustStrengthStorm = values.gustStrengthStorm;
		a_settings.GustRarityStorm = values.gustRarityStorm;
	}

	/** @brief Returns the matching Preset index for @p a_settings, or -1 when customized. */
	template <class SettingsLike>
	[[nodiscard]] inline int Match(const SettingsLike& a_settings)
	{
		return Util::MatchPreset(kPresets, [&a_settings](const Values& preset) {
			return Util::ApproxEqual(a_settings.Amplitude, preset.amplitude) &&
			       Util::ApproxEqual(a_settings.BaseSpeed, preset.baseSpeed) &&
			       Util::ApproxEqual(a_settings.WindSpeedGain, preset.windSpeedGain) &&
			       Util::ApproxEqual(a_settings.BendExponent, preset.bendExponent) &&
			       Util::ApproxEqual(a_settings.TreeSpread, preset.treeSpread) &&
			       Util::ApproxEqual(a_settings.Flutter, preset.flutter) &&
			       Util::ApproxEqual(a_settings.FlutterShare, preset.flutterShare) &&
			       Util::ApproxEqual(a_settings.FlutterSpeed, preset.flutterSpeed) &&
			       Util::ApproxEqual(a_settings.GustStrengthCalm, preset.gustStrengthCalm) &&
			       Util::ApproxEqual(a_settings.GustRarityCalm, preset.gustRarityCalm) &&
			       Util::ApproxEqual(a_settings.GustStrengthStorm, preset.gustStrengthStorm) &&
			       Util::ApproxEqual(a_settings.GustRarityStorm, preset.gustRarityStorm);
		});
	}
}
