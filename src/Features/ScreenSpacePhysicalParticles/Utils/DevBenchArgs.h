#pragma once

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
}
