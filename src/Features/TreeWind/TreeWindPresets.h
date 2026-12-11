#pragma once

#include "Utils/MathUtils.h"
#include "Utils/PresetHelpers.h"

#include <array>
#include <cstddef>
#include <tuple>
#include <utility>

namespace TreeWindPresets
{
	enum class Preset
	{
		Gentle,
		Default,
		Windy
	};

	/** @brief Tolerance a matched preset must satisfy on every field it governs. */
	inline constexpr float kMatchEpsilon = 0.001f;

	struct Values
	{
		float amplitude;
		float baseSpeed;
		float flutter;
		float flutterShare;
		float gustStrengthCalm;
		float gustRarityCalm;
		float gustStrengthStorm;
		float gustRarityStorm;

		/** @brief The governed fields, in the order Apply and Match traverse them. */
		[[nodiscard]] constexpr auto Fields() const noexcept
		{
			return std::tie(amplitude, baseSpeed, flutter, flutterShare,
				gustStrengthCalm, gustRarityCalm, gustStrengthStorm, gustRarityStorm);
		}
	};

	inline constexpr std::array<Values, 3> kPresets{ {
		// Gentle
		{ 15.0f, 0.10f, 0.08f, 0.25f, 0.12f, 55.0f, 0.5f, 16.0f },
		// Default
		{ 25.0f, 0.15f, 0.15f, 0.4f, 0.25f, 40.0f, 1.0f, 10.0f },
		// Windy
		{ 40.0f, 0.2f, 0.25f, 0.6f, 0.5f, 40.0f, 2.0f, 4.0f },
	} };

	inline constexpr const Values& kDefault = kPresets[static_cast<size_t>(Preset::Default)];

	/** @brief Size of every field tuple, asserted against them so Apply and Match cannot drift. */
	inline constexpr size_t kFieldCount = 8;

	/**
	 * @brief The settings a preset governs, in the order Values lists them.
	 * @details Apply, Match and the table invariants all traverse this tie, so a field cannot be
	 * written by Apply without also being compared by Match.
	 */
	template <class SettingsLike>
	[[nodiscard]] constexpr auto SettingsFields(SettingsLike& a_settings) noexcept
	{
		return std::tie(a_settings.Amplitude, a_settings.BaseSpeed, a_settings.Flutter, a_settings.FlutterShare,
			a_settings.GustStrengthCalm, a_settings.GustRarityCalm, a_settings.GustStrengthStorm, a_settings.GustRarityStorm);
	}

	/** @brief Copies the @p a_preset sway, flutter and gust values into @p a_settings, leaving every other setting unchanged. */
	template <class SettingsLike>
	constexpr void Apply(Preset a_preset, SettingsLike& a_settings)
	{
		const auto idx = static_cast<size_t>(a_preset);
		const Values& values = idx < kPresets.size() ? kPresets[idx] : kDefault;
		auto target = SettingsFields(a_settings);
		auto source = values.Fields();
		static_assert(std::tuple_size_v<decltype(target)> == kFieldCount);
		static_assert(std::tuple_size_v<decltype(source)> == kFieldCount);
		std::apply([&](auto&... a_field) {
			std::apply([&](const auto&... a_value) { ((a_field = a_value), ...); }, source);
		},
			target);
	}

	template <class Left, class Right, size_t... I>
	[[nodiscard]] constexpr bool FieldsMatch(const Left& a_left, const Right& a_right, std::index_sequence<I...>) noexcept
	{
		return (Util::ApproxEqual(std::get<I>(a_left), std::get<I>(a_right), kMatchEpsilon) && ...);
	}

	/** @brief Returns the matching Preset index for @p a_settings, or -1 when any governed field was changed. */
	template <class SettingsLike>
	[[nodiscard]] inline int Match(const SettingsLike& a_settings)
	{
		return Util::MatchPreset(kPresets, [&a_settings](const Values& a_preset) {
			auto left = SettingsFields(a_settings);
			auto right = a_preset.Fields();
			static_assert(std::tuple_size_v<decltype(left)> == kFieldCount);
			static_assert(std::tuple_size_v<decltype(right)> == kFieldCount);
			return FieldsMatch(left, right, std::make_index_sequence<kFieldCount>{});
		});
	}
}
