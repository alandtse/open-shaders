#pragma once

#include "../Core/ParticleRuntime.h"
#include "SettingsUI.h"
#include <algorithm>
#include <bit>
#include <format>
#include <imgui.h>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Draws a power-of-two capacity slider bounded by the runtime's supported range; true when edited. */
	template <class Integer>
	bool DrawParticleCapacity(const char* a_label, Integer& a_capacity)
	{
		using Core::ParticleRuntime;
		const auto capacity = std::clamp(static_cast<std::uint32_t>(a_capacity),
			ParticleRuntime::kMinimumCapacity, ParticleRuntime::kMaximumCapacity);
		int exponent = static_cast<int>(std::bit_width(capacity) - 1U);
		const auto label = std::format("{}", 1U << exponent);
		if (!SettingsUI::SliderInt(a_label, &exponent,
				std::bit_width(ParticleRuntime::kMinimumCapacity) - 1,
				std::bit_width(ParticleRuntime::kMaximumCapacity) - 1,
				label.c_str(), ImGuiSliderFlags_NoInput))
			return false;
		a_capacity = static_cast<Integer>(1U << exponent);
		return true;
	}
}
