#pragma once

#include "Utils/MathUtils.h"

#include <cmath>
#include <nlohmann/json.hpp>
#include <optional>
#include <ranges>

#include <RE/N/NiPoint3.h>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Reads an optional `[x, y, z]` world position; false when the key is present but not three finite numbers. */
	inline bool ReadOrigin(const json& a_args, const char* a_key, std::optional<RE::NiPoint3>& o_origin)
	{
		if (!a_args.contains(a_key))
			return true;
		const auto& value = a_args.at(a_key);
		if (!value.is_array() || value.size() != 3 || !std::ranges::all_of(value, [](const json& v) { return v.is_number() && std::isfinite(v.get<float>()); }))
			return false;
		o_origin = RE::NiPoint3{ value[0].get<float>(), value[1].get<float>(), value[2].get<float>() };
		return true;
	}

	/** @brief Upper end of the near fade controls, in world units from the eye. */
	inline constexpr float kMaximumNearFadeDistance = 500.0F;

	/** @brief Copies an optional number into @p a_target, clamped to its valid range. */
	inline void ClampInto(const json& a_values, const char* a_key, float& a_target, float a_minimum, float a_maximum)
	{
		if (const auto found = a_values.find(a_key); found != a_values.end() && found->is_number())
			a_target = Util::ClampFinite(found->get<float>(), a_minimum, a_maximum, a_target);
	}
}
