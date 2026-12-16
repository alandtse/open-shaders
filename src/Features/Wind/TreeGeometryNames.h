#pragma once

#include "Utils/StringUtils.h"

#include <string_view>

/** @brief Which geometry names the tree bend treats as trunk or leaves. Pure string logic, shared with tests. */
namespace TreeGeometryNames
{
	inline constexpr std::string_view kTrunk = "trunk";
	inline constexpr std::string_view kOverlayTrunkPrefix = "OS_TRUNK";
	inline constexpr std::string_view kLeaves = "leaves";

	[[nodiscard]] inline bool IsTrunk(std::string_view a_name)
	{
		return Util::IEquals(a_name, kTrunk) || Util::IStartsWith(a_name, kOverlayTrunkPrefix);
	}

	[[nodiscard]] inline bool IsLeaves(std::string_view a_name)
	{
		return Util::IEquals(a_name, kLeaves);
	}
}
